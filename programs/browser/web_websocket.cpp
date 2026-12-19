#include "config.h"
// WebSockets (RFC 6455). WebKit speaks the protocol in its network process
// (NetworkSocketChannel); here each channel speaks it on the page's main
// thread, with WebCore's handshake and frames, over a connection the network
// thread keeps (HTTP::Stream). Workers' sockets reach these channels through
// WebCore's bridge to the main thread (WorkerThreadableWebSocketChannel).
#include "web_websocket.h"
#include "http_client.h"
#include "web_network.h"
#include "web_storage.h"
#include <JavaScriptCore/ArrayBuffer.h>
#include <WebCore/Blob.h>
#include <WebCore/Document.h>
#include <WebCore/ExceptionCode.h>
#include <WebCore/NetworkSendQueue.h>
#include <WebCore/ResourceRequest.h>
#include <WebCore/ResourceResponse.h>
#include <WebCore/ThreadableWebSocketChannel.h>
#include <WebCore/WebSocketChannelClient.h>
#include <WebCore/WebSocketExtensionProcessor.h>
#include <WebCore/WebSocketFrame.h>
#include <WebCore/WebSocketHandshake.h>
#include <wtf/Deque.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>
#include <wtf/WeakPtr.h>
#include <wtf/text/MakeString.h>
#include <array>
#include <atomic>
#include <limits>
#include <zlib.h>

namespace SOS2 {
using namespace WebCore;

namespace {
// Each WebSocket holds one of the 8 sockets a process has while it lasts, and
// loads need the others.
constexpr unsigned maximumSockets = 4;
// The largest message taken, in one frame or several and once inflated: as
// much as a load's body.
constexpr size_t maximumMessage = HTTP::maximumBody;
// The most a frame's header adds to its payload.
constexpr size_t maximumFrameHeader = 14;
// How long a server has to take the connection and answer the handshake, and
// to answer a Close frame.
constexpr Seconds handshakeTimeout = 30_s;

void pumpAll();

std::atomic<bool> woken;

// Called on the network thread whenever a stream has news: one pass over the
// channels follows on the main thread, however many streams called.
void wake() {
    if (!woken.exchange(true)) RunLoop::mainSingleton().dispatch(pumpAll);
}

// A page that opens its socket again from onclose would otherwise retry at
// every turn of its loop when its server refuses it at once: a page's failure
// to connect within a minute of its last is reported twice as late as the one
// before, from 0.25 s up to 30 s; the first at once. Each document counts its
// own: the pages before it in the process (tests, say) are no loop of its.
Seconds failureDelay(ScriptExecutionContextIdentifier page) {
    struct Failures {
        MonotonicTime last;
        Seconds delay;
    };
    static NeverDestroyed<HashMap<ScriptExecutionContextIdentifier, Failures>> pages;
    auto now = MonotonicTime::now();
    pages->removeIf([&](auto &entry) { return now - entry.value.last > 60_s; });
    auto added = pages->add(page, Failures{now, 0_s});
    auto &failures = added.iterator->value;
    if (!added.isNewEntry) failures = {now, std::min(std::max(failures.delay * 2, 250_ms), 30_s)};
    return failures.delay;
}

String orEmpty(String value) { return value.isNull() ? emptyString() : value; }

// The permessage-deflate extension (RFC 7692), offered with every handshake:
// the server may compress what it sends. Ours goes uncompressed, which RFC
// 7692 lets every message choose, so the parameters for our side need only be
// valid.
class PerMessageDeflate final : public WebSocketExtensionProcessor {
public:
    explicit PerMessageDeflate(bool &accepted)
        : WebSocketExtensionProcessor("permessage-deflate"_s), accepted(accepted) { }

    String handshakeString() final { return "permessage-deflate; client_max_window_bits"_s; }

    bool processResponse(const HashMap<String, String> &parameters) final {
        if (accepted) {
            failure = "Received permessage-deflate more than once"_s;
            return false;
        }
        for (auto &parameter : parameters) {
            auto &name = parameter.key;
            auto &value = parameter.value;
            bool flag =
                name == "server_no_context_takeover"_s || name == "client_no_context_takeover"_s;
            bool bits = name == "server_max_window_bits"_s || name == "client_max_window_bits"_s;
            // A window's size is 8 to 15 bits, in decimal without leading
            // zeros (RFC 7692 section 7.1.2).
            bool size = value.length() == 1 ? value[0] == '8' || value[0] == '9'
                                            : value.length() == 2 && value[0] == '1' &&
                                                  value[1] >= '0' && value[1] <= '5';
            if (flag ? !value.isNull() : !bits || !size) {
                failure = makeString("Received invalid permessage-deflate parameter: "_s, name);
                return false;
            }
        }
        accepted = true;
        return true;
    }

    String failureReason() final { return failure; }

private:
    bool &accepted;
    String failure;
};

// The messages permessage-deflate compresses (RFC 7692 section 7.2.2): raw
// DEFLATE data in one stream for the whole connection, each message ending
// with an empty block whose last 4 bytes the sender leaves off. Any window up
// to the largest inflates with the largest.
class Inflater {
public:
    ~Inflater() {
        if (started) inflateEnd(&stream);
    }

    // Appends bytes, inflated, to out, and then, with last, the end of the
    // message. False for data that is not DEFLATE's, or once out passes limit.
    bool add(std::span<const uint8_t> bytes, bool last, Vector<uint8_t> &out, size_t limit) {
        static constexpr uint8_t tail[] = {0, 0, 0xff, 0xff};
        if (!started && inflateInit2(&stream, -MAX_WBITS) != Z_OK) return false;
        started = true;
        return run(bytes, out, limit) && (!last || run(tail, out, limit));
    }

private:
    bool run(std::span<const uint8_t> bytes, Vector<uint8_t> &out, size_t limit) {
        stream.next_in = const_cast<Bytef *>(bytes.data());
        stream.avail_in = bytes.size();
        for (;;) {
            std::array<uint8_t, 16384> chunk;
            stream.next_out = chunk.data();
            stream.avail_out = chunk.size();
            int result = inflate(&stream, Z_SYNC_FLUSH);
            out.append(std::span<const uint8_t>(chunk.data(), chunk.size() - stream.avail_out));
            if (out.size() > limit) return false;
            // A block marked final ends the stream, and a new one may follow,
            // which may still refer to the window (RFC 7692 section 7.2.2).
            if (result == Z_STREAM_END && inflateResetKeep(&stream) == Z_OK) continue;
            if (result == Z_BUF_ERROR) return true;
            if (result != Z_OK) return false;
            if (!stream.avail_in && stream.avail_out) return true;
        }
    }

    z_stream stream{};
    bool started = false;
};

class Channel;

// This process's channels, which the main thread alone touches.
Vector<Channel *> &channels() {
    static NeverDestroyed<Vector<Channel *>> list;
    return list;
}

class Channel final : public RefCounted<Channel>,
                      public ThreadableWebSocketChannel,
                      public CanMakeWeakPtr<Channel> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Channel);

public:
    Channel(Document &document, WebSocketChannelClient &client)
        : document(document), page(document.identifier()), client(client),
          queue(makeQueue(document)) {
        channels().append(this);
    }

    ~Channel() {
        closeStream();
        channels().removeFirst(this);
    }

    void ref() const final { RefCounted::ref(); }

    void deref() const final { RefCounted::deref(); }

    ConnectStatus connect(const URL &url, const String &protocol) final {
        RefPtr document = this->document.get();
        auto request = document ? webSocketConnectRequest(*document, url) : std::nullopt;
        if (!request) return ConnectStatus::KO;
        auto &target = request->url();
        handshake = makeUnique<WebSocketHandshake>(target, protocol, request->httpUserAgent(),
                                                   request->httpOrigin(), request->allowCookies(),
                                                   request->isAppInitiated());
        handshake->addExtensionProcessor(std::make_unique<PerMessageDeflate>(deflate));
        handshake->setClientHandshakeRequestHeaders(request->httpHeaderFields());
        cookieRequest = *request;
        cookieRequest.setURL(handshake->httpURLForAuthenticationAndCookies());
        deadline = MonotonicTime::now() + handshakeTimeout;
        RunLoop::mainSingleton().dispatchAfter(handshakeTimeout, pumpAll);
        unsigned sockets = 0;
        for (auto *channel : channels()) sockets += !!channel->stream;
        if (!addressAllowed(handshake->httpURLForAuthenticationAndCookies()))
            failConnection("Unsupported WebSocket URL"_s);
        else if (sockets >= maximumSockets)
            failConnection("Connection failed: Insufficient resources"_s);
        else {
            // WebSocketHandshake leaves the cookies to WebKit's network
            // process: they go last.
            auto head = handshake->clientHandshakeMessage();
            std::string wire(head.data(), head.length() - 2);
            auto cookies = requestCookies(cookieRequest, false);
            if (!cookies.empty()) wire += "Cookie: " + cookies + "\r\n";
            wire += "\r\n";
            bool tls = target.protocolIs("wss"_s);
            auto name = target.host().utf8();
            stream =
                std::make_unique<HTTP::Stream>(std::string(name.data(), name.length()),
                                               target.port().value_or(tls ? 443 : 80), tls, wake);
            write(std::span(reinterpret_cast<const uint8_t *>(wire.data()), wire.size()));
        }
        return ConnectStatus::OK;
    }

    String subprotocol() final {
        return open ? orEmpty(handshake->serverWebSocketProtocol()) : emptyString();
    }

    String extensions() final {
        return open ? orEmpty(handshake->acceptedExtensions()) : emptyString();
    }

    void send(CString &&text) final {
        if (buffer(text.length())) queue->enqueue(WTF::move(text));
    }

    void send(const JSC::ArrayBuffer &data, unsigned offset, unsigned length) final {
        if (buffer(length)) queue->enqueue(data, offset, length);
    }

    void send(Blob &blob) final {
        if (buffer(blob.size())) queue->enqueue(blob);
    }

    void close(int code, const String &reason) final {
        if (finished || closing) return;
        closing = true;
        deadline = MonotonicTime::now() + handshakeTimeout;
        RunLoop::mainSingleton().dispatchAfter(handshakeTimeout, pumpAll);
        Ref protectedThis{*this};
        if (RefPtr client = this->client.get()) client->didStartClosingHandshake();
        // What the page sent before goes first, Blobs still being read
        // included.
        queue->whenEmpty([weakThis = WeakPtr{*this}, code, reason] {
            if (RefPtr channel = weakThis.get(); channel && channel->stream && !channel->closeSent)
                channel->writeClose(code, reason);
        });
    }

    // WebCore's: close() before the connection opened, the page going into
    // the back/forward cache, or a Blob it could not read.
    void fail(String &&reason) final { abort(reason); }

    // No report follows. The queue empties here, not on finishing: a Blob
    // that cannot be read fails the channel from within the queue.
    void disconnect() final {
        client = nullptr;
        document = nullptr;
        queue->clear();
        abort();
    }

    // While the page is suspended (by a debugger, say) what arrives waits
    // here, and then in the stream, whose limit holds the server back.
    void suspend() final { suspended = true; }

    void resume() final {
        suspended = false;
        wake();
    }

    WebSocketChannelIdentifier progressIdentifier() const final { return identifier; }

    bool hasCreatedHandshake() const final { return !!handshake; }

    bool isConnected() const final { return open; }

    ResourceRequest clientHandshakeRequest(const CookieGetter &cookies) const final {
        return handshake ? handshake->clientHandshakeRequest(cookies) : ResourceRequest();
    }

    const ResourceResponse &serverHandshakeResponse() const final {
        return handshake ? handshake->serverHandshakeResponse() : noResponse;
    }

    // Takes what the stream has, in order: bytes sent, bytes received, then
    // its end or error; and ends a handshake past its deadline.
    void pump() {
        if (finished || suspended) return;
        Ref protectedThis{*this};
        auto now = MonotonicTime::now();
        if (!failure.isNull()) {
            if (now >= failureTime) fail(std::exchange(failure, {}));
            return;
        }
        if (!stream) return;
        stream->poll();
        if (!unsent.isEmpty() && unsent.first().first <= stream->sent()) {
            while (!unsent.isEmpty() && unsent.first().first <= stream->sent())
                bufferedAmount -= unsent.takeFirst().second;
            if (RefPtr client = this->client.get()) client->didUpdateBufferedAmount(unhandled());
        }
        auto data = stream->takeData();
        input.append(std::span<const uint8_t>(data));
        bool yielded = !input.isEmpty() && process();
        if (finished || suspended || yielded || !failure.isNull()) return;
        if (!stream->error().empty()) {
            auto reason = makeString("WebSocket network error: "_s,
                                     String::fromUTF8(stream->error().c_str()));
            if (open) abort(reason);
            else failConnection(WTF::move(reason));
        } else if (stream->ended()) {
            // A server that just goes is not an error (RFC 6455 section 7.1.5).
            if (open) abort();
            else failConnection("Connection closed before the handshake's response"_s);
        } else if ((!open || closing) && now >= deadline) {
            if (open) abort();
            else failConnection("WebSocket opening handshake timed out"_s);
        }
    }

private:
    Ref<NetworkSendQueue> makeQueue(Document &document) {
        return NetworkSendQueue::create(
            document,
            [weakThis = WeakPtr{*this}](auto &text) {
                if (RefPtr channel = weakThis.get())
                    channel->sendMessage(WebSocketFrame::OpCodeText,
                                         byteCast<uint8_t>(text.span()));
            },
            [weakThis = WeakPtr{*this}](auto bytes) {
                if (RefPtr channel = weakThis.get())
                    channel->sendMessage(WebSocketFrame::OpCodeBinary, bytes);
            },
            [weakThis = WeakPtr{*this}](ExceptionCode code) {
                if (RefPtr channel = weakThis.get())
                    channel->fail(makeString("Failed to load Blob: exception code = "_s,
                                             static_cast<int>(code)));
                return NetworkSendQueue::Continue::No;
            });
    }

    // A message the page sent counts in bufferedAmount until its frame has
    // gone. WebSocket counts it in its own as the page sends it: only frames
    // that went are reported.
    bool buffer(uint64_t size) {
        if (finished) return false;
        bufferedAmount += size;
        return true;
    }

    // A message the queue let go, in order: one frame.
    void sendMessage(WebSocketFrame::OpCode type, std::span<const uint8_t> payload) {
        // No data follows a Close frame (RFC 6455 section 5.5.1).
        if (!stream || closeSent) return;
        writeFrame(type, payload);
        unsent.append({written, payload.size()});
    }

    // Masked, as a client's must be (RFC 6455 section 5.3).
    void writeFrame(WebSocketFrame::OpCode type, std::span<const uint8_t> payload) {
        Vector<uint8_t> frame;
        WebSocketFrame(type, true, false, true, payload).makeFrameData(frame);
        write(frame.span());
    }

    void write(std::span<const uint8_t> bytes) {
        stream->write(bytes);
        written += bytes.size();
    }

    void writeClose(int code, const String &reason) {
        Vector<uint8_t> payload;
        if (code != CloseEventCodeNotSpecified) {
            payload.append(static_cast<uint8_t>(code >> 8));
            payload.append(static_cast<uint8_t>(code));
            payload.append(byteCast<uint8_t>(
                reason.utf8(StrictConversionReplacingUnpairedSurrogatesWithFFFD).span()));
        }
        writeFrame(WebSocketFrame::OpCodeClose, payload.span());
        closeSent = true;
    }

    // Lets the connection go. An open one goes after its bytes and, if none
    // went yet, a Close frame saying the page went (RFC 6455 section 7.4.1);
    // one still opening is dropped at once.
    void closeStream() {
        if (!stream) return;
        if (open) {
            if (!closeSent) writeClose(CloseEventCodeGoingAway, {});
            stream->close();
        }
        stream = nullptr;
    }

    unsigned unhandled() const {
        return std::min<uint64_t>(bufferedAmount, std::numeric_limits<unsigned>::max());
    }

    // A connection that could not open, as WebKit's network process reports
    // it: the error event, then close with code 1006.
    void failConnection(String &&reason) {
        stream = nullptr;
        auto delay = failureDelay(page);
        if (delay <= 0_s) return fail(WTF::move(reason));
        failure = WTF::move(reason);
        failureTime = MonotonicTime::now() + delay;
        RunLoop::mainSingleton().dispatchAfter(delay, pumpAll);
    }

    // Fails the connection for what the server sent (RFC 6455 section
    // 7.1.7): a Close frame with code tells it why.
    void protocolError(String &&reason, unsigned short code = CloseEventCodeProtocolError) {
        if (!closeSent) writeClose(code, {});
        abort(reason);
    }

    // An end without the closing handshake, an error first if there is one.
    void abort(const String &error = {}) {
        finish(error, WebSocketChannelClient::ClosingHandshakeIncomplete,
               CloseEventCodeAbnormalClosure, {});
    }

    // The connection's end, reported once: the error event first when there
    // is an error, then close, clean or not as status and code say.
    void finish(const String &error,
                WebSocketChannelClient::ClosingHandshakeCompletionStatus status,
                unsigned short code, const String &reason) {
        if (finished) return;
        finished = true;
        failure = {};
        closeStream();
        input.clear();
        message.clear();
        Ref protectedThis{*this};
        RefPtr client = this->client.get();
        if (!client) return;
        if (!error.isNull()) client->didReceiveMessageError(String{error});
        // A socket closes cleanly only from closing (WebSocket::didClose).
        if (status == WebSocketChannelClient::ClosingHandshakeComplete)
            client->didStartClosingHandshake();
        client->didClose(unhandled(), status, code, reason);
    }

    // What arrived: the handshake's response, then frames. Returns true when
    // yielding mid-buffer so pump() defers stream EOF/error until input drains.
    bool process() {
        if (!open) {
            int length = handshake->readServerHandshake(input.span());
            if (length < 0) {
                if (input.size() > HTTP::maximumHeaders)
                    failConnection("WebSocket handshake response exceeds limit"_s);
                return false;
            }
            if (handshake->mode() != WebSocketHandshake::Connected) {
                auto reason = handshake->failureReason();
                failConnection(reason.isEmpty() ? "Invalid WebSocket handshake response"_s
                                                : WTF::move(reason));
                return false;
            }
            storeCookies(input.span().first(length));
            input.removeAt(0, length);
            open = true;
            if (RefPtr client = this->client.get()) client->didConnect();
        }
        unsigned framesProcessed = 0;
        size_t bytesProcessed = 0;
        while (!finished && !suspended && !input.isEmpty()) {
            if (framesProcessed >= 64 || bytesProcessed >= 256 * 1024) {
                RunLoop::mainSingleton().dispatch(pumpAll);
                return true;
            }
            WebSocketFrame frame;
            const uint8_t *end = nullptr;
            String error;
            auto bytes = input.mutableSpan();
            auto result = WebSocketFrame::parseFrame(bytes, frame, end, error);
            if (result == WebSocketFrame::FrameError) {
                protocolError(WTF::move(error));
                return false;
            }
            if (result == WebSocketFrame::FrameIncomplete) {
                // No message taken is as long as a frame this long.
                if (bytes.size() > maximumMessage + maximumFrameHeader)
                    protocolError("WebSocket frame exceeds limit"_s, CloseEventCodeMessageTooBig);
                break;
            }
            size_t consumed = size_t(end - bytes.data());
            Vector<uint8_t> payload(frame.payload);
            frame.payload = payload.span();
            // Remove consumed frame bytes before delivering callbacks so
            // re-entrant pumps never re-parse or invalidate slices.
            input.removeAt(0, consumed);
            size_t before = message.size();
            take(frame);
            ++framesProcessed;
            bytesProcessed += consumed + (message.size() > before ? message.size() - before : 0);
        }
        return false;
    }

    // Each Set-Cookie stored as a load's are: WebSocketHandshake joins them
    // into one value, and commas can be part of an Expires date.
    void storeCookies(std::span<const uint8_t> response) {
        std::string_view text(reinterpret_cast<const char *>(response.data()), response.size());
        while (!text.empty()) {
            auto line = text.substr(0, text.find("\r\n"));
            text.remove_prefix(std::min(text.size(), line.size() + 2));
            auto colon = line.find(':');
            if (colon != std::string_view::npos &&
                HTTP::lower(line.substr(0, colon)) == "set-cookie")
                responseCookie(cookieRequest, HTTP::trim(line.substr(colon + 1)), false);
        }
    }

    // A frame, checked as RFC 6455 section 5 asks: a control frame answered,
    // and a data frame's message, once complete, given to the page.
    void take(const WebSocketFrame &frame) {
        auto type = frame.opCode;
        bool control = WebSocketFrame::isControlOpCode(type);
        bool continuation = type == WebSocketFrame::OpCodeContinuation;
        if (WebSocketFrame::isReservedOpCode(type))
            return protocolError(
                makeString("Unrecognized frame opcode: "_s, static_cast<unsigned>(type)));
        // Only a message's first frame says it is compressed (RFC 7692
        // section 6).
        if (frame.reserved2 || frame.reserved3 ||
            (frame.compress && (!deflate || control || continuation)))
            return protocolError("One or more reserved bits are on"_s);
        if (frame.masked)
            return protocolError(
                "A server must not mask any frames that it sends to the client."_s);
        if (control && !frame.final)
            return protocolError(makeString("Received fragmented control frame: opcode = "_s,
                                            static_cast<unsigned>(type)));
        if (control && WebSocketFrame::needsExtendedLengthField(frame.payload.size()))
            return protocolError(makeString("Received control frame having too long payload: "_s,
                                            frame.payload.size(), " bytes"_s));
        bool inMessage = messageType != WebSocketFrame::OpCodeInvalid;
        if (continuation && !inMessage)
            return protocolError("Received unexpected continuation frame."_s);
        if (!control && !continuation && inMessage)
            return protocolError(
                "Received start of new message but previous message is unfinished."_s);
        if (type == WebSocketFrame::OpCodePing) {
            if (!closeSent) writeFrame(WebSocketFrame::OpCodePong, frame.payload);
            return;
        }
        if (type == WebSocketFrame::OpCodePong) return;
        if (type == WebSocketFrame::OpCodeClose) return takeClose(frame.payload);
        if (!continuation) {
            messageType = type;
            messageCompressed = frame.compress;
        }
        if (messageCompressed) {
            if (!inflater.add(frame.payload, frame.final, message, maximumMessage))
                return message.size() > maximumMessage
                           ? protocolError("WebSocket message exceeds limit"_s,
                                           CloseEventCodeMessageTooBig)
                           : protocolError("Failed to inflate a WebSocket message"_s);
        } else if (frame.payload.size() > maximumMessage - message.size())
            return protocolError("WebSocket message exceeds limit"_s, CloseEventCodeMessageTooBig);
        else message.append(frame.payload);
        if (!frame.final) return;
        auto data = std::exchange(message, {});
        bool binary = std::exchange(messageType, WebSocketFrame::OpCodeInvalid) ==
                      WebSocketFrame::OpCodeBinary;
        RefPtr client = this->client.get();
        if (binary) {
            if (client) client->didReceiveBinaryData(WTF::move(data));
            return;
        }
        auto text = data.isEmpty() ? emptyString() : String::fromUTF8(data.span());
        if (text.isNull())
            return protocolError("Could not decode a text frame as UTF-8."_s,
                                 CloseEventCodeInvalidFramePayloadData);
        if (client) client->didReceiveMessage(WTF::move(text));
    }

    // The server's Close frame: answered with its code unless ours went
    // first, and the end (RFC 6455 section 5.5.1).
    void takeClose(std::span<const uint8_t> payload) {
        unsigned short code = CloseEventCodeNoStatusRcvd;
        String reason = emptyString();
        if (payload.size() == 1)
            return protocolError(
                "Received a broken close frame containing an invalid size body."_s);
        if (payload.size() >= 2) {
            code = payload[0] << 8 | payload[1];
            // The codes an endpoint may send (RFC 6455 section 7.4).
            if (!((code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) ||
                  (code >= 3000 && code <= 4999)))
                return protocolError(makeString(
                    "Received a broken close frame containing an invalid status code: "_s, code));
            if (payload.size() > 2) reason = String::fromUTF8(payload.subspan(2));
            if (reason.isNull())
                return protocolError("Received a broken close frame containing invalid UTF-8."_s,
                                     CloseEventCodeInvalidFramePayloadData);
        }
        if (!closeSent)
            writeClose(code == CloseEventCodeNoStatusRcvd ? int(CloseEventCodeNotSpecified) : code,
                       {});
        finish({}, WebSocketChannelClient::ClosingHandshakeComplete, code, reason);
    }

    WeakPtr<Document, WeakPtrImplWithEventTargetData> document;
    ScriptExecutionContextIdentifier page; // its document's, for failureDelay()
    ThreadSafeWeakPtr<WebSocketChannelClient> client;
    const Ref<NetworkSendQueue> queue;
    WebSocketChannelIdentifier identifier = WebSocketChannelIdentifier::generate();
    std::unique_ptr<WebSocketHandshake> handshake;
    ResourceResponse noResponse;
    // The handshake's request, at the HTTP URL its cookies are for (RFC 6455
    // section 4.1).
    ResourceRequest cookieRequest;
    std::unique_ptr<HTTP::Stream> stream;
    // Bytes received and not yet taken.
    Vector<uint8_t> input;
    bool deflate = false;
    Inflater inflater;
    // The message being received, and its type: OpCodeInvalid between them.
    Vector<uint8_t> message;
    WebSocketFrame::OpCode messageType = WebSocketFrame::OpCodeInvalid;
    bool messageCompressed = false;
    // Bytes written to the stream, and the messages it has yet to send: where
    // each ends and its size.
    uint64_t written = 0, bufferedAmount = 0;
    Deque<std::pair<uint64_t, uint64_t>> unsent;
    bool open = false, closing = false, closeSent = false, finished = false, suspended = false;
    // When the opening, or the closing, handshake ends at the latest.
    MonotonicTime deadline;
    // A failure to connect, reported at failureTime.
    String failure;
    MonotonicTime failureTime;
};

// One pass over the channels: what their streams have for them.
void pumpAll() {
    woken = false;
    auto live = WTF::map(channels(), [](auto *channel) { return Ref{*channel}; });
    for (auto &channel : live) channel->pump();
}
}

RefPtr<ThreadableWebSocketChannel> createWebSocketChannel(Document &document,
                                                          WebSocketChannelClient &client) {
    return adoptRef(*new Channel(document, client));
}
}

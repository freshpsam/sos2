#include "config.h"
#include "WebSocketStream.h"

#include "AbortSignal.h"
#include "ContextDestructionObserverInlines.h"
#include "ExceptionOr.h"
#include "JSDOMConvertAny.h"
#include "JSDOMConvertBufferSource.h"
#include "JSDOMConvertDictionary.h"
#include "JSDOMConvertStrings.h"
#include "JSDOMConvertUnion.h"
#include "JSDOMGlobalObject.h"
#include "JSDOMPromise.h"
#include "JSDOMPromiseDeferred.h"
#include "JSValueInWrappedObjectInlines.h"
#include "JSWebSocketCloseInfo.h"
#include "JSWebSocketError.h"
#include "JSWebSocketStream.h"
#include "ReadableStreamSource.h"
#include "ScriptExecutionContextInlines.h"
#include "TaskSource.h"
#include "ThreadableWebSocketChannel.h"
#include "WebSocket.h"
#include "WebSocketCloseInfo.h"
#include "WebSocketError.h"
#include "WritableStreamSink.h"
#include <JavaScriptCore/ArrayBuffer.h>
#include <JavaScriptCore/ArrayBufferView.h>
#include <JavaScriptCore/JSLock.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/CString.h>

namespace WebCore {

WTF_MAKE_TZONE_ALLOCATED_IMPL(WebSocketStream);

static constexpr uint64_t webSocketStreamWriteBuffer = 64 * 1024;

// The messages, each as the reader may take it. The stream asks for more while it has room.
class WebSocketStream::Source final : public RefCountedReadableStreamSource {
public:
    static Ref<Source> create(WebSocketStream& stream) { return adoptRef(*new Source(stream)); }

    // Says whether the stream asked for more since.
    template<typename Chunk> bool enqueue(Chunk&& chunk)
    {
        if (m_done)
            return true;
        m_pulled = false;
        if (!controller().enqueue(std::forward<Chunk>(chunk)))
            m_done = true;
        return m_pulled;
    }

    void close()
    {
        if (!std::exchange(m_done, true))
            controller().close();
    }

    void error(JSC::JSGlobalObject& globalObject, JSC::JSValue value)
    {
        if (!std::exchange(m_done, true))
            ReadableStreamSource::error(globalObject, value);
    }

private:
    explicit Source(WebSocketStream& stream)
        : m_stream(stream)
    {
    }

    void setActive() final { }
    void setInactive() final { }
    void doStart() final { startFinished(); }

    void doPull() final
    {
        m_pulled = true;
        if (RefPtr stream = m_stream.get())
            stream->setBackpressure(false);
        pullFinished();
    }

    void doCancel(JSC::JSValue reason) final
    {
        m_done = true;
        if (RefPtr stream = m_stream.get())
            stream->closeUsingReason(reason);
        cancelFinished();
    }

    WeakPtr<WebSocketStream> m_stream;
    bool m_pulled { false };
    bool m_done { false };
};

class WebSocketStream::Sink final : public WritableStreamSink {
public:
    static Ref<Sink> create(WebSocketStream& stream) { return adoptRef(*new Sink(stream)); }

private:
    explicit Sink(WebSocketStream& stream)
        : m_stream(stream)
    {
    }

    void write(ScriptExecutionContext& context, JSC::JSValue value, DOMPromiseDeferred<void>&& promise) final
    {
        RefPtr stream = m_stream.get();
        auto* globalObject = context.globalObject();
        if (!stream || !globalObject)
            return promise.reject(Exception { ExceptionCode::InvalidStateError });
        stream->send(*uncheckedDowncast<JSDOMGlobalObject>(globalObject), value, WTF::move(promise));
    }

    void close(JSDOMGlobalObject&, DOMPromiseDeferred<void>&& promise) final
    {
        if (RefPtr stream = m_stream.get())
            return stream->closeWritable(WTF::move(promise));
        promise.resolve();
    }

    void abort(JSDOMGlobalObject&, JSC::JSValue reason, DOMPromiseDeferred<void>&& promise) final
    {
        if (RefPtr stream = m_stream.get())
            stream->closeUsingReason(reason);
        promise.resolve();
    }

    WeakPtr<WebSocketStream> m_stream;
};

// https://github.com/whatwg/websockets/pull/48 (WebSocketStream, tentative)
ExceptionOr<Ref<WebSocketStream>> WebSocketStream::create(ScriptExecutionContext& context, const String& url, Options&& options)
{
    auto* globalObject = context.globalObject();
    if (!globalObject)
        return Exception { ExceptionCode::InvalidStateError };

    auto parsedURL = context.parseURL(url);
    auto result = WebSocket::validate(context, parsedURL, options.protocols);
    if (result.hasException())
        return result.releaseException();

    Ref stream = adoptRef(*new WebSocketStream(context, *uncheckedDowncast<JSDOMGlobalObject>(globalObject), WTF::move(parsedURL)));
    stream->suspendIfNeeded();

    if (RefPtr signal = WTF::move(options.signal)) {
        if (signal->aborted()) {
            stream->abortHandshake(signal->reason().getValue());
            return stream;
        }
        stream->m_abortAlgorithm = signal->addAlgorithm([weakStream = WeakPtr { stream.get() }](JSC::JSValue reason) {
            if (RefPtr protectedStream = weakStream.get())
                protectedStream->abortHandshake(reason);
        });
        stream->m_signal = WTF::move(signal);
    }

    auto channel = WebSocket::connectChannel(context, stream.get(), stream->m_url, options.protocols);
    if (channel.hasException())
        return channel.releaseException();
    stream->m_channel = channel.releaseReturnValue();
    stream->m_pendingActivity = stream->makePendingActivity(stream.get());
    if (!stream->m_channel) {
        queueTaskKeepingObjectAlive(stream.get(), TaskSource::WebSocket, [](auto& failedStream) {
            failedStream.finish(false, ThreadableWebSocketChannel::CloseEventCodeAbnormalClosure, { });
        });
    }
    return stream;
}

WebSocketStream::WebSocketStream(ScriptExecutionContext& context, JSDOMGlobalObject& globalObject, URL&& url)
    : ActiveDOMObject(&context)
    , m_url(WTF::move(url))
    , m_opened(createPromiseAndWrapper(globalObject))
    , m_closed(createPromiseAndWrapper(globalObject))
{
}

WebSocketStream::~WebSocketStream()
{
    if (m_abortAlgorithm)
        m_signal->removeAlgorithm(*m_abortAlgorithm);
    if (m_channel)
        m_channel->disconnect();
}

DOMPromise& WebSocketStream::opened()
{
    return m_opened.first.get();
}

DOMPromise& WebSocketStream::closed()
{
    return m_closed.first.get();
}

ExceptionOr<void> WebSocketStream::close(WebSocketCloseInfo&& info)
{
    auto result = WebSocketError::validate(info);
    if (result.hasException())
        return result;
    closeWebSocket(info.closeCode, info.reason);
    return { };
}

JSDOMGlobalObject* WebSocketStream::domGlobalObject() const
{
    RefPtr context = scriptExecutionContext();
    auto* globalObject = context ? context->globalObject() : nullptr;
    return globalObject ? uncheckedDowncast<JSDOMGlobalObject>(globalObject) : nullptr;
}

void WebSocketStream::abortHandshake(JSC::JSValue reason)
{
    if (m_state != State::Connecting)
        return;
    m_state = State::Closing;
    m_handshakeAborted = true;
    if (m_channel)
        m_channel->fail("WebSocket opening handshake was aborted."_s);
    m_opened.second->reject<IDLAny>(reason, RejectAsHandled::Yes);
    m_closed.second->reject<IDLAny>(reason, RejectAsHandled::Yes);
}

void WebSocketStream::didConnect()
{
    queueTaskKeepingObjectAlive(*this, TaskSource::WebSocket, [](auto& stream) {
        stream.open();
    });
}

void WebSocketStream::open()
{
    auto* globalObject = domGlobalObject();
    if (m_state != State::Connecting || !m_channel || !globalObject)
        return;

    JSC::JSLockHolder lock(globalObject->vm());
    Ref source = Source::create(*this);
    auto readable = ReadableStream::create(*globalObject, source.copyRef());
    auto writable = WritableStream::create(*globalObject, Sink::create(*this));
    if (readable.hasException() || writable.hasException())
        return m_channel->fail("WebSocket streams could not be created."_s);

    m_state = State::Open;
    m_source = WTF::move(source);
    m_writable = writable.releaseReturnValue();
    m_opened.second->resolve<IDLDictionary<OpenInfo>>(OpenInfo { readable.releaseReturnValue(), m_writable, m_channel->extensions(), m_channel->subprotocol() });
}

// Holds the channel back while the reader has not taken what came.
template<typename Chunk> void WebSocketStream::enqueue(Chunk&& chunk)
{
    if (m_state != State::Open || !m_source)
        return;
    if (!m_source->enqueue(std::forward<Chunk>(chunk)))
        setBackpressure(true);
}

void WebSocketStream::didReceiveMessage(String&& message)
{
    queueTaskKeepingObjectAlive(*this, TaskSource::WebSocket, [message = WTF::move(message)](auto& stream) {
        if (auto* globalObject = stream.domGlobalObject()) {
            JSC::JSLockHolder lock(globalObject->vm());
            stream.enqueue(JSC::JSValue { JSC::jsString(globalObject->vm(), message) });
        }
    });
}

void WebSocketStream::didReceiveBinaryData(Vector<uint8_t>&& data)
{
    queueTaskKeepingObjectAlive(*this, TaskSource::WebSocket, [data = WTF::move(data)](auto& stream) {
        stream.enqueue(JSC::ArrayBuffer::tryCreate(data.span()));
    });
}

void WebSocketStream::setBackpressure(bool backpressure)
{
    if (m_backpressure == backpressure || !m_channel)
        return;
    m_backpressure = backpressure;
    if (backpressure)
        m_channel->suspend();
    else
        m_channel->resume();
}

void WebSocketStream::send(JSDOMGlobalObject& globalObject, JSC::JSValue value, DOMPromiseDeferred<void>&& promise)
{
    auto scope = DECLARE_THROW_SCOPE(globalObject.vm());
    auto message = convert<IDLUnion<IDLArrayBuffer, IDLArrayBufferView, IDLUSVString>>(globalObject, value);
    if (message.hasException(scope)) [[unlikely]]
        return promise.settle(Exception { ExceptionCode::ExistingExceptionError });

    // Like WebSocket's, what a closing connection is given goes nowhere.
    if (m_state != State::Open || !m_channel)
        return promise.resolve();

    bool invalid = false;
    WTF::switchOn(message.releaseReturnValue(), [&](const Ref<JSC::ArrayBuffer>& buffer) {
        if (buffer->isDetached()) {
            invalid = true;
            return;
        }
        m_bufferedAmount += buffer->byteLength();
        m_channel->send(buffer.get(), 0, buffer->byteLength());
    }, [&](const Ref<JSC::ArrayBufferView>& view) {
        RefPtr buffer = view->possiblySharedBuffer();
        if (!buffer || view->isDetached() || buffer->isShared()) {
            invalid = true;
            return;
        }
        m_bufferedAmount += view->byteLength();
        m_channel->send(*buffer, view->byteOffset(), view->byteLength());
    }, [&](const String& text) {
        auto utf8 = text.utf8();
        m_bufferedAmount += utf8.length();
        m_channel->send(WTF::move(utf8));
    });
    if (invalid)
        return promise.settle(Exception { ExceptionCode::TypeError, "Cannot send a detached or shared buffer"_s });

    if (m_bufferedAmount <= webSocketStreamWriteBuffer)
        return promise.resolve();
    m_write = makeUnique<DOMPromiseDeferred<void>>(WTF::move(promise));
}

void WebSocketStream::didUpdateBufferedAmount(unsigned bufferedAmount)
{
    m_bufferedAmount = bufferedAmount;
    if (!m_write || bufferedAmount > webSocketStreamWriteBuffer)
        return;
    queueTaskKeepingObjectAlive(*this, TaskSource::WebSocket, [](auto& stream) {
        if (stream.m_write && stream.m_bufferedAmount <= webSocketStreamWriteBuffer)
            std::exchange(stream.m_write, nullptr)->resolve();
    });
}

void WebSocketStream::closeWritable(DOMPromiseDeferred<void>&& promise)
{
    m_close = makeUnique<DOMPromiseDeferred<void>>(WTF::move(promise));
    closeWebSocket(std::nullopt, { });
}

void WebSocketStream::closeUsingReason(JSC::JSValue reason)
{
    if (auto* error = dynamicDowncast<JSWebSocketError>(reason))
        return closeWebSocket(error->wrapped().closeCode(), error->wrapped().reason());
    closeWebSocket(std::nullopt, { });
}

void WebSocketStream::closeWebSocket(std::optional<uint16_t> code, const String& reason)
{
    if (m_state == State::Closing || m_state == State::Closed)
        return;
    bool connecting = m_state == State::Connecting;
    m_state = State::Closing;
    if (!m_channel)
        return;
    // Nothing more goes to the reader, and the closing handshake's reply must get through.
    setBackpressure(false);
    if (connecting)
        m_channel->fail("WebSocket is closed before the connection is established."_s);
    else
        m_channel->close(code ? *code : static_cast<int>(ThreadableWebSocketChannel::CloseEventCodeNotSpecified), reason);
}

void WebSocketStream::didStartClosingHandshake()
{
    queueTaskKeepingObjectAlive(*this, TaskSource::WebSocket, [](auto& stream) {
        if (stream.m_state == State::Open)
            stream.m_state = State::Closing;
    });
}

void WebSocketStream::didClose(unsigned unhandledBufferedAmount, ClosingHandshakeCompletionStatus status, unsigned short code, const String& reason)
{
    queueTaskKeepingObjectAlive(*this, TaskSource::WebSocket, [unhandledBufferedAmount, status, code, reason](auto& stream) {
        // A write still waiting for its data to go leaves the close unclean,
        // even when the channel, closing already, never took that data.
        bool wasClean = stream.m_state == State::Closing && !unhandledBufferedAmount && !stream.m_write && status == ClosingHandshakeComplete && code != ThreadableWebSocketChannel::CloseEventCodeAbnormalClosure;
        stream.finish(wasClean, code, reason);
    });
}

void WebSocketStream::finish(bool wasClean, unsigned short code, const String& reason)
{
    if (m_state == State::Closed)
        return;
    m_state = State::Closed;
    if (RefPtr channel = std::exchange(m_channel, nullptr))
        channel->disconnect();
    m_pendingActivity = nullptr;
    auto* globalObject = domGlobalObject();
    if (m_handshakeAborted || !globalObject)
        return;

    JSC::JSLockHolder lock(globalObject->vm());
    if (wasClean) {
        if (m_source)
            m_source->close();
        if (auto close = std::exchange(m_close, nullptr))
            close->resolve();
        else if (m_writable)
            m_writable->errorIfPossible(Exception { ExceptionCode::InvalidStateError });
        m_closed.second->resolve<IDLDictionary<WebSocketCloseInfo>>(WebSocketCloseInfo { code, reason });
        return;
    }

    Ref error = WebSocketError::create(m_source ? "WebSocket closed uncleanly."_s : "WebSocket connection failed."_s, code, reason);
    auto value = toJS(globalObject, globalObject, error.get());
    if (m_source)
        m_source->error(*globalObject, value);
    else
        m_opened.second->reject<IDLAny>(value, RejectAsHandled::Yes);
    // A write that had not gone fails, and with its error the writable.
    if (auto close = std::exchange(m_close, nullptr))
        close->rejectType<IDLAny>(value);
    else if (auto write = std::exchange(m_write, nullptr))
        write->reject(Exception { ExceptionCode::InvalidStateError });
    else if (m_writable)
        m_writable->errorIfPossible(*globalObject, value);
    m_closed.second->reject<IDLAny>(value, RejectAsHandled::Yes);
}

void WebSocketStream::suspend(ReasonForSuspension reason)
{
    // Like WebSocket's, the connection of a page going into the back/forward cache fails.
    if (reason == ReasonForSuspension::BackForwardCache && m_channel)
        m_channel->fail("WebSocket is closed due to suspension."_s);
}

void WebSocketStream::stop()
{
    if (RefPtr channel = std::exchange(m_channel, nullptr))
        channel->disconnect();
    m_state = State::Closed;
    m_pendingActivity = nullptr;
}

} // namespace WebCore

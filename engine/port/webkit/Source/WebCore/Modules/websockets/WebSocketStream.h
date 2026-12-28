#pragma once

#include "ActiveDOMObject.h"
#include "ReadableStream.h"
#include "WebSocketChannelClient.h"
#include "WritableStream.h"
#include <wtf/RefCounted.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/URL.h>

namespace WebCore {

class AbortSignal;
class DOMPromise;
class DeferredPromise;
class ThreadableWebSocketChannel;
template<typename> class DOMPromiseDeferred;
template<typename> class ExceptionOr;
struct WebSocketCloseInfo;

// A WebSocket whose messages are a ReadableStream and a WritableStream, over the channel WebSocket uses.
class WebSocketStream final : public RefCounted<WebSocketStream>, public ActiveDOMObject, private WebSocketChannelClient {
    WTF_MAKE_TZONE_ALLOCATED(WebSocketStream);
public:
    struct Options {
        Vector<String> protocols;
        RefPtr<AbortSignal> signal;
    };
    struct OpenInfo {
        RefPtr<ReadableStream> readable;
        RefPtr<WritableStream> writable;
        String extensions;
        String protocol;
    };

    static ExceptionOr<Ref<WebSocketStream>> create(ScriptExecutionContext&, const String& url, Options&&);
    ~WebSocketStream();

    // ActiveDOMObject.
    void ref() const final { RefCounted::ref(); }
    void deref() const final { RefCounted::deref(); }

    const URL& url() const { return m_url; }
    DOMPromise& opened();
    DOMPromise& closed();
    ExceptionOr<void> close(WebSocketCloseInfo&&);

private:
    class Sink;
    class Source;

    WebSocketStream(ScriptExecutionContext&, JSDOMGlobalObject&, URL&&);

    // ActiveDOMObject.
    void suspend(ReasonForSuspension) final;
    void stop() final;

    // WebSocketChannelClient.
    void didConnect() final;
    void didReceiveMessage(String&&) final;
    void didReceiveBinaryData(Vector<uint8_t>&&) final;
    void didReceiveMessageError(String&&) final { }
    void didUpdateBufferedAmount(unsigned) final;
    void didStartClosingHandshake() final;
    void didClose(unsigned unhandledBufferedAmount, ClosingHandshakeCompletionStatus, unsigned short code, const String& reason) final;
    void didUpgradeURL() final { m_url.setProtocol("wss"_s); }

    JSDOMGlobalObject* domGlobalObject() const;
    void abortHandshake(JSC::JSValue reason);
    void open();
    template<typename Chunk> void enqueue(Chunk&&);
    void setBackpressure(bool);
    void send(JSDOMGlobalObject&, JSC::JSValue, DOMPromiseDeferred<void>&&);
    void closeWritable(DOMPromiseDeferred<void>&&);
    void closeUsingReason(JSC::JSValue);
    void closeWebSocket(std::optional<uint16_t> code, const String& reason);
    void finish(bool wasClean, unsigned short code, const String& reason);

    enum class State : uint8_t { Connecting, Open, Closing, Closed };
    State m_state { State::Connecting };
    bool m_handshakeAborted { false };
    bool m_backpressure { false };
    URL m_url;
    RefPtr<ThreadableWebSocketChannel> m_channel;
    using PromiseAndWrapper = const std::pair<const Ref<DOMPromise>, const Ref<DeferredPromise>>;
    PromiseAndWrapper m_opened;
    PromiseAndWrapper m_closed;
    RefPtr<Source> m_source; // From the opening on: the stream was connected.
    RefPtr<WritableStream> m_writable;
    RefPtr<AbortSignal> m_signal;
    std::optional<uint32_t> m_abortAlgorithm;
    // What the channel has yet to send. A write resolves once no more than 64 KiB waits, writable.close()
    // once the connection closed.
    uint64_t m_bufferedAmount { 0 };
    std::unique_ptr<DOMPromiseDeferred<void>> m_write;
    std::unique_ptr<DOMPromiseDeferred<void>> m_close;
    RefPtr<PendingActivity<WebSocketStream>> m_pendingActivity;
};

} // namespace WebCore

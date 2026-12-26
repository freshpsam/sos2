#pragma once

#include "ActiveDOMObject.h"
#include "JSDOMPromiseDeferredForward.h"
#include "SharedBuffer.h"
#include <wtf/Deque.h>
#include <wtf/RefCounted.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/UniqueRef.h>
#include <wtf/text/WTFString.h>

namespace JSC {
class ArrayBuffer;
class ArrayBufferView;
}

namespace WebCore {

class Exception;
class ImageDecoder;
class ReadableStream;
class ReadableStreamToSharedBufferSink;
class WebCodecsImageTrack;
class WebCodecsImageTrackList;
class WebCodecsVideoFrame;

template<typename> class ExceptionOr;

// The WebCodecs ImageDecoder interface, on top of the platform ImageDecoder.
class WebCodecsImageDecoder : public RefCounted<WebCodecsImageDecoder>, public ActiveDOMObject {
    WTF_MAKE_TZONE_ALLOCATED(WebCodecsImageDecoder);
public:
    struct Init {
        String type;
        Variant<Ref<JSC::ArrayBufferView>, Ref<JSC::ArrayBuffer>, Ref<ReadableStream>> data;
        Vector<Ref<JSC::ArrayBuffer>> transfer;
    };
    struct DecodeOptions {
        unsigned frameIndex { 0 };
    };
    struct DecodeResult {
        Ref<WebCodecsVideoFrame> image;
        bool complete { false };
    };

    static ExceptionOr<Ref<WebCodecsImageDecoder>> create(ScriptExecutionContext&, Init&&);
    ~WebCodecsImageDecoder();

    // ActiveDOMObject.
    void ref() const final { RefCounted::ref(); }
    void deref() const final { RefCounted::deref(); }

    const String& type() const { return m_type; }
    bool complete() const { return m_isComplete; }
    using CompletedPromise = DOMPromiseProxy<IDLUndefined>;
    CompletedPromise& completed() { return m_completedPromise.get(); }
    WebCodecsImageTrackList& tracks() { return m_tracks.get(); }

    void decode(DecodeOptions&&, Ref<DeferredPromise>&&);
    void reset();
    void close();

    static void isTypeSupported(const String&, DOMPromiseDeferred<IDLBoolean>&&);

    void selectTrack(WebCodecsImageTrack&, bool selected);

private:
    WebCodecsImageDecoder(ScriptExecutionContext&, String&& type);

    // ActiveDOMObject.
    void stop() final;
    bool virtualHasPendingActivity() const final;

    void readStream(ReadableStream&);
    void dataChanged();
    void updateDecoder();
    void processDecodeRequests();
    void resetDecoder(const Exception&);
    void closeDecoder(Exception&&);

    struct DecodeRequest {
        unsigned frameIndex;
        Ref<DeferredPromise> promise;
    };

    String m_type;
    SharedBufferBuilder m_data;
    RefPtr<ImageDecoder> m_decoder;
    unsigned m_frameIndex { 0 }; // that it is at
    int64_t m_timestamp { 0 }; // of that frame, in microseconds
    RefPtr<ReadableStream> m_stream;
    RefPtr<ReadableStreamToSharedBufferSink> m_sink;
    const Ref<WebCodecsImageTrackList> m_tracks;
    const UniqueRef<CompletedPromise> m_completedPromise;
    Deque<DecodeRequest> m_decodeRequests;
    bool m_isComplete { false };
    bool m_isClosed { false };
};

} // namespace WebCore

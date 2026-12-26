#include "config.h"
#include "WebCodecsImageDecoder.h"

#include "ContextDestructionObserverInlines.h"
#include "DOMPromiseProxy.h"
#include "ExceptionOr.h"
#include "ImageDecoder.h"
#include "JSDOMConvertBoolean.h"
#include "JSDOMConvertDictionary.h"
#include "JSDOMPromiseDeferred.h"
#include "JSWebCodecsImageDecoder.h"
#include "MIMETypeRegistry.h"
#include "NativeImage.h"
#include "ReadableStream.h"
#include "ReadableStreamToSharedBufferSink.h"
#include "WebCodecsImageTrack.h"
#include "WebCodecsImageTrackList.h"
#include "WebCodecsVideoFrame.h"
#include <JavaScriptCore/ArrayBuffer.h>
#include <JavaScriptCore/ArrayBufferView.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebCore {

WTF_MAKE_TZONE_ALLOCATED_IMPL(WebCodecsImageDecoder);

// https://w3c.github.io/webcodecs/#imagedecoder-constructor
ExceptionOr<Ref<WebCodecsImageDecoder>> WebCodecsImageDecoder::create(ScriptExecutionContext& context, Init&& init)
{
    if (init.type.containsOnly<isASCIIWhitespace>())
        return Exception { ExceptionCode::TypeError, "The type is empty"_s };

    RefPtr<ReadableStream> stream;
    std::span<const uint8_t> data;
    bool isValidData = WTF::switchOn(init.data, [&](const Ref<ReadableStream>& readableStream) {
        stream = readableStream.ptr();
        return !readableStream->isLocked() && !readableStream->isDisturbed();
    }, [&](const auto& buffer) {
        data = buffer->span();
        return !buffer->isDetached() && !data.empty();
    });
    if (!isValidData)
        return Exception { ExceptionCode::TypeError, "The data is empty, detached, locked or disturbed"_s };

    for (size_t index = 0; index < init.transfer.size(); ++index) {
        Ref buffer = init.transfer[index];
        if (buffer->isDetached() || !buffer->isDetachable())
            return Exception { ExceptionCode::DataCloneError, "A transferred buffer cannot be detached"_s };
        for (size_t otherIndex = 0; otherIndex < index; ++otherIndex) {
            if (init.transfer[otherIndex].ptr() == buffer.ptr())
                return Exception { ExceptionCode::DataCloneError, "A buffer is transferred twice"_s };
        }
    }

    Ref decoder = adoptRef(*new WebCodecsImageDecoder(context, WTF::move(init.type)));
    decoder->suspendIfNeeded();

    if (!MIMETypeRegistry::isSupportedImageMIMEType(decoder->m_type)) {
        queueTaskKeepingObjectAlive(decoder.get(), TaskSource::MediaElement, [](auto& imageDecoder) {
            imageDecoder.closeDecoder(Exception { ExceptionCode::NotSupportedError, "The image type is not supported"_s });
        });
    } else if (stream)
        decoder->readStream(*stream);
    else {
        decoder->m_data.append(data);
        decoder->m_isComplete = true;
        decoder->m_completedPromise->resolve();
        queueTaskKeepingObjectAlive(decoder.get(), TaskSource::MediaElement, [](auto& imageDecoder) {
            imageDecoder.dataChanged();
        });
    }

    // The data has been copied, so transferring only detaches the buffers.
    for (auto& buffer : init.transfer) {
        JSC::ArrayBufferContents contents;
        buffer->transferTo(context.vm(), contents);
    }

    return decoder;
}

WebCodecsImageDecoder::WebCodecsImageDecoder(ScriptExecutionContext& context, String&& type)
    : ActiveDOMObject(&context)
    , m_type(WTF::move(type))
    , m_tracks(WebCodecsImageTrackList::create())
    , m_completedPromise(makeUniqueRef<CompletedPromise>())
{
}

WebCodecsImageDecoder::~WebCodecsImageDecoder() = default;

void WebCodecsImageDecoder::readStream(ReadableStream& stream)
{
    m_stream = &stream;
    Ref sink = ReadableStreamToSharedBufferSink::create([weakThis = WeakPtr { *this }](auto&& result) {
        RefPtr protectedThis = weakThis.get();
        if (!protectedThis || protectedThis->m_isClosed)
            return;
        WTF::switchOn(result, [&](std::span<const uint8_t> chunk) {
            protectedThis->m_data.append(chunk);
            protectedThis->dataChanged();
        }, [&](std::nullptr_t) {
            protectedThis->m_isComplete = true;
            protectedThis->m_stream = nullptr;
            protectedThis->m_completedPromise->resolve();
            protectedThis->dataChanged();
        }, [&](const auto&) {
            protectedThis->closeDecoder(Exception { ExceptionCode::NotReadableError, "The image data could not be read"_s });
        });
    });
    m_sink = sink.ptr();
    sink->pipeFrom(stream);
}

static float repetitionCountForTrack(RepetitionCount repetitionCount)
{
    // The platform counts plays, ImageTrack counts the repetitions after the first play.
    if (repetitionCount == RepetitionCountInfinite)
        return std::numeric_limits<float>::infinity();
    return std::max(repetitionCount - 1, 0);
}

void WebCodecsImageDecoder::updateDecoder()
{
    RefPtr data = m_data.buffer();
    if (!m_decoder && data) {
        // Unpremultiplied, as a VideoFrame keeps its pixels.
        m_decoder = ImageDecoder::create(*data, m_type, AlphaOption::NotPremultiplied, GammaAndColorProfileOption::Applied);
        m_frameIndex = 0;
        m_timestamp = 0;
    }
    if (RefPtr decoder = m_decoder)
        decoder->setData(*data, m_isComplete);
}

void WebCodecsImageDecoder::dataChanged()
{
    if (m_isClosed)
        return;

    updateDecoder();
    RefPtr decoder = m_decoder;
    if (!decoder || !decoder->isSizeAvailable()) {
        if (m_isComplete || (decoder && decoder->encodedDataStatus() == EncodedDataStatus::Error))
            closeDecoder(Exception { ExceptionCode::EncodingError, "The image could not be decoded"_s });
        return;
    }

    auto frameCount = static_cast<unsigned>(decoder->frameCount());
    if (!m_tracks->length() && (frameCount || m_isComplete)) {
        // Images have a single track.
        Ref track = WebCodecsImageTrack::create(*this);
        m_tracks->append(track.copyRef());
        m_tracks->select(track.ptr());
        m_tracks->ready().resolve();
    }
    if (RefPtr track = m_tracks->item(0)) {
        // An animated GIF says so before its first frame, by how often it repeats.
        auto repetitionCount = decoder->repetitionCount();
        bool animated = frameCount > 1 || (repetitionCount != RepetitionCountNone && repetitionCount != RepetitionCountOnce);
        track->update(animated, frameCount, animated ? repetitionCountForTrack(repetitionCount) : 0);
    }

    processDecodeRequests();
}

// Requests complete in order, each waiting for the data of its frame. The
// platform decoder takes the frames in order too, as one may build on those
// before it, whose durations also give its timestamp. It keeps only the one it
// is at: a request for an earlier one starts over.
void WebCodecsImageDecoder::processDecodeRequests()
{
    RefPtr context = scriptExecutionContext();
    while (!m_decodeRequests.isEmpty() && context) {
        RefPtr track = m_tracks->selectedTrack();
        if (!track || !m_decoder)
            return;

        unsigned frameIndex = m_decodeRequests.first().frameIndex;
        if (frameIndex >= track->frameCount()) {
            if (!m_isComplete)
                return;
            m_decodeRequests.takeFirst().promise->reject(Exception { ExceptionCode::RangeError, "The frame index is out of range"_s });
            continue;
        }

        if (frameIndex < m_frameIndex) {
            m_decoder = nullptr;
            updateDecoder();
        }
        RefPtr decoder = m_decoder;
        if (!decoder)
            return;
        PlatformImagePtr image;
        int64_t duration = 0;
        while (true) {
            image = decoder->createFrameImageAtIndex(m_frameIndex);
            if (!image || !decoder->frameIsCompleteAtIndex(m_frameIndex)) {
                if (m_isComplete || decoder->encodedDataStatus() == EncodedDataStatus::Error)
                    closeDecoder(Exception { ExceptionCode::EncodingError, "The frame could not be decoded"_s });
                return;
            }
            decoder->clearFrameBufferCache(m_frameIndex);
            duration = std::llround(decoder->frameDurationAtIndex(m_frameIndex).microseconds());
            if (m_frameIndex == frameIndex)
                break;
            m_timestamp += duration;
            ++m_frameIndex;
        }

        WebCodecsVideoFrame::Init init;
        init.timestamp = m_timestamp;
        if (track->animated())
            init.duration = static_cast<uint64_t>(duration);
        auto [rotation, flip] = WebCodecsVideoFrame::rotationAndFlip(decoder->frameOrientationAtIndex(frameIndex));
        init.rotation = static_cast<uint16_t>(rotation);
        init.flip = flip;

        auto request = m_decodeRequests.takeFirst();
        RefPtr nativeImage = NativeImage::create(WTF::move(image));
        if (!nativeImage) {
            request.promise->reject(Exception { ExceptionCode::EncodingError, "The frame could not be decoded"_s });
            continue;
        }
        auto frame = WebCodecsVideoFrame::create(*context, nativeImage.releaseNonNull(), WTF::move(init));
        if (frame.hasException()) {
            request.promise->reject(frame.releaseException());
            continue;
        }
        request.promise->resolve<IDLDictionary<DecodeResult>>(DecodeResult { frame.releaseReturnValue(), true });
    }
}

// https://w3c.github.io/webcodecs/#dom-imagedecoder-decode
void WebCodecsImageDecoder::decode(DecodeOptions&& options, Ref<DeferredPromise>&& promise)
{
    if (m_isClosed) {
        promise->reject(Exception { ExceptionCode::InvalidStateError, "The decoder is closed"_s });
        return;
    }
    if (m_tracks->length() && !m_tracks->selectedTrack()) {
        promise->reject(Exception { ExceptionCode::InvalidStateError, "No track is selected"_s });
        return;
    }
    m_decodeRequests.append({ options.frameIndex, WTF::move(promise) });
    // Later, so that an error closing the decoder also rejects the requests queued after this one.
    queueTaskKeepingObjectAlive(*this, TaskSource::MediaElement, [](auto& decoder) {
        decoder.processDecodeRequests();
    });
}

void WebCodecsImageDecoder::resetDecoder(const Exception& exception)
{
    for (auto& request : std::exchange(m_decodeRequests, { }))
        request.promise->reject(exception);
}

void WebCodecsImageDecoder::reset()
{
    resetDecoder(Exception { ExceptionCode::AbortError, "The decoder was reset"_s });
}

void WebCodecsImageDecoder::closeDecoder(Exception&& exception)
{
    if (m_isClosed)
        return;

    resetDecoder(exception);
    m_isClosed = true;
    m_type = emptyString();
    m_decoder = nullptr;
    m_data.reset();
    m_sink = nullptr;
    if (!m_tracks->length())
        m_tracks->ready().reject(exception, RejectAsHandled::Yes);
    m_tracks->clear();
    if (!m_isComplete)
        m_completedPromise->reject(exception, RejectAsHandled::Yes);

    // Last, as cancelling may run script.
    if (RefPtr stream = std::exchange(m_stream, nullptr))
        stream->cancel(WTF::move(exception));
}

void WebCodecsImageDecoder::close()
{
    closeDecoder(Exception { ExceptionCode::AbortError, "The decoder was closed"_s });
}

void WebCodecsImageDecoder::selectTrack(WebCodecsImageTrack& track, bool selected)
{
    if (m_isClosed || track.selected() == selected)
        return;
    m_tracks->select(selected ? &track : nullptr);
    resetDecoder(Exception { ExceptionCode::AbortError, "The selected track changed"_s });
}

void WebCodecsImageDecoder::isTypeSupported(const String& type, DOMPromiseDeferred<IDLBoolean>&& promise)
{
    promise.resolve(MIMETypeRegistry::isSupportedImageMIMEType(type));
}

void WebCodecsImageDecoder::stop()
{
    // Cancelling the stream here could run script.
    m_stream = nullptr;
    closeDecoder(Exception { ExceptionCode::AbortError, "The decoder was stopped"_s });
}

bool WebCodecsImageDecoder::virtualHasPendingActivity() const
{
    return !m_isClosed && (!m_isComplete || !m_decodeRequests.isEmpty());
}

} // namespace WebCore

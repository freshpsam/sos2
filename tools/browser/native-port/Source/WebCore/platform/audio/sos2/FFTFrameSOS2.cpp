#include "config.h"
#include "FFTFrame.h"

#if ENABLE(WEB_AUDIO)

#include <array>
#include <bit>
#include <wtf/Lock.h>
#include <wtf/StdLibExtras.h>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
extern "C" {
#include <libavutil/mem.h>
#include <libavutil/tx.h>
}
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

namespace {

// FFmpeg's real transforms start at 4 points; Web Audio's largest are the
// analyser's and the convolver's 32768.
constexpr unsigned minimumLog2Size = 2;
constexpr unsigned maximumLog2Size = 15;

// One size's FFmpeg transforms and the aligned buffers they work in, made at
// the size's first use and kept for the process. Frames run on the main
// thread, the audio thread and offline rendering at once, and a context must
// not, so each size has a lock.
struct Transforms {
    Lock lock;
    AVTXContext* forward WTF_GUARDED_BY_LOCK(lock) { nullptr };
    AVTXContext* inverse WTF_GUARDED_BY_LOCK(lock) { nullptr };
    av_tx_fn forwardFunction WTF_GUARDED_BY_LOCK(lock) { nullptr };
    av_tx_fn inverseFunction WTF_GUARDED_BY_LOCK(lock) { nullptr };
    float* samples WTF_GUARDED_BY_LOCK(lock) { nullptr };
    AVComplexFloat* bins WTF_GUARDED_BY_LOCK(lock) { nullptr };
};

std::array<Transforms, maximumLog2Size + 1> transformsBySize;

bool prepare(Transforms& transforms, unsigned size) WTF_REQUIRES_LOCK(transforms.lock)
{
    if (transforms.bins)
        return true;
    // The inverse divides by the size, so that it undoes the forward one.
    float scale = 1;
    float inverseScale = 1.0f / size;
    auto* samples = static_cast<float*>(av_malloc(size * sizeof(float)));
    auto* bins = static_cast<AVComplexFloat*>(av_malloc((size / 2 + 1) * sizeof(AVComplexFloat)));
    if (samples && bins
        && av_tx_init(&transforms.forward, &transforms.forwardFunction, AV_TX_FLOAT_RDFT, 0, size, &scale, 0) >= 0
        && av_tx_init(&transforms.inverse, &transforms.inverseFunction, AV_TX_FLOAT_RDFT, 1, size, &inverseScale, 0) >= 0) {
        transforms.samples = samples;
        transforms.bins = bins;
        return true;
    }
    av_tx_uninit(&transforms.forward);
    av_tx_uninit(&transforms.inverse);
    av_free(samples);
    av_free(bins);
    return false;
}

// Runs work with the size's transforms ready and locked; false for a size
// they cannot have.
template<typename Work>
bool withTransforms(unsigned size, unsigned log2Size, const Work& work)
{
    if (log2Size < minimumLog2Size || log2Size > maximumLog2Size || size != 1u << log2Size)
        return false;
    auto& transforms = transformsBySize[log2Size];
    Locker locker { transforms.lock };
    if (!prepare(transforms, size))
        return false;
    work(transforms);
    return true;
}

} // namespace

// Half the size in each array, packed as Accelerate's are, which FFTFrame.cpp
// and its callers expect: the DC bin's real value first, and the Nyquist
// bin's real value where the DC bin's imaginary zero would be. (WebCore
// copies no frames, nor makes empty ones, so those constructors are left out.)
FFTFrame::FFTFrame(unsigned fftSize)
    : m_FFTSize(fftSize)
    , m_log2FFTSize(std::bit_width(fftSize) - 1)
    , m_realData(fftSize / 2)
    , m_imagData(fftSize / 2)
{
}

FFTFrame::~FFTFrame() = default;

void FFTFrame::initialize()
{
}

void FFTFrame::doFFT(std::span<const float> data)
{
    auto realData = m_realData.span();
    auto imagData = m_imagData.span();
    bool done = withTransforms(m_FFTSize, m_log2FFTSize, [&](Transforms& transforms) {
        auto samples = unsafeMakeSpan(transforms.samples, m_FFTSize);
        auto input = data.first(std::min<size_t>(data.size(), m_FFTSize));
        memcpySpan(samples, input);
        zeroSpan(samples.subspan(input.size()));
        transforms.forwardFunction(transforms.forward, transforms.bins, transforms.samples, sizeof(float));
        size_t half = m_FFTSize / 2;
        auto bins = unsafeMakeSpan(transforms.bins, half + 1);
        realData[0] = bins[0].re;
        imagData[0] = bins[half].re;
        for (size_t i = 1; i < half; ++i) {
            realData[i] = bins[i].re;
            imagData[i] = bins[i].im;
        }
    });
    if (!done) {
        zeroSpan(realData);
        zeroSpan(imagData);
    }
}

void FFTFrame::doInverseFFT(std::span<float> data)
{
    auto output = data.first(std::min<size_t>(data.size(), m_FFTSize));
    bool done = withTransforms(m_FFTSize, m_log2FFTSize, [&](Transforms& transforms) {
        auto realData = m_realData.span();
        auto imagData = m_imagData.span();
        size_t half = m_FFTSize / 2;
        auto bins = unsafeMakeSpan(transforms.bins, half + 1);
        bins[0] = { realData[0], 0 };
        bins[half] = { imagData[0], 0 };
        for (size_t i = 1; i < half; ++i)
            bins[i] = { realData[i], imagData[i] };
        transforms.inverseFunction(transforms.inverse, transforms.samples, transforms.bins, sizeof(AVComplexFloat));
        memcpySpan(output, unsafeMakeSpan(transforms.samples, output.size()));
    });
    if (!done)
        zeroSpan(output);
}

int FFTFrame::minFFTSize()
{
    return 1 << minimumLog2Size;
}

} // namespace WebCore

#endif // ENABLE(WEB_AUDIO)

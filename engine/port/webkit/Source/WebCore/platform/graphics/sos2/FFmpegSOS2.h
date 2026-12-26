#pragma once

#include <climits>
#include <cstring>
#include <span>

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
#include <libavutil/tx.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

namespace WebCore {

// Gives a decoder the configuration that its stream came with, if any.
inline bool setExtradata(AVCodecContext& context, std::span<const uint8_t> configuration)
{
    if (configuration.empty())
        return true;
    if (configuration.size() > static_cast<size_t>(INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE))
        return false;
    context.extradata = static_cast<uint8_t*>(av_mallocz(configuration.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!context.extradata)
        return false;
    memcpy(context.extradata, configuration.data(), configuration.size());
    context.extradata_size = static_cast<int>(configuration.size());
    return true;
}

} // namespace WebCore

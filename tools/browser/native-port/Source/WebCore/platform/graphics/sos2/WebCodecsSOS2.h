#pragma once

#if ENABLE(WEB_CODECS)

#include "AudioDecoder.h"

namespace WebCore {

// WebCodecs' decoders on SOS2: FFmpeg's H.264, VP8 and VP9 (ARM32's FFmpeg
// has neither) for VideoDecoder and its audio decoders for AudioDecoder, on
// the codec's own thread. The browser installs the video one at start;
// platform/AudioDecoder.cpp calls the audio ones. Encoders stay unsupported.
void installWebCodecsSOS2();
bool isAudioDecoderCodecSupportedSOS2(StringView);
Ref<AudioDecoder::CreatePromise> createAudioDecoderSOS2(const String& codec, const AudioDecoder::Config&, AudioDecoder::OutputCallback&&);

} // namespace WebCore

#endif // ENABLE(WEB_CODECS)

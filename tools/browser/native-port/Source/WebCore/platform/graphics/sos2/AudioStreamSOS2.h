#pragma once

#include <algorithm>
#include <cstddef>
#include <sos2.h>

namespace WebCore::AudioStreamSOS2 {

// Media players (MediaRendererSOS2) and Web Audio's destination
// (platform/audio/sos2) each play through an SOS2 audio stream of their own
// (sos2_audio_open), which the kernel mixes with the others. Queues frames
// of silence on one, as many as it takes.
inline void writeSilence(int stream, size_t frames)
{
    constexpr size_t chunkFrames = 4096;
    // Not const: zeros in .bss take no room in the program file.
    static int16_t silence[chunkFrames * USER_AUDIO_CHANNELS];
    while (frames) {
        int taken = sos2_audio_write(stream, silence, std::min(frames, chunkFrames));
        if (taken <= 0)
            return;
        frames -= taken;
    }
}

} // namespace WebCore::AudioStreamSOS2

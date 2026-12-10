#pragma once

namespace WebCore::AudioStreamSOS2 {

// The process has one audio stream (sos2_audio_write): the first owner to
// ask for it keeps it until it lets go, and later ones follow the clock,
// silent. Media players (MediaRendererSOS2) and Web Audio's destination
// (platform/audio/sos2) share it this way. The stream starts with the pause
// that says whether it plays yet.
bool acquire(const void* owner, bool paused);
void release(const void* owner);

} // namespace WebCore::AudioStreamSOS2

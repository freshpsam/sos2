# Web Audio's platform layer: the destination, on an audio stream of its own
# while it is heard, and FFmpeg's real FFTs, demuxers, decoders and resampler.
list(APPEND WebCore_SOURCES
    platform/audio/sos2/AudioDestinationSOS2.cpp
    platform/audio/sos2/AudioFileReaderSOS2.cpp
    platform/audio/sos2/FFTFrameSOS2.cpp
)

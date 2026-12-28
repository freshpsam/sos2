include(platform/ImageDecoders.cmake)
include(platform/Skia.cmake)
include(platform/Adwaita.cmake)
include(platform/TextureMapper.cmake)

# CompressionStream's brotli (Modules/compression), whose encoder, 0.2 MiB
# compressed, ARM32 leaves out for the phones' boot partitions.
if (NOT WTF_CPU_ARM)
    list(APPEND WebCore_LIBRARIES ${SOS2_BROTLIENC} ${SOS2_BROTLICOMMON})
endif ()

# Leave room for Shell and TinyCC on the Nexus 5. Keep parsing, style and
# layout at -O2 to avoid the slowdown from -Os in those paths. Unified
# sources come bundled by top directory (UnifiedSource-html-1.cpp, etc.).
if (WTF_CPU_ARM)
    target_compile_options(WebCore PRIVATE -Os -fno-asynchronous-unwind-tables)
    foreach (group html dom css style layout rendering page)
        foreach (index RANGE 1 100)
            set_source_files_properties(
                ${WebCore_DERIVED_SOURCES_DIR}/unified-sources/UnifiedSource-${group}-${index}.cpp
                PROPERTIES COMPILE_OPTIONS -O2)
        endforeach ()
    endforeach ()
endif ()

# SOS2's media engine paints video itself, instead of handing its YUV pictures to
# the compositor as GStreamer does, and WebGL's canvas paints from pixels read
# back, not from textures (platform/graphics/sos2).
list(REMOVE_ITEM WebCore_SOURCES
    platform/graphics/texmap/GraphicsContextGLTextureMapperANGLE.cpp
    platform/graphics/texmap/coordinated/CoordinatedPlatformLayerBufferYUV.cpp
)

list(APPEND WebCore_PRIVATE_INCLUDE_DIRECTORIES
    "${WEBCORE_DIR}/crypto/sos2"
    "${WEBCORE_DIR}/platform/text/icu"
    "${WEBCORE_DIR}/platform/graphics/egl"
    "${WEBCORE_DIR}/platform/graphics/opengl"
    "${WEBCORE_DIR}/platform/graphics/sos2"
    "${WEBCORE_DIR}/platform/network/sos2"
    "${WEBCORE_DIR}/platform/sos2"
    "${WEBCORE_DIR}/platform/video-codecs"
    "${THIRDPARTY_DIR}/ANGLE/include"
)
list(APPEND WebCore_SOURCES
    # Web Audio's platform layer: the destination, on an audio stream of its own
    # while it is heard, and FFmpeg's real FFTs, demuxers, decoders and resampler.
    platform/audio/sos2/AudioDestinationSOS2.cpp
    platform/audio/sos2/AudioFileReaderSOS2.cpp
    platform/audio/sos2/FFTFrameSOS2.cpp
    # Web Crypto on Mbed TLS, the TLS library the browser already links. Ed25519,
    # X25519, Ed448 and X448 use small field implementations of their own
    # (Curve25519SOS2, Curve448SOS2); the modern algorithms' AES-OCB, Keccak,
    # Argon2, ML-KEM, ML-DSA and hybrid KEMs are SOS2's too.
    crypto/gcrypt/SerializedCryptoKeyWrapGCrypt.cpp # Upstream's, which wraps nothing and needs no GCrypt.
    crypto/sos2/AesOcbSOS2.cpp
    crypto/sos2/Argon2SOS2.cpp
    crypto/sos2/CryptoAlgorithmsModernSOS2.cpp
    crypto/sos2/CryptoAlgorithmsPQSOS2.cpp
    crypto/sos2/CryptoAlgorithmsSOS2.cpp
    crypto/sos2/CryptoClientSOS2.cpp
    crypto/sos2/CryptoKeyECSOS2.cpp
    crypto/sos2/CryptoKeyOKPSOS2.cpp
    crypto/sos2/CryptoKeyRSASOS2.cpp
    crypto/sos2/CryptoUtilitiesSOS2.cpp
    crypto/sos2/Curve25519SOS2.cpp
    crypto/sos2/Curve448SOS2.cpp
    crypto/sos2/HybridKEMSOS2.cpp
    crypto/sos2/KeccakSOS2.cpp
    crypto/sos2/MLDSASOS2.cpp
    crypto/sos2/MLKEMSOS2.cpp
    # IndexedDB's server (programs/browser/storage/indexeddb.cpp) encodes key
    # paths with them (Modules/indexeddb/server/IDBSerialization.cpp).
    platform/generic/KeyedDecoderGeneric.cpp
    platform/generic/KeyedEncoderGeneric.cpp
    platform/generic/ScrollbarsControllerGeneric.cpp
    platform/graphics/opentype/OpenTypeVerticalData.cpp
    platform/text/Hyphenation.cpp
    platform/text/LocaleICU.cpp
    platform/unix/LoggingUnix.cpp
    platform/graphics/adwaita/SwitchAdwaita.cpp
    platform/graphics/sos2/AudioQueueSOS2.cpp
    platform/graphics/sos2/DropShadowSOS2.cpp
    platform/graphics/sos2/ISOBMFFParserSOS2.cpp
    platform/graphics/sos2/MediaFileSOS2.cpp
    platform/graphics/sos2/MediaPlayerPrivateSOS2.cpp
    platform/graphics/sos2/MediaRendererSOS2.cpp
    platform/graphics/sos2/MediaSampleSOS2.cpp
    platform/graphics/sos2/MediaSourcePrivateSOS2.cpp
    platform/graphics/sos2/SourceBufferPrivateSOS2.cpp
    platform/graphics/sos2/VideoFrameSOS2.cpp
    platform/graphics/sos2/WebCodecsSOS2.cpp
    platform/graphics/sos2/YUVScalerSOS2.cpp
    platform/graphics/sos2/GraphicsContextGLSOS2.cpp
    platform/graphics/sos2/WOFFFileFormatSOS2.cpp
    platform/sos2/PlatformScreenSOS2.cpp
    platform/graphics/PlatformDisplay.cpp
    platform/graphics/egl/GLContext.cpp
    platform/graphics/egl/GLContextWrapper.cpp
    platform/graphics/egl/GLDisplay.cpp
    platform/graphics/egl/GLFence.cpp
    platform/sos2/SystemFontDatabaseSOS2.cpp
    platform/sos2/MIMETypeRegistrySOS2.cpp
    platform/sos2/SharedMemorySOS2.cpp
    platform/sos2/PlatformKeyboardEventSOS2.cpp
    platform/sos2/PasteboardSOS2.cpp
    platform/sos2/DragDataSOS2.cpp
    platform/sos2/ThreadBudgetSOS2.cpp
    platform/skia/DragImageSkia.cpp
    accessibility/playstation/AccessibilityObjectPlayStation.cpp
    accessibility/sos2/AXObjectCacheSOS2.cpp
    editing/libwpe/EditorLibWPE.cpp
    page/glib/DragControllerGLib.cpp
    platform/network/sos2/NetworkStateNotifierSOS2.cpp
    platform/network/sos2/NetworkStorageSessionSOS2.cpp
    platform/network/sos2/ResourceResponseSOS2.cpp
)
# Web fonts in WOFF or WOFF2 are unpacked once, with FreeType's own interface
# (platform/graphics/sos2/WOFFFileFormatSOS2.cpp). Only that file needs its
# headers; Skia brings FreeType to the link.
set_property(SOURCE platform/graphics/sos2/WOFFFileFormatSOS2.cpp APPEND PROPERTY INCLUDE_DIRECTORIES ${FREETYPE_INCLUDE_DIRS})
list(APPEND WebCore_PRIVATE_FRAMEWORK_HEADERS
    # The crypto client the browser gives its pages, for keys in structured clones.
    crypto/sos2/CryptoClientSOS2.h
    # A select element's menu (the browser's chrome client).
    html/FallbackPopupMenu.h
    # WebCodecs' decoders, which the browser installs at start.
    platform/graphics/sos2/WebCodecsSOS2.h
    platform/sos2/PlatformScreenSOS2.h
    # The frames the browser has presented, which it counts for canvases.
    platform/sos2/PresentedFramesSOS2.h
    platform/sos2/ThreadBudgetSOS2.h
    platform/network/sos2/CertificateInfo.h
    platform/network/sos2/AuthenticationChallenge.h
    platform/network/sos2/ResourceRequest.h
    platform/network/sos2/ResourceResponse.h
    platform/network/sos2/ResourceError.h
)

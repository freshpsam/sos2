include(platform/ImageDecoders.cmake)
include(platform/Skia.cmake)
include(platform/Adwaita.cmake)
include(platform/TextureMapper.cmake)
include(platform/audio/sos2/WebAudioSOS2.cmake)
include(crypto/sos2/CryptoSOS2.cmake)

# The Gamepad API's pads, which the kernel reads from USB (SYS_GAMEPAD_READ);
# the browser installs the provider at start.
if (ENABLE_GAMEPAD)
    list(APPEND WebCore_SOURCES platform/gamepad/sos2/GamepadProviderSOS2.cpp)
    list(APPEND WebCore_PRIVATE_FRAMEWORK_HEADERS platform/gamepad/sos2/GamepadProviderSOS2.h)
endif ()

# CompressionStream's brotli (Modules/compression in the page patch), whose
# encoder, 0.2 MiB compressed, ARM32 leaves out for the phones' boot
# partitions.
if (NOT WTF_CPU_ARM)
    list(APPEND WebCore_LIBRARIES ${SOS2_BROTLIENC} ${SOS2_BROTLICOMMON})
endif ()

# ARM32 builds the code pages run least, or least of, for size: the
# JavaScript bindings (a quarter of WebCore's code), SVG, editing, the
# inspector's backend, the Modules (Web Audio, WebCodecs, IndexedDB and the
# other APIs' glue), workers and the like, so that the Nexus 5's system fits
# its 22 MiB boot partition. Unified sources come bundled by top directory
# (UnifiedSource-svg-3.cpp); a bundle that does not exist takes no harm.
if (WTF_CPU_ARM)
    foreach (group JSBindings svg inspector editing accessibility xml mathml crypto fileapi history
                   worklets Modules workers)
        foreach (index RANGE 1 100)
            set_source_files_properties(
                ${WebCore_DERIVED_SOURCES_DIR}/unified-sources/UnifiedSource-${group}-${index}.cpp
                PROPERTIES COMPILE_OPTIONS -Os)
        endforeach ()
    endforeach ()
endif ()

# Coordinated layers without a scrolling thread: WebCore scrolls them on the
# page thread, so the coordinated scrolling tree (ASYNC_SCROLLING) is left out.
list(REMOVE_ITEM WebCore_SOURCES
    page/scrolling/coordinated/ScrollerCoordinated.cpp
    page/scrolling/coordinated/ScrollerPairCoordinated.cpp
    page/scrolling/coordinated/ScrollingStateNodeCoordinated.cpp
    page/scrolling/coordinated/ScrollingStateScrollingNodeCoordinated.cpp
    page/scrolling/coordinated/ScrollingTreeCoordinated.cpp
    page/scrolling/coordinated/ScrollingTreeFixedNodeCoordinated.cpp
    page/scrolling/coordinated/ScrollingTreeFrameScrollingNodeCoordinated.cpp
    page/scrolling/coordinated/ScrollingTreeOverflowScrollProxyNodeCoordinated.cpp
    page/scrolling/coordinated/ScrollingTreeOverflowScrollingNodeCoordinated.cpp
    page/scrolling/coordinated/ScrollingTreePositionedNodeCoordinated.cpp
    page/scrolling/coordinated/ScrollingTreeScrollingNodeDelegateCoordinated.cpp
    page/scrolling/coordinated/ScrollingTreeStickyNodeCoordinated.cpp
)
list(REMOVE_ITEM WebCore_PRIVATE_FRAMEWORK_HEADERS
    page/scrolling/coordinated/ScrollingTreeCoordinated.h
)
# YUV layer buffers carry GStreamer video frames; SOS2's media engine paints
# its own (platform/graphics/sos2).
list(REMOVE_ITEM WebCore_SOURCES
    platform/graphics/texmap/coordinated/CoordinatedPlatformLayerBufferYUV.cpp
)
# WebGL's canvas paints from pixels read back (GraphicsContextGLSOS2), not
# from textures handed to the compositor, which these files implement.
list(REMOVE_ITEM WebCore_SOURCES
    platform/graphics/texmap/GraphicsContextGLTextureMapperANGLE.cpp
    platform/graphics/texmap/TextureMapperGCGLPlatformLayer.cpp
    platform/graphics/texmap/coordinated/GraphicsContextGLTextureMapperANGLECoordinated.cpp
)

list(APPEND WebCore_PRIVATE_INCLUDE_DIRECTORIES
    "${WEBCORE_DIR}/platform/text/icu"
    "${WEBCORE_DIR}/platform/graphics/opentype"
    "${WEBCORE_DIR}/platform/graphics/egl"
    "${WEBCORE_DIR}/platform/graphics/opengl"
    "${WEBCORE_DIR}/platform/graphics/texmap"
    "${WEBCORE_DIR}/platform/graphics/sos2"
    "${WEBCORE_DIR}/platform/network/sos2"
    "${WEBCORE_DIR}/platform/sos2"
    "${WEBCORE_DIR}/platform/video-codecs"
    "${THIRDPARTY_DIR}/ANGLE/include"
)
list(APPEND WebCore_SOURCES
    # IndexedDB's server (programs/browser/web_indexeddb.cpp) encodes key
    # paths with them (Modules/indexeddb/server/IDBSerialization.cpp).
    platform/generic/KeyedDecoderGeneric.cpp
    platform/generic/KeyedEncoderGeneric.cpp
    platform/generic/ScrollbarsControllerGeneric.cpp
    platform/graphics/opentype/OpenTypeVerticalData.cpp
    platform/text/Hyphenation.cpp
    platform/text/LocaleICU.cpp
    platform/unix/LoggingUnix.cpp
    platform/graphics/adwaita/SwitchAdwaita.cpp
    platform/graphics/sos2/AudioStreamSOS2.cpp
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
    platform/sos2/PlatformSupportSOS2.cpp
    platform/sos2/PasteboardSOS2.cpp
    platform/sos2/DragDataSOS2.cpp
    platform/skia/DragImageSkia.cpp
    editing/sos2/EditorSOS2.cpp
    platform/network/sos2/NetworkTypesSOS2.cpp
    platform/network/sos2/NetworkUnavailableSOS2.cpp
)
# Web fonts in WOFF or WOFF2 are unpacked once, with FreeType's own interface
# (platform/graphics/sos2/WOFFFileFormatSOS2.cpp). Only that file needs its
# headers; Skia brings FreeType to the link.
set_property(SOURCE platform/graphics/sos2/WOFFFileFormatSOS2.cpp APPEND PROPERTY INCLUDE_DIRECTORIES ${FREETYPE_INCLUDE_DIRS})
list(APPEND WebCore_PRIVATE_FRAMEWORK_HEADERS
    # A select element's menu (the browser's chrome client).
    html/FallbackPopupMenu.h
    # WebCodecs' decoders, which the browser installs at start.
    platform/graphics/sos2/WebCodecsSOS2.h
    platform/sos2/PlatformScreenSOS2.h
    platform/network/sos2/CertificateInfo.h
    platform/network/sos2/AuthenticationChallenge.h
    platform/network/sos2/ResourceRequest.h
    platform/network/sos2/ResourceResponse.h
    platform/network/sos2/ResourceError.h
)

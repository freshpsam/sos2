# WebCore and JavaScriptCore for one static program; no GLib, Linux ABI, window server or loader.
include(OptionsJSCOnly)
set(CMAKE_DL_LIBS "")
remove_definitions(-DBUILDING_JSCONLY__)
add_definitions(-DBUILDING_SOS2__)
set(ENABLE_WEBCORE ON)
set(ENABLE_TOOLS OFF)
set(ENABLE_API_TESTS OFF)
# OptionsJSCOnly wants Capstone on ARM32, for a JIT that is not there.
set(USE_CAPSTONE OFF)
# OptionsJSCOnly turns WebGL off; ENABLE_WEBGL from engine/webkit.py
# decides (ANGLE over Mesa: Source/ThirdParty/ANGLE/PlatformSOS2.cmake).
unset(ENABLE_WEBGL)

# Native ICU uses static data and U_ENABLE_DYLOAD=0. FindICU otherwise adds dl
# merely because the build host is Unix; make the real static dependencies explicit.
set_property(TARGET ICU::uc PROPERTY INTERFACE_LINK_LIBRARIES ICU::data)
set_property(TARGET ICU::i18n PROPERTY INTERFACE_LINK_LIBRARIES ICU::uc)
find_package(HarfBuzz 2.7.4 REQUIRED COMPONENTS ICU)
find_package(Freetype REQUIRED)
# WebCore unpacks WOFF and WOFF2 web fonts with FreeType's own readers
# (WOFFFileFormatSOS2.cpp), so libwoff2 (USE_WOFF2) stays out. FreeType is
# built to need brotli (engine/libraries.py), and its static library
# leaves brotli's decoder to the final link, where the browser's br responses
# and DecompressionStream use it too (programs/http/client.cpp). CompressionStream
# makes brotli with its encoder (Source/WebCore/PlatformSOS2.cmake).
SET_AND_EXPOSE_TO_BUILD(HAVE_WOFF_SUPPORT ON)
find_library(SOS2_BROTLIDEC brotlidec REQUIRED)
find_library(SOS2_BROTLIENC brotlienc REQUIRED)
find_library(SOS2_BROTLICOMMON brotlicommon REQUIRED)
set_property(TARGET Freetype::Freetype APPEND PROPERTY INTERFACE_LINK_LIBRARIES "${SOS2_BROTLIDEC}" "${SOS2_BROTLICOMMON}")
find_package(JPEG REQUIRED)
find_package(PNG REQUIRED)
find_package(WebP REQUIRED COMPONENTS demux mux)
find_library(SOS2_SHARPYUV sharpyuv REQUIRED)
set_property(TARGET WebP::libwebp APPEND PROPERTY INTERFACE_LINK_LIBRARIES "${SOS2_SHARPYUV}")
# AVIF images decode with static libavif over dav1d (engine/libraries.py),
# off on ARM32. dav1d's pkg-config file asks for -pthread, which bare-metal
# GCC rejects; SOS2 programs always have threads.
if (USE_AVIF)
    find_package(AVIF 0.9.0 REQUIRED)
    find_library(SOS2_DAV1D dav1d REQUIRED)
    set_target_properties(AVIF::AVIF PROPERTIES INTERFACE_COMPILE_OPTIONS "" INTERFACE_LINK_LIBRARIES "${SOS2_DAV1D}")
endif ()
find_package(LibXml2 REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(ZLIB REQUIRED)
if (NOT TARGET SQLite3::SQLite3)
    add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
endif ()
find_library(SOS2_MBEDCRYPTO mbedcrypto REQUIRED)
find_library(SOS2_MBEDTLS mbedtls REQUIRED)
find_library(SOS2_MBEDX509 mbedx509 REQUIRED)

# WebCore also gates native mouse selection/autoscroll behind DRAG_SUPPORT.
# The embedding's empty DragClient still declines OS data-transfer sessions.
# Texture mapper and coordinated graphics are on for WebCore's layer rules
# (which elements get layers, tiled contents, scrollbars), which SOS2's
# compositor (programs/browser/compositor.h) follows; their GPU code is
# built and never runs. EGL and OpenGL ES come from static Mesa. Web Audio's
# HRTF panner reads its impulse responses from one file, as Cocoa's and
# GStreamer's do (platform/audio/sos2/AudioFileReaderSOS2.cpp).
foreach (feature USE_SKIA USE_HARFBUZZ USE_FONT_VARIANT_VIA_FEATURES USE_THEME_ADWAITA ENABLE_DRAG_SUPPORT
                 USE_TEXTURE_MAPPER USE_COORDINATED_GRAPHICS USE_CONCATENATED_IMPULSE_RESPONSES)
    SET_AND_EXPOSE_TO_BUILD(${feature} TRUE)
endforeach ()
# A service worker registration's notifications (showNotification(),
# getNotifications(), NotificationEvent), as WPE's PlatformEnableGlib.h has
# them; programs/browser/workers/service_workers.cpp keeps them.
SET_AND_EXPOSE_TO_BUILD(ENABLE_NOTIFICATION_EVENT TRUE)

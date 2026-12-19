# Native static WebCore embedding; no GLib, Linux ABI, window server or loader.
include(OptionsJSCOnly)
set(CMAKE_DL_LIBS "")
remove_definitions(-DBUILDING_JSCONLY__)
add_definitions(-DBUILDING_SOS2__)
set(ENABLE_WEBCORE ON)
set(ENABLE_WEBKIT OFF)
set(ENABLE_WEBKIT_LEGACY OFF)
set(ENABLE_WEBINSPECTORUI OFF)
set(ENABLE_TOOLS OFF)
# OptionsJSCOnly turns WebGL off; ENABLE_WEBGL from tools/build_native_webkit.py
# decides (ANGLE over Mesa: Source/ThirdParty/ANGLE/PlatformSOS2.cmake).
unset(ENABLE_WEBGL)
set(WebCore_LIBRARY_TYPE STATIC)
set(PAL_LIBRARY_TYPE STATIC)
set(JavaScriptCore_LIBRARY_TYPE STATIC)
set(WTF_LIBRARY_TYPE STATIC)
set(bmalloc_LIBRARY_TYPE STATIC)

find_package(ICU 70.1 REQUIRED COMPONENTS data i18n uc)
# Native ICU uses static data and U_ENABLE_DYLOAD=0. FindICU otherwise adds dl
# merely because the build host is Unix; make the real static dependencies explicit.
set_property(TARGET ICU::uc PROPERTY INTERFACE_LINK_LIBRARIES ICU::data)
set_property(TARGET ICU::i18n PROPERTY INTERFACE_LINK_LIBRARIES ICU::uc)
find_package(HarfBuzz 2.7.4 REQUIRED COMPONENTS ICU)
find_package(Freetype REQUIRED)
# WebCore unpacks WOFF and WOFF2 web fonts with FreeType's own readers
# (WOFFFileFormatSOS2.cpp), so libwoff2 (USE_WOFF2) stays out. FreeType is
# built to need brotli (tools/build_native_render.py), and its static library
# leaves brotli's decoder to the final link, where the browser's br responses
# and DecompressionStream use it too (http_client.cpp). CompressionStream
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
# AVIF images decode with static libavif over dav1d (tools/build_native_render.py),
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
# compositor (programs/browser/web_compositor.h) follows; their GPU code is
# built and never runs. EGL and OpenGL ES come from static Mesa. Web Audio's
# HRTF panner reads its impulse responses from one file, as Cocoa's and
# GStreamer's do (platform/audio/sos2/AudioFileReaderSOS2.cpp).
foreach (feature USE_SKIA USE_HARFBUZZ USE_FONT_VARIANT_VIA_FEATURES USE_THEME_ADWAITA ENABLE_DRAG_SUPPORT
                 USE_TEXTURE_MAPPER USE_COORDINATED_GRAPHICS USE_CONCATENATED_IMPULSE_RESPONSES)
    SET_AND_EXPOSE_TO_BUILD(${feature} TRUE)
endforeach ()
foreach (feature USE_GLIB USE_SOUP USE_CURL USE_CAIRO USE_FREETYPE USE_LIBEPOXY USE_EGL USE_OPENGL USE_OPENGL_ES
                 USE_GSTREAMER USE_ATSPI USE_ATK
                 ENABLE_ACCESSIBILITY USE_UNIX_DOMAIN_SOCKETS)
    SET_AND_EXPOSE_TO_BUILD(${feature} FALSE)
endforeach ()
# A service worker registration's notifications (showNotification(),
# getNotifications(), NotificationEvent), as WPE's PlatformEnableGlib.h has
# them; programs/browser/web_serviceworkers.cpp keeps them.
SET_AND_EXPOSE_TO_BUILD(ENABLE_NOTIFICATION_EVENT TRUE)

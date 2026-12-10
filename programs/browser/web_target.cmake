add_executable(sos2-browser "${SOS2_ROOT}/programs/browser/web_main.cpp" "${SOS2_ROOT}/programs/browser/web_platform.cpp" "${SOS2_ROOT}/programs/browser/web_content.cpp" "${SOS2_ROOT}/programs/browser/web_input.cpp")
target_sources(sos2-browser PRIVATE "${SOS2_ROOT}/programs/browser/http_parser.cpp" "${SOS2_ROOT}/programs/browser/http_client.cpp" "${SOS2_ROOT}/programs/browser/web_network.cpp" "${SOS2_ROOT}/programs/browser/web_navigation.cpp")
target_sources(sos2-browser PRIVATE "${SOS2_ROOT}/programs/browser/http2_session.cpp")
target_sources(sos2-browser PRIVATE "${SOS2_ROOT}/programs/browser/web_websocket.cpp")
target_sources(sos2-browser PRIVATE "${SOS2_ROOT}/programs/browser/web_downloads.cpp" "${SOS2_ROOT}/programs/browser/web_notifications.cpp")
target_sources(sos2-browser PRIVATE "${SOS2_ROOT}/programs/browser/web_state.cpp" "${SOS2_ROOT}/programs/browser/web_storage.cpp" "${SOS2_ROOT}/programs/browser/web_indexeddb.cpp")
target_sources(sos2-browser PRIVATE "${SOS2_ROOT}/programs/browser/web_cachestorage.cpp" "${SOS2_ROOT}/programs/browser/web_filesystem.cpp")
target_sources(sos2-browser PRIVATE "${SOS2_ROOT}/programs/browser/web_workers.cpp" "${SOS2_ROOT}/programs/browser/web_serviceworkers.cpp")
target_sources(sos2-browser PRIVATE "${SOS2_ROOT}/programs/browser/web_browser.cpp" "${SOS2_ROOT}/programs/browser/web_compositor.cpp" "${SOS2_ROOT}/programs/browser/web_bar.cpp" "${SOS2_ROOT}/programs/browser/web_picker.cpp")
if (USE_MIMALLOC)
    # Replaces the C library's malloc family with mimalloc (see web_malloc.c).
    target_sources(sos2-browser PRIVATE "${SOS2_ROOT}/programs/browser/web_malloc.c")
endif ()
target_link_libraries(sos2-browser PRIVATE WebCore JavaScriptCore WTF PAL bmalloc)
target_link_libraries(sos2-browser PRIVATE "${SOS2_MBEDTLS}" "${SOS2_MBEDX509}" "${SOS2_MBEDCRYPTO}" ZLIB::ZLIB)
# Content-Encoding: br (http_client.cpp) uses the brotli decoder that
# Freetype::Freetype brings to the link for WOFF2 fonts (OptionsSOS2.cmake).
# Naming it here as well moved it in the link order, which cost the Nexus 5's
# compressed image 15 KB.
find_library(SOS2_NGHTTP2 nghttp2 REQUIRED)
target_link_libraries(sos2-browser PRIVATE "${SOS2_NGHTTP2}")
target_link_libraries(sos2-browser PRIVATE SQLite3::SQLite3)
# The media engine's demuxers and decoders (WebCore/platform/graphics/sos2,
# platform/audio/sos2), from FFmpeg (tools/build_native_render.py).
foreach (library avformat avcodec swscale swresample avutil)
    find_library(SOS2_FFMPEG_${library} ${library} REQUIRED)
    target_link_libraries(sos2-browser PRIVATE "${SOS2_FFMPEG_${library}}")
endforeach ()
# WebGL (WebCore/platform/graphics/sos2/GraphicsContextGLSOS2.cpp): EGL and
# OpenGL ES from the system's GL library, /lib/sos2-gles, through libgles
# (tools/build_native_gles.py).
target_link_libraries(sos2-browser PRIVATE "${SOS2_GLES_LIBRARY}")
target_include_directories(sos2-browser PRIVATE ${WebCore_PRIVATE_INCLUDE_DIRECTORIES} ${WebCore_INCLUDE_DIRECTORIES})
target_compile_definitions(sos2-browser PRIVATE BUILDING_WEBKIT=1)
set_target_properties(sos2-browser PROPERTIES SUFFIX ".elf")
target_link_options(sos2-browser PRIVATE "-Wl,-Map,${CMAKE_BINARY_DIR}/bin/sos2-browser.map")
# These archives and the toolchain file's linker script enter through its
# linker flags, which do not make them build dependencies. Runtime-only fixes
# must still relink the browser.
set_property(TARGET sos2-browser APPEND PROPERTY LINK_DEPENDS
    "${SOS2_NATIVE}/sdk/libsos2.a" "${SOS2_LINKER_SCRIPT}"
    "${CMAKE_SYSROOT}/lib/libc.a" "${CMAKE_SYSROOT}/lib/libm.a"
    "${CMAKE_SYSROOT}/lib/libstdc++.a" "${SOS2_GLES_LIBRARY}")

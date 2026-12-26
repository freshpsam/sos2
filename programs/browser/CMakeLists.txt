# The browser, SOS2's embedding of WebCore, which WebKit's own build includes at
# the end of Source/WebCore/CMakeLists.txt (engine/webkit.py).
file(GLOB sources CONFIGURE_DEPENDS *.cpp *.c */*.cpp ../http/*.cpp ../http/*.c)
add_executable(sos2-browser ${sources})
set_target_properties(sos2-browser PROPERTIES SUFFIX ".elf")
target_compile_definitions(sos2-browser PRIVATE BUILDING_WEBKIT=1)
target_include_directories(sos2-browser PRIVATE ${WebCore_PRIVATE_INCLUDE_DIRECTORIES} ${WebCore_INCLUDE_DIRECTORIES})
foreach (folder sdk programs third_party)
    target_compile_options(sos2-browser PRIVATE "SHELL:-iquote ${SOS2_ROOT}/${folder}")
endforeach ()

# HTTP/2; the media engine's demuxers and decoders (platform/graphics/sos2 and
# platform/audio/sos2 in the port); EGL and OpenGL ES, from the system's GL
# library. br responses use the brotli decoder that FreeType brings to the link
# (OptionsSOS2.cmake): naming it here as well moved it in the link order, which
# cost the Nexus 5's compressed image 15 KB.
foreach (library nghttp2 avformat avcodec swscale swresample avutil gles)
    find_library(SOS2_${library} ${library} REQUIRED)
endforeach ()
target_link_libraries(sos2-browser PRIVATE WebCore JavaScriptCore WTF PAL bmalloc
    "${SOS2_MBEDTLS}" "${SOS2_MBEDX509}" "${SOS2_MBEDCRYPTO}" ZLIB::ZLIB "${SOS2_nghttp2}" SQLite3::SQLite3
    "${SOS2_avformat}" "${SOS2_avcodec}" "${SOS2_swscale}" "${SOS2_swresample}" "${SOS2_avutil}" "${SOS2_gles}")
target_link_options(sos2-browser PRIVATE "-Wl,-Map,${CMAKE_BINARY_DIR}/bin/sos2-browser.map")
# What the linker's flags bring in (engine/sdk.py), which CMake does not see.
foreach (library sos2 c m stdc++)
    set_property(TARGET sos2-browser APPEND PROPERTY LINK_DEPENDS "${CMAKE_SYSROOT}/lib/lib${library}.a")
endforeach ()
set_property(TARGET sos2-browser APPEND PROPERTY LINK_DEPENDS "${SOS2_LINKER_SCRIPT}")

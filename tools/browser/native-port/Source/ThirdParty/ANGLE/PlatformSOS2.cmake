# ANGLE for SOS2's WebGL: its OpenGL ES backend over the Mesa EGL the browser
# links statically (tools/build_native_mesa.py): freedreno on the Nexus 5's
# Adreno, else the software device, softpipe. ANGLE's sources take SOS2 for
# Linux without a loader, futexes or uname
# (tools/browser/patches/wpe-2.54.3-graphics.patch).
list(APPEND ANGLE_DEFINITIONS
    ANGLE_PLATFORM_LINUX
    EGL_NO_PLATFORM_SPECIFIC_TYPES
    ANGLE_ENABLE_OPENGL
    USE_SYSTEM_EGL
    # Shaders compile on the page's thread, not in a pool of threads.
    ANGLE_STD_ASYNC_WORKERS=0
)
include(linux.cmake)

list(APPEND ANGLE_SOURCES
    ${gl_backend_sources}
    ${angle_dma_buf_sources}
    ${libangle_gpu_info_util_sources}
    ${libangle_gpu_info_util_linux_sources}
)
list(APPEND ANGLEGLESv2_LIBRARIES Threads::Threads)

# WebCore calls ANGLE's GL_* entry points only. ANGLE's own gl* functions
# would collide with Mesa's, which Skia and TextureMapper call.
set(libglesv2_sources "")

# Smaller code for the boot partitions (the Nexus 5's 22 MiB); WebGL's time
# goes to the driver. On x64, ANGLE's extern thread_locals are constant-
# initialized: their TLS init calls would be undefined weak references to
# address 0, beyond a call's reach from the engine at 0x1010000000.
cmake_language(DEFER CALL target_compile_options ANGLE PRIVATE -Os)
cmake_language(DEFER CALL target_compile_options GLESv2 PRIVATE -Os)
if (WTF_CPU_X86_64)
    cmake_language(DEFER CALL target_compile_options ANGLE PRIVATE -fno-extern-tls-init)
    cmake_language(DEFER CALL target_compile_options GLESv2 PRIVATE -fno-extern-tls-init)
endif ()

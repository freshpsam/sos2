#ifndef SOS2_GLES_H
#define SOS2_GLES_H
/* OpenGL ES 3.2 and EGL 1.5, from the system's GL library (sdk/gles): an app
 * lists "gles" among its app.json "libraries" and includes this header. It
 * draws with EGL's surfaceless platform into a framebuffer object of its
 * own, on the phones' Adreno GPU or, elsewhere, Mesa's softpipe on the CPU,
 * then reads the frame back with sos2_gles_read and shows it with
 * sos2_surface_present. Functions beyond EGL 1.5 and OpenGL ES 3.2 come from
 * eglGetProcAddress. */
#ifndef EGL_NO_PLATFORM_SPECIFIC_TYPES
#define EGL_NO_PLATFORM_SPECIFIC_TYPES 1
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Reads the bound framebuffer's bottom-left width x height pixels into
 * pixels as sos2_surface_present takes them: rows top first, each pixel
 * 0x00rrggbb. 0, or -EIO when GL refused the read. */
int sos2_gles_read(uint32_t *pixels, unsigned width, unsigned height);
#ifdef __cplusplus
}
#endif
#endif

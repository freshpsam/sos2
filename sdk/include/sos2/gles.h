#ifndef SOS2_GLES_H
#define SOS2_GLES_H
/* OpenGL ES 3.2 and EGL 1.5, from the system's GL library (sdk/gles).
 * Shell's C runtime includes libgles. Host programs link it with -lgles.
 * An app draws with EGL's surfaceless platform into a framebuffer object of its
 * own (its EGL config chosen with EGL_SURFACE_TYPE EGL_PBUFFER_BIT, as the
 * platform has no windows), on the phones' Adreno GPU, a PC's Intel Gen9 GPU
 * or, elsewhere, Mesa's softpipe on the CPU, then reads the frame back with
 * sos2_gles_read and shows it with sos2_surface_present. Functions beyond
 * EGL 1.5 and OpenGL ES 3.2 come from eglGetProcAddress. */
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
 * pixels as sos2_surface_present takes them, in one pass: rows top first,
 * each pixel 0xaarrggbb (GL's alpha in the top byte, which the surface
 * ignores). Preserves the caller's pixel pack settings and buffer binding.
 * Returns 0, or -EIO when GL refused the read. */
int sos2_gles_read(uint32_t *pixels, unsigned width, unsigned height);
#ifdef __cplusplus
}
#endif
#endif

/* libgles: a program's side of the system's GL library (library.c). Before
 * the program's constructors, start gives the library the program's functions
 * that it calls (imports.list) and fills the table that every EGL and OpenGL ES
 * function jumps through (stubs.S), by name. Without a library built for this
 * ABI every function returns 0, so eglGetDisplay gives EGL_NO_DISPLAY. */
#include "runtime/internal.h"
#include "runtime/library.h"
#include <errno.h>
#include <string.h>
#include <sos2/gles.h>
#include <GLES2/gl2ext.h>

enum {
#define X(name) +1
    IMPORTS = 0
#include "imports.inc"
    ,
    FUNCTIONS = 0
#include "functions.inc"
#undef X
};

/* One text rather than a pointer for each name, which every app would hold. */
static const char names[] =
#define X(name) #name "\0"
#include "functions.inc"
    ;

void *sos2_gles_functions[FUNCTIONS];
extern const void *const sos2_gles_imports[IMPORTS];

static int missing(void) { return 0; }

static void start(void) {
    const struct sos2_library *library = sos2_library_find(sos2_start_block);
    if (library && library->imports != IMPORTS) library = 0;
    if (library) library->start(sos2_gles_imports);
    const char *name = names;
    for (unsigned i = 0; i < FUNCTIONS; ++i) {
        void *function = library ? library->get_proc_address(name) : 0;
        sos2_gles_functions[i] = function ? function : (void *)missing;
        name += strlen(name) + 1;
    }
}

/* __libc_init_array runs these before the constructors, which may already draw. */
__attribute__((section(".preinit_array"), used)) static void (*const before)(void) = start;

/* One pass of Mesa's: GL's rows run bottom up, so it writes them in reverse
 * (ANGLE_pack_reverse_row_order), and each pixel's bytes as b, g, r, a
 * (EXT_read_format_bgra), which is 0xaarrggbb on these little-endian CPUs:
 * what sos2_surface_present takes, which ignores the top byte. */
int sos2_gles_read(uint32_t *pixels, unsigned width, unsigned height) {
    /* Read into a tightly packed client array even if the caller used a
     * different row layout or a pixel pack buffer for its last transfer. */
    static const struct {
        GLenum name;
        GLint value;
    } pack[] = {
        {GL_PACK_ALIGNMENT, 4},
        {GL_PACK_ROW_LENGTH, 0},
        {GL_PACK_SKIP_ROWS, 0},
        {GL_PACK_SKIP_PIXELS, 0},
        {GL_PACK_REVERSE_ROW_ORDER_ANGLE, GL_TRUE},
    };
    enum { PACK_COUNT = sizeof(pack) / sizeof(pack[0]) };
    GLint saved[PACK_COUNT] = {0}, pack_buffer = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
    if (pack_buffer) glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    for (unsigned i = 0; i < PACK_COUNT; ++i) {
        glGetIntegerv(pack[i].name, &saved[i]);
        if (saved[i] != pack[i].value) glPixelStorei(pack[i].name, pack[i].value);
    }
    for (unsigned i = 0; i < 64 && glGetError() != GL_NO_ERROR; ++i) { }
    glReadPixels(0, 0, (GLsizei)width, (GLsizei)height, GL_BGRA_EXT, GL_UNSIGNED_BYTE, pixels);
    GLenum error = glGetError();
    for (unsigned i = 0; i < PACK_COUNT; ++i)
        if (saved[i] != pack[i].value) glPixelStorei(pack[i].name, saved[i]);
    if (pack_buffer) glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pack_buffer);
    return error == GL_NO_ERROR ? 0 : -EIO;
}

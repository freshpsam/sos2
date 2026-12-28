/* Entry for an app built in Shell. The regular SDK startup provides TLS,
 * Newlib, arguments and exit. Shell adds the app's own segments at build time. */
#include "shell/app.h"
#include "runtime/console.h"
#include "rabbit2/rabbit2.h"
#include <sos2/system.h>

#if !defined(RABBIT2_RUNTIME) && defined(__x86_64__)
/* TinyCC calls these for unsigned 64-bit conversions, which x86-64 libgcc omits. */
float __floatundisf(unsigned long long a) { return (float)a; }
double __floatundidf(unsigned long long a) { return (double)a; }
long double __floatundixf(unsigned long long a) { return (long double)a; }

/* TinyCC's va_arg asks for the next argument's address. kind is how the
 * type travels: 0 in general registers, 1 in SSE registers, 2 in memory. */
void *__va_arg(__builtin_va_list ap, int kind, int size, int align) {
    if (!size) return ap->overflow_arg_area; /* An empty structure takes no place. */
    size = (size + 7) & ~7;
    if (kind == 0 && ap->gp_offset + size <= 48) {
        ap->gp_offset += size;
        return (char *)ap->reg_save_area + ap->gp_offset - size;
    }
    if (kind == 1 && ap->fp_offset + 2 * size <= 48 + 128) {
        /* The registers are saved 16 bytes apart, a structure's halves 8. */
        double *at = (double *)((char *)ap->reg_save_area + ap->fp_offset);
        if (size > 8) at[1] = at[2];
        ap->fp_offset += 2 * size;
        return at;
    }
    /* The stack is aligned to 16 bytes, and so is what a call puts there. */
    if (align > 16) align = 16;
    uintptr_t at = ((uintptr_t)ap->overflow_arg_area + align - 1) & -(uintptr_t)align;
    ap->overflow_arg_area = (void *)(at + size);
    return (void *)at;
}
#endif

int main(int argc, char **argv) {
    sos2_console_testing = (sos2_start()->flags & USER_START_TESTING) != 0;
#ifdef RABBIT2_RUNTIME
    (void)argc;
    (void)argv;
    return rabbit2_run((const void *)APP_PAYLOAD);
#else
    sos2_console_init();
    return ((int (*)(int, char **))APP_PAYLOAD)(argc, argv);
#endif
}

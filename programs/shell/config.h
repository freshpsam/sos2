#ifndef SOS2_SHELL_CONFIG_H
#define SOS2_SHELL_CONFIG_H
/* TinyCC builds its native ELF backend for each SOS2 target. No dynamic
 * loader, native backtracer or bounds-checking runtime in the compiler. */
#define TCC_VERSION "0.9.27"
#define CONFIG_TCCDIR "/lib/tcc"
#define CONFIG_TCC_STATIC 1
#define CONFIG_TCCBOOT 1
#endif

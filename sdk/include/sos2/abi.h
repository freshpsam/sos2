#ifndef SOS2_ABI_H
#define SOS2_ABI_H
/* The SOS2 user ABIs: the 64-bit ones (LP64), x86 and ARM32 (ILP32). Apply this before every
 * Newlib/SDK/C++ header, including while rebuilding the libraries themselves.
 * C++ libraries built without this header are not part of the SOS2 SDK ABI. */
/* The distro compilers target Linux; tools/system_tools.py's shims take its
 * defaults back out, and nothing may bring them back: SOS2 is no Unix, has no
 * _FORTIFY_SOURCE or stack protector runtime, and runs fixed-address
 * programs (x64's are position-independent code, linked at fixed addresses). */
#if defined(__linux__) || defined(__gnu_linux__) || defined(__unix__) || \
    defined(_FORTIFY_SOURCE) || defined(__SSP__) || defined(__SSP_STRONG__) || \
    defined(__SSP_ALL__) || defined(__SSP_EXPLICIT__) || defined(__CET__) || \
    (defined(__PIE__) && !defined(__x86_64__))
#error "A Linux compiler default reached SOS2 code: build through tools/system_tools.py's shims"
#endif
#if defined(__LP64__)
#if __SIZEOF_INT__ != 4 || __SIZEOF_LONG__ != 8 || __SIZEOF_POINTER__ != 8
#error "This SDK implements the SOS2 LP64 ABI"
#endif
/* 64-bit GCC already uses int/unsigned int for the 32-bit integer types. */
#elif defined(__i386__)
#if __SIZEOF_INT__ != 4 || __SIZEOF_LONG__ != 4 || __SIZEOF_POINTER__ != 4 || \
    (!defined(__SSE2_MATH__) && !defined(__TINYC__))
#error "This SDK implements the SOS2 x86 ILP32 ABI, with SSE2 floating point"
#endif
/* On-device TinyCC uses x87 arithmetic with the same i386 calling
 * convention. The kernel saves both x87 and SSE state with FXSAVE. */
/* i386 GCC already uses int/unsigned int for the 32-bit integer types. */
#else
/* SOS2 ARM32 uses int/unsigned int for exact, least and fast 32-bit integer
 * types. The generic bare-metal GCC distribution defaults to long instead.
 * Width, alignment and ARM register ABI stay 32-bit. */
#if !defined(__arm__) || __SIZEOF_INT__ != 4 || __SIZEOF_LONG__ != 4
#error "This SDK implements the SOS2 ARM32 ILP32 ABI"
#endif
#undef __INT32_TYPE__
#undef __UINT32_TYPE__
#undef __INT_LEAST32_TYPE__
#undef __UINT_LEAST32_TYPE__
#undef __INT_FAST32_TYPE__
#undef __UINT_FAST32_TYPE__
#define __INT32_TYPE__        int
#define __UINT32_TYPE__       unsigned int
#define __INT_LEAST32_TYPE__  int
#define __UINT_LEAST32_TYPE__ unsigned int
#define __INT_FAST32_TYPE__   int
#define __UINT_FAST32_TYPE__  unsigned int
#undef __INT32_C
#undef __UINT32_C
#define __INT32_C(value)  value
#define __UINT32_C(value) value##U
#endif
#endif

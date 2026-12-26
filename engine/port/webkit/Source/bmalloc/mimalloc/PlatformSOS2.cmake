# newlib's <stdatomic.h> defines ATOMIC_VAR_INIT for struct-wrapped atomics,
# which breaks mimalloc's C11 initializers; under C17 mimalloc uses plain ones.
add_compile_options($<$<COMPILE_LANGUAGE:C>:-std=gnu17>)
# 8 KiB slices (mimalloc's own are 64 KiB, 32 KiB on 32-bit systems) make small
# pages 8 KiB and the smallest arena 1 MiB. Arenas are reserved at that size, as
# a process has at most 4 GiB of addresses, and mapped writable at once, not
# slice by slice with an mprotect each: SOS2 commits a page on its first touch.
add_compile_definitions(MI_ARENA_SLICE_SHIFT=13 MI_DEFAULT_ARENA_RESERVE=1024 MI_DEFAULT_ARENA_EAGER_COMMIT=1)
# On arm64 mimalloc builds for ARMv8.1-A by default; the Cortex-A53 is ARMv8.0.
set(MI_NO_OPT_ARCH ON CACHE BOOL "Keep the target CPU's architecture" FORCE)

#ifndef SOS2_BOOT_MEMORY_H
#define SOS2_BOOT_MEMORY_H
#include "fdt.h"
/* Validate before reading a resource header or zeroing an allocation arena. */
bool boot_memory_available(const struct platform_devices *, uint64_t start, uint64_t size,
                           uintptr_t dtb, uintptr_t kernel_start, uintptr_t kernel_end,
                           bool avoid_initrd);
#ifdef SOS2_PHONE
/* In the phones' arena (include/board.h): the browser's, of 256 MiB to the
 * page pool's size, and the expanded resources', of size bytes. */
bool phone_browser_arena(const struct platform_devices *, uintptr_t dtb, uintptr_t kernel_start,
                         uintptr_t kernel_end, uintptr_t *start, size_t *size);
bool phone_resource_arena(const struct platform_devices *, uintptr_t dtb, uintptr_t kernel_start,
                          uintptr_t kernel_end, size_t size, uintptr_t *start);
#endif
#if defined(__LP64__) || defined(__i386__)
/* The page pool of a 64-bit system or x86: up to BOOT_POOL_REGIONS free
 * stretches of RAM below BOOT_POOL_LIMIT, the largest of at least 1 MiB, in
 * address order and within `span` bytes from the first's start to the last's
 * end; clear of the resources as well (QEMU's loader may place them outside
 * any initrd). How many, or 0. On x64 and x86 the limit is the user window
 * (include/user_abi.h), since a PC's RAM mostly lies above 4 GiB and x86's
 * window lies above its RAM's identity map; elsewhere 4 GiB. */
#define BOOT_POOL_REGIONS 16
#if defined(__x86_64__) || defined(__i386__)
#include "user_abi.h"
#define BOOT_POOL_LIMIT USER_BASE
#else
#define BOOT_POOL_LIMIT (1ull << 32)
#endif
unsigned boot_memory_pool(const struct platform_devices *, uintptr_t dtb, uintptr_t kernel_start,
                          uintptr_t kernel_end, uintptr_t resources, size_t resource_size,
                          uint64_t span, struct memory_region regions[BOOT_POOL_REGIONS]);
/* Where the resources a SORZ ramdisk expands to go: the first 2 MiB boundary
 * of the smallest free stretch below RESOURCES_LIMIT that holds them from
 * there, clear of the ramdisk, so the largest stays whole for the page pool
 * whenever another fits: below the boot map's 4 GiB, where they are
 * expanded, and the pool's limit, past which x86's kernel maps no RAM. The
 * packager starts the engine's code on 2 MiB of them, where pages map it in
 * place. */
#define RESOURCES_LIMIT (BOOT_POOL_LIMIT < (1ull << 32) ? BOOT_POOL_LIMIT : (1ull << 32))
bool boot_memory_resources(const struct platform_devices *, uintptr_t dtb, uintptr_t kernel_start,
                           uintptr_t kernel_end, size_t size, uintptr_t *start);
#endif
#endif

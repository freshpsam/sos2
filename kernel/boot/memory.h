#ifndef SOS2_BOOT_MEMORY_H
#define SOS2_BOOT_MEMORY_H
#include "devices.h"

/* The checks of a loader's handoff that the boards share, around each
 * board's own (board_handoff in kernel/board.h). Each returns NULL, or why
 * not; none reads a register or writes. */

/* The kernel and its device tree in reported RAM and apart; the kernel clear
 * of reserved memory; the ramdisk, if any, whole, in RAM and clear of the
 * kernel, the device tree and the framebuffer. */
const char *boot_handoff_memory(const struct platform_devices *);
/* First the framebuffer the loader left scanning out: in RAM below 4 GiB,
 * clear of user space, which the kernel maps itself around, of the kernel
 * and of its device tree, and inside a memory reservation when reserved. A
 * bad one is dropped (framebuffer_size): no error shows on it. */
const char *boot_handoff_screen(struct platform_devices *, bool reserved);

/* The RAM that a handoff which passed them leaves free. */

/* Before the resources a loader left at start are read: whole in RAM, clear
 * of all but the ramdisk itself. */
bool boot_memory_available(const struct platform_devices *, uint64_t start, uint64_t size);
/* Where the resources a SORZ ramdisk expands to go: the first 2 MiB boundary
 * of the smallest free stretch of the board's arena (kernel/boot/layout.h)
 * that holds size bytes from there, clear of the ramdisk, so the largest
 * stays whole for the page pool whenever another fits. The packager starts
 * the engine's code on 2 MiB of them, where pages map it in place. */
bool boot_memory_resources(const struct platform_devices *, size_t size, uintptr_t *start);
#ifdef __arm__
/* The page pool: the arena's largest free stretch, of 256 MiB to
 * PAGE_POOL_PAGES. */
bool boot_memory_arena(const struct platform_devices *, uintptr_t *start, size_t *size);
#else
/* The page pool of a 64-bit system or x86: up to BOOT_POOL_REGIONS free
 * stretches of RAM, the largest of at least 1 MiB, in address order and
 * within `span` bytes from the first's start to the last's end. How many; 0
 * without one, or when the firmware reports RAM twice. */
#define BOOT_POOL_REGIONS 16
unsigned boot_memory_pool(const struct platform_devices *, uint64_t span,
                          struct memory_region regions[BOOT_POOL_REGIONS]);
#endif
#endif

#ifndef SOS2_BOARD_H
#define SOS2_BOARD_H
/* The phones' browser arena (SOS2_ARENA_*), where the resources expand and
 * the page pool lies (kernel/protection/boot_memory.c), clear of every
 * reservation the firmware hands over and of the live framebuffer too. */
#ifdef SOS2_BOARD_REDMI2
#define SOS2_RAM_START 0x80000000
#define SOS2_RAM_END   0xc0000000
/* Above MSM8916's firmware allocation window (TZ, SMEM, modem, WCNSS, venus,
 * MBA), even if the minimal handoff omits its reservations: upstream
 * qcom/msm8916.dtsi's reserved-memory and alloc-ranges. */
#define SOS2_ARENA_START 0x90000000
#define SOS2_ARENA_END   0xc0000000
#elif defined(SOS2_BOARD_GTA7LITE)
#define SOS2_RAM_START 0x40000000
#define SOS2_RAM_END   0x100000000ull
#elif defined(SOS2_BOARD_NEXUS5)
/* Two 1 GiB banks from address 0. */
#define SOS2_RAM_START   0x00000000
#define SOS2_RAM_END     0x80000000
/* The second bank: identity-mapped kernel memory must stay clear of ARM32
 * user space (0x10000000-0x40000000, include/user_abi.h), and the first
 * bank below it holds the boot data and the firmware. */
#define SOS2_ARENA_START 0x40000000
#define SOS2_ARENA_END   0x80000000
#elif defined(__x86_64__)
/* QEMU's microvm: RAM from address 0, the page pool below 4 GiB. */
#define SOS2_RAM_START 0x00000000
#define SOS2_RAM_END   0x100000000ull
#elif defined(__i386__)
/* x86, v86's PC: RAM from address 0 up to the user window. */
#define SOS2_RAM_START 0x00000000
#define SOS2_RAM_END   0x80000000u
#else
#define SOS2_RAM_START 0x40000000
#ifdef __aarch64__
/* Wherever the DTB puts RAM below 4 GiB (boot_memory_available). */
#define SOS2_RAM_END 0x100000000ull
#else
#define SOS2_RAM_END 0x80000000
#endif
#endif

/* The desktop's composition's pixels at most (kernel/protection/page_host.c),
 * which the kernel image holds, since the desktop shows before the page pool
 * starts: a larger screen shows it scaled. The Redmi 2's image has room for
 * its own screen's alone (boards/redmi2/kernel.ld). */
#ifdef SOS2_BOARD_REDMI2
#define SOS2_DESKTOP_PIXELS (1280u * 720u)
#else
#define SOS2_DESKTOP_PIXELS (1920u * 1080u)
#endif
#endif

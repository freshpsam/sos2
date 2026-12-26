#ifndef SOS2_BOOT_LAYOUT_H
#define SOS2_BOOT_LAYOUT_H
/* The board's memory: where its loader puts the kernel, and what the kernel
 * must end below (arch/kernel.ld); its RAM window, which holds the device
 * tree, the ramdisk (on the phones where their loader puts it) and what it
 * expands to; and from where on in it the resources and the page pool may lie
 * (kernel/boot/memory.c), clear of every reservation the firmware hands over
 * and of a live framebuffer too. */
#ifdef SOS2_BOARD_REDMI2
#define SOS2_BOARD_COMPATIBLE "wingtech,wt88047" /* its device tree (boards/redmi2/boot.dts) */
/* lk2nd's kernel address, and its copy of the device tree. */
#define SOS2_KERNEL_START 0x80008000
#define SOS2_KERNEL_LIMIT 0x81e00000
#define SOS2_RAM_START 0x80000000
#define SOS2_RAM_END   0xc0000000
/* lk2nd maps only 90 MiB from 0x80000000 to load kernel and ramdisk. */
#define SOS2_RAMDISK_START 0x82000000
#define SOS2_RAMDISK_END   0x85a00000
/* Above MSM8916's firmware allocation window (TZ, SMEM, modem, WCNSS, venus,
 * MBA), even if the minimal handoff omits its reservations: upstream
 * qcom/msm8916.dtsi's reserved-memory and alloc-ranges. */
#define SOS2_ARENA_START 0x90000000
#elif defined(SOS2_BOARD_NEXUS5)
#define SOS2_BOARD_COMPATIBLE "lge,hammerhead" /* its device tree (boards/nexus5/boot.dts) */
/* The stock bootloader's kernel address, and its copy of the device tree,
 * before the ramdisk at 0x02900000. */
#define SOS2_KERNEL_START 0x00008000
#define SOS2_KERNEL_LIMIT 0x02700000
/* Two 1 GiB banks from address 0. */
#define SOS2_RAM_START 0x00000000
#define SOS2_RAM_END   0x80000000
/* Where the stock bootloader puts hammerhead's: below the firmware's memory
 * hole (boards/nexus5/boot.dts). */
#define SOS2_RAMDISK_START 0x02900000
#define SOS2_RAMDISK_END   0x07b00000
/* The second bank: identity-mapped kernel memory must stay clear of ARM32
 * user space (0x10000000-0x40000000, sdk/include/user_abi.h), and the first
 * bank below it holds the boot data and the firmware. */
#define SOS2_ARENA_START 0x40000000
#elif defined(__arm__)
/* QEMU's virt: the kernel below its DTB area, and 640 MiB for the page pool. */
#define SOS2_KERNEL_START 0x40010000
#define SOS2_KERNEL_LIMIT 0x48000000
#define SOS2_RAM_START    0x40000000
#define SOS2_RAM_END      0x88000000
#define SOS2_ARENA_START  0x60000000
#elif defined(__aarch64__)
/* RAM + the Image's text_offset (arch/arm64/boot.S). The tablet's LK keeps
 * Samsung's debug logs above; QEMU puts an initrd or the DTB there. */
#define SOS2_KERNEL_START 0x40080000
#ifdef SOS2_BOARD_GTA7LITE
#define SOS2_KERNEL_LIMIT 0x46c00000
#else
#define SOS2_KERNEL_LIMIT 0x48000000
#endif
#define SOS2_RAM_START   0x40000000
#define SOS2_RAM_END     0x100000000ull
#define SOS2_ARENA_START 0
#else
/* x64 and x86. QEMU's PVH loader or SOS2's UEFI loader fills the kernel's
 * memory from the ELF's segments, or x86's bzImage front from the kernel's
 * bytes (arch/x64/boot.S, boards/pc/loader/loader.c, boards/v86/linux_boot.S):
 * clear of what UEFI firmware keeps low down while it runs (OVMF's
 * decompressed firmware volumes reach about 29 MiB) and below what it
 * allocates from the top. */
#define SOS2_KERNEL_START 0x4000000
#define SOS2_KERNEL_LIMIT 0x8000000
#define SOS2_ARENA_START  0
#ifdef __i386__
#define SOS2_RAM_END 0x80000000u /* the user window */
#else
#define SOS2_RAM_END 0x100000000ull
#endif
#endif

/* The desktop's composition's pixels at most (kernel/desktop/page_host.c),
 * which the kernel image holds, since the desktop shows before the page pool
 * starts: a larger screen shows it scaled. */
#define SOS2_DESKTOP_PIXELS (1920u * 1080u)
#endif

/* The kernel, linked where its loader puts it (kernel/boot/layout.h);
 * independent of the process ABI. Run through the C preprocessor with the
 * kernel's flags. */
#include "boot/layout.h"
#ifdef __i386__
ENTRY(x86_start) /* from boards/v86/linux_boot.S */
#elif !defined(__x86_64__)
ENTRY(_start)
#elif defined(SOS2_DEVICE)
ENTRY(uefi_start) /* from SOS2's UEFI loader */
#else
ENTRY(pvh_start) /* QEMU's, which the Xen note names */
#endif

PHDRS
{
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
    note PT_NOTE FLAGS(4);
}

SECTIONS
{
    . = SOS2_KERNEL_START;
    __image_start = .;
    .text : {
        KEEP(*(.text.boot))
        *(.text .text.*)
        . = ALIGN(4096);
    } :text
    __text_end = .;
    .note.Xen : { KEEP(*(.note.Xen)) } :rodata :note
    .rodata : {
        *(.rodata .rodata.*)
        . = ALIGN(4096);
    } :rodata
    __rodata_end = .;
    .data : {
        *(.data .data.*)
        BYTE(0)
        . = ALIGN(16);
        __file_end = .;
    } :data
    .bss (NOLOAD) : ALIGN(16384) {
        __bss_start = .;
        /* What ARM caches too, whose other data is uncached: .cpu_private,
         * the scheduler's and page allocator's state, which every CPU uses
         * under their locks (kernel/spinlock.h), and what CPU 0 alone uses.
         * No device reads any of it: virtio's queues stay uncached, the GPU's
         * ring, tables, copies and arena are pages of their own, and the
         * Nexus 5's SDIO is PIO, without DMA. */
        __cpu_private_start = .;
        *(.cpu_private)
        *kernel/memory/page_alloc.o(.bss .bss.* COMMON)
        *kernel/process/process.o(.bss .bss.* COMMON)
        *kernel/gpu/adreno.o(.bss .bss.* COMMON)
        *boards/redmi2/gpu.o(.bss .bss.* COMMON)
        *boards/redmi2/cpu_clock.o(.bss .bss.* COMMON)
        *boards/nexus5/cpu_clock.o(.bss .bss.* COMMON)
        *kernel/audio/audio.o(.bss .bss.* COMMON)
        *kernel/net/network.o(.bss .bss.* COMMON)
        *kernel/net/network_time.o(.bss .bss.* COMMON)
        "*kernel/wifi/*.o"(.bss .bss.* COMMON)
        "*third_party/lwip/*.o"(.bss .bss.* COMMON)
        *boards/nexus5/wifi.o(.bss .bss.* COMMON)
        *boards/nexus5/bcm4339.o(.bss .bss.* COMMON)
        *boards/nexus5/sdio.o(.bss .bss.* COMMON)
        . = ALIGN(4096);
        __cpu_private_end = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } :data
    /* CPU 0's stack, above an unmapped guard page, then ARM32's for its
     * exception modes (arch/arm32/boot.S). */
    .stacks (NOLOAD) : ALIGN(4096) {
        __stack_guard = .; . += 4096;
        . += 65536; __stack_top = .;
        *(.stacks)
    } :data
    __image_end = .;
    ASSERT(__image_end <= SOS2_KERNEL_LIMIT, "The kernel overlaps what must stay above it")
    /DISCARD/ : { *(.comment .note.GNU-stack .note.gnu.* .eh_frame* .ARM.exidx* .ARM.extab*) }
}

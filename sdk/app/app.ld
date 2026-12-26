/* Read before the architecture's linker script. Shell's C and Rabbit2 apps
 * never unwind C++ exceptions. Keep the host SDK's normal layout and TLS. */
SECTIONS
{
    /DISCARD/ : { *(.eh_frame .eh_frame.* .gcc_except_table* .ARM.exidx* .ARM.extab*) }
}

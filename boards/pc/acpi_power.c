#include "pc.h"
#include "platform.h"

/* A PC's power button, ACPI's fixed one, polled: ACPI mode turned on (the
 * FADT's SMI command, as an ACPI system does at start) and the button's
 * event enabled (QEMU sets its status only then), then each press is
 * PWRBTN_STS in the PM1 status registers, cleared by writing it. The SCI
 * stays masked with every other interrupt. A button that only AML reports,
 * or a hardware-reduced machine's, is not seen.
 * https://uefi.org/specs/ACPI/6.5/04_ACPI_Hardware_Specification.html
 * (4.8.1, the PM1 event and control registers; 4.8.2.2.1, the power button) */
enum { PWRBTN_STS = 1 << 8, SCI_EN = 1 << 0 };

/* PM1a's status register and, on a PC that has one, PM1b's. */
static uint16_t status[2];
static unsigned blocks;

void acpi_power_start(const struct platform_devices *d) {
    blocks = 0;
    if (!d->fixed_power_button) return;
    if (d->pm1_event_length < 4 || (d->pm1_event_length & 1)) return;
    /* PM1_EN follows PM1_STS, half the block on. */
    uint16_t enable = d->pm1_event_length / 2;
    if (d->pm1a_control > 0xfffe || d->pm1a_event > 0xffffu - enable - 1u ||
        (d->pm1b_event && d->pm1b_event > 0xffffu - enable - 1u))
        return;
    if (d->pm1a_control && !(x86_inw(d->pm1a_control) & SCI_EN) && d->smi_command &&
        d->acpi_enable) {
        x86_outb(d->smi_command, d->acpi_enable);
        if (!wait_until(x86_inw(d->pm1a_control) & SCI_EN, 3000000)) return;
    }
    status[0] = d->pm1a_event;
    status[1] = d->pm1b_event;
    blocks = status[1] ? 2 : 1;
    for (unsigned i = 0; i < blocks; ++i) {
        x86_outw(status[i], PWRBTN_STS);
        x86_outw(status[i] + enable, x86_inw(status[i] + enable) | PWRBTN_STS);
    }
}

bool acpi_power_pressed(void) {
    bool pressed = false;
    for (unsigned i = 0; i < blocks; ++i) pressed |= (x86_inw(status[i]) & PWRBTN_STS) != 0;
    for (unsigned i = 0; pressed && i < blocks; ++i) x86_outw(status[i], PWRBTN_STS);
    return pressed;
}

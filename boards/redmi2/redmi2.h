#ifndef SOS2_REDMI2_H
#define SOS2_REDMI2_H
#include <stdbool.h>
#include <stdint.h>
#include "desktop/touch.h"

/* The Redmi 2 (WT88047: MSM8916 and PM8916, started by lk2nd): what its
 * drivers do for the kernel and for one another. The chip's clocks and pins
 * are in soc.h, the parts of its Wi-Fi in wcn.h. */
struct battery_cell;
struct battery_view;
struct framebuffer;

/* Startup controls stay separate from the desktop while resources and Wi-Fi
 * initialize (startup.c). The progress callback only paints and polls
 * power/touch. */
void redmi2_startup_begin(struct framebuffer *);
void redmi2_startup_end(void);
void redmi2_startup_wait_wifi(void);

/* Standby for the panel lk2nd leaves running in DSI video mode (display.c):
 * MIPI DCS commands put it to sleep and wake it, and the display pipeline
 * below it (timing generator, DSI controller, link clocks, PLL, PHY, MDSS
 * clocks) is turned off and rebuilt on waking. Init inspects the inherited
 * setup once; anything else (command mode, no software command trigger)
 * leaves the panel on, as does a panel that does not take the sleep
 * commands, and a pipeline that is not as lk2nd leaves it keeps running.
 * Each call blocks for about a third of a second. */
void redmi2_display_init(void);
void redmi2_display_standby(bool off);
/* Whether the whole pipeline is off (the panel asleep, or a failed rebuild
 * torn down): only then may the chip sleep, which resets the DSI PHY. */
bool redmi2_display_off(void);
/* Whether the next wake restarts the panel from reset: this phone's R61308
 * is held there in standby, or a restart has yet to succeed. Only then may
 * its supply (L17) go off while the chip sleeps (rails.c). */
bool redmi2_display_reset_held(void);

/* The power key and the backlight (power.c), behind board_power_poll. Call
 * after WT88047 handoff validation. A boot-held key must be released;
 * subsequent debounced presses toggle once, without changing PMIC reset
 * policy. */
void redmi2_power_init(void);
/* Software activity state. On a hardware error, fail awake and try to restore
 * the inherited backlight. */
bool redmi2_power_screen_on(void);
/* The power key's interrupt (the SPMI arbiter's line, GIC SPI 190) once init
 * armed it, else 0. Quiet, before a long standby sleep: no press or release
 * is being debounced, the interrupt is rearmed and the key still reads as
 * last sampled, so the next press or release raises that line. */
unsigned redmi2_power_key_irq(void);
bool redmi2_power_quiet(void);
/* Whether the key latched an edge since the interrupt was last rearmed; and,
 * once such an edge never raised the interrupt's line, no longer relying on
 * the interrupt: standby polls the key every 20 ms. */
bool redmi2_power_key_latched(void);
void redmi2_power_key_missed(void);
/* Restart the phone with a PMIC hard reset, as lk2nd reboots: the boot chain
 * starts again and lk2nd boots its boot partition. Returns if the PMIC
 * refused a write or no reset came. */
void redmi2_power_restart(void);

/* The WT88047's touch controller (touch.c). Call init only after validating
 * the board and framebuffer. No firmware is programmed. An inherited held
 * touch is discarded until an all-up report. */
bool redmi2_touch_init(uint32_t width, uint32_t height);

/* What a poll saw: a pointer event, in *event; or, of the capacitive keys
 * below the display, Home in the middle (Menu, on the left, and Back, on the
 * right, are not reported): a finger landing on it with nothing on the
 * display, which is only for feedback, since the tap may not follow; a tap,
 * once per tap as it lifts. One that slides away, meets a finger on the
 * display or loses reports is no tap. A requested contact frame may change
 * even when none of these happened. */
enum redmi2_touch { REDMI2_TOUCH_NONE, REDMI2_TOUCH_POINTER, REDMI2_TOUCH_KEY, REDMI2_TOUCH_HOME };
enum redmi2_touch redmi2_touch_poll(struct pointer_event *event, struct touch_frame *frame);
/* Ends any gesture and requires new valid all-up contact data before the next
 * one; the controller keeps scanning. */
void redmi2_touch_cancel(void);
/* For the screen going off and on: *event the pointer's cancellation for the
 * browser, then the controller hibernated and held in reset with its
 * interrupt line pulled down; its supply goes off while the chip sleeps
 * (rails.c). Resume pulls the line up again, wakes the controller with a 5 ms
 * reset pulse and reads nothing for its 300 ms start, then requires new valid
 * all-up contact data. */
void redmi2_touch_suspend(struct pointer_event *event);
void redmi2_touch_resume(void);

/* Whether the sound hardware is off (audio.c), its clocks with it, as the
 * whole-chip sleep needs it. */
bool redmi2_audio_quiet(void);
/* The volume keys as they are held (keys.c), for kernel/audio/volume_keys.c. */
int redmi2_volume_held(void);

/* The PM8916's vibrator driver, in manual mode (vibrator.c). After
 * redmi2_power_init: init stops the motor, then sets its drive. False (no
 * channel, a write that does not read back, or a PWM line driving the motor)
 * leaves it unused for the boot: run must not be called then. run switches
 * the motor on or off; a stop is true only once the register reads back as
 * written. */
bool redmi2_vibrator_init(void);
bool redmi2_vibrator_run(bool on);

/* The battery, its charger and the USB supply (battery.c). */
bool redmi2_battery_read(struct battery_view *);
extern const struct battery_cell redmi2_battery_cell;
/* The charger woken for its boost, as Linux brings it up, and back as it
 * was; false when it cannot be reached or woken. */
bool redmi2_charger_wake(bool wake);
/* The charger's boost onto VBUS for an OTG adapter's device: true once it is
 * as asked. */
bool redmi2_otg_vbus(bool on);
/* Whether VBUS comes from outside (a charger, a computer, a powered OTG
 * cable): the SMB1360's USB input; false when it cannot be read. */
bool redmi2_usb_input(bool *present);
/* For the USB host's status line: VBUS as the PM8916's ADC reads USB_IN. */
bool redmi2_vbus_millivolts(unsigned *millivolts);

/* A keyboard or mouse in an OTG adapter on the USB port (usb_host.c): the
 * adapter seen on the ID pin, VBUS from the charger's boost, the ChipIdea
 * controller run as a host (kernel/usb/ehci.c); unplugged, all of it off
 * again. Why a device does not work shows in the status lines. Polled from
 * CPU 0's loop; standby turns it off until the screen is back. */
void redmi2_usb_host_poll(void);
void redmi2_usb_host_standby(bool on);
/* The USB block off, its PHY suspended: at boot, and as each standby begins. */
void redmi2_usb_host_off(void);

/* Once at boot: devices SOS2 does not use, the motion sensor and USB among
 * them, put into their lowest-power state (idle_devices.c). */
void redmi2_idle_devices_init(void);
/* At each wake from standby, whose whole-chip sleeps may have cut the motion
 * sensor's supply (L17, rails.c): the poll, from the awake loop, puts it
 * back to sleep once it can answer, retrying a few times. */
void redmi2_idle_devices_wake(void);
void redmi2_idle_devices_poll(void);

/* The PM8916 (pmic.c): one register of a peripheral (ppid: its slave << 8 |
 * its address >> 8) read or written; false if the arbiter has no channel
 * for it or the transfer fails. */
bool redmi2_pmic_read(unsigned ppid, uint8_t reg, uint8_t *value);
bool redmi2_pmic_write(unsigned ppid, uint8_t reg, uint8_t value);
/* The arbiter's channel for a peripheral, of so many; -1: none. */
enum { REDMI2_PMIC_CHANNELS = 128 };
int redmi2_pmic_channel(unsigned ppid);
/* Its seconds counter. */
bool redmi2_rtc_read(uint32_t *counter);

/* The CPUs (cpu_power.c). Prepare: how many there are, their entries given
 * to the firmware (1 when they cannot be started). Release powers one up,
 * once. */
unsigned redmi2_smp_prepare(uint32_t boot_mpidr);
bool redmi2_smp_release(unsigned cpu);

/* Powering idle CPUs down: standalone power collapse, as the vendor kernel
 * hotplugs or idles a core and mainline Linux idles one on 32-bit MSM8916. A
 * powered-down secondary keeps no state; an interrupt (SGI 0) powers it up into
 * the warm-boot entry, which restarts it like a cold secondary. CPU 0 keeps
 * its context and resumes where it powered down. */

/* The firmware's warm-boot entry for every CPU (suspend.S). */
void arm_warm_entry(void);
/* Saves CPU 0's context and calls power_down: 1 if that returns (the CPU
 * stayed on), 0 once the CPU powered down and resumed with its context. */
int arm_cpu0_suspend(void (*power_down)(void));

/* Programs the power controllers of the CPUs in cpu_mask, and CPU 0's
 * wake-up timer; returns the secondaries ready to power down. */
unsigned redmi2_cpu_power_init(unsigned cpu_mask);
/* On an idle secondary CPU, with its timer stopped: power it down. Returns
 * only if the firmware kept it on, e.g. for a pending interrupt. */
void redmi2_cpu_power_off(unsigned cpu);
/* On a CPU back from a power-down, first thing (also with the MMU off):
 * standby as its power mode again, and no further wake-up SGIs reach it. */
void redmi2_cpu_power_resumed(unsigned cpu);
void redmi2_cpu_power_wake(unsigned cpu_mask);

/* CPU 0 powered down until about `microseconds` have passed: true once it
 * resumes; false means it stayed on (not ready, or the firmware kept it on)
 * and the caller waits another way. */
bool redmi2_cpu0_sleep(uint32_t microseconds);
/* The wake-up timer's interrupt ID while CPU 0 can power down, else 0. */
unsigned redmi2_cpu0_wake_irq(void);
/* One more level-triggered SPI that wakes CPU 0 from a power-down (0: none),
 * enabled only while it is down and only if its line is low then. Whether
 * its line is up now, and whether it was up on the way into or out of the
 * last power-down. */
void redmi2_cpu0_wake_source(unsigned irq);
bool redmi2_cpu0_source_raised(void);
bool redmi2_cpu0_source_seen(void);

/* Whole-chip sleep in standby: the L2 cache goes off with CPU 0 and the RPM
 * takes the chip, turning the crystal off and lowering the core rails, and
 * wakes it through the MPM on its timer or the power key. Init after CPU 0's
 * power-down and the power key's interrupt are ready. Standby entry requests
 * the sleep set. redmi2_chip_sleep sleeps once that way, for about
 * `microseconds`: true once it slept, or if the power key's line came up as
 * it went down (the caller polls the key at once); false means it did not,
 * and the caller sleeps as usual. */
void redmi2_chip_sleep_init(void);
void redmi2_chip_sleep_standby(bool on);
bool redmi2_chip_sleep(uint32_t microseconds);

/* Each turn of CPU 0's loop, with the processes' user time so far: once
 * Wi-Fi's votes are in and while pages work, the cluster runs as fast as the
 * part's fuses allow (up to 1209.6 MHz, from the A53 PLL with the CPU rail at
 * the part's TURBO voltage), stepping down while the CPUs are hot
 * (cpu_clock.c); otherwise lk2nd's 800 MHz. */
void redmi2_cpu_clock_poll(uint64_t user_us);
/* Standby runs the CPU cluster at 200 MHz (GPLL0 / 4, the lowest rate in
 * Linux's msm8916 CPU table), from 800 MHz with the CPU rail as lk2nd left
 * it; waking restores the divider lk2nd chose (GPLL0 / 1, 800 MHz), and the
 * next polls the faster clock. A pending change or a source other than GPLL0
 * keeps its rate; a restore the mux does not confirm keeps 200 MHz until a
 * poll's retry, every 250 ms, takes. */
void redmi2_cpu_clock_standby(bool slow);
/* Whether the cluster may still run from the A53 PLL: a step down that did
 * not take, which the polls retry. Chip sleep must not cut its supplies. */
bool redmi2_cpu_clock_boosted(void);
/* Across a whole-chip sleep, as the vendor's ramp_up_first_cpu rewrites the
 * mux: its configuration before, and after, a changed one written back. */
uint32_t redmi2_cpu_clock_config(void);
void redmi2_cpu_clock_reapply(uint32_t cfg);

/* Called once while the loading screen is still visible: the A306 started,
 * its tile memory's self test run and the GPU off again, for the GPU service
 * to run pages' jobs on (gpu.c). Missing firmware or a failed test leaves
 * pages' WebGL on the CPU. */
void redmi2_adreno_init(void);
/* The GPU is off: the service has stopped it, it failed or never started.
 * Whole-chip sleep waits for it, as Linux suspends KGSL first. */
bool redmi2_adreno_resting(void);

/* How far the start the loading screen waits for has come (wifi.c): firmware
 * start, HAL and DMA. Complete once it no longer waits. */
void redmi2_wifi_startup_progress(uint32_t *done, uint32_t *total);
/* Whole-chip sleep: request the sleep set that releases the crystal and core
 * rails Wi-Fi's start-up voted for, then the PMIC rails standby leaves idle
 * (rails.c). */
void redmi2_wifi_sleep_set(void);
/* Whether Wi-Fi's start-up sent this processor's bus-clock votes and turned
 * the RPM's clock scaling on (rpm.c): without it the RPM brings the memory
 * clock back from a whole-chip sleep at a third of its speed. */
bool redmi2_wifi_clock_scaling(void);
/* Whether the chip may sleep: with the clock scaling on, no vote waiting for
 * its answer (one never answered keeps waiting), and the sleep set in, or
 * given up. */
bool redmi2_wifi_chip_may_sleep(void);
/* Whether Wi-Fi needs no further prompt service in standby: not started,
 * failed, or its radio off with no change under way and no sleep set (with
 * the rails' requests, rails.c) going out. */
bool redmi2_wifi_standby_settled(void);
#endif

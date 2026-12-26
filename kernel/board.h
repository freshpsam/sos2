#ifndef SOS2_KERNEL_BOARD_H
#define SOS2_KERNEL_BOARD_H
#include <stdbool.h>
#include <stdint.h>
#include "boot/devices.h"
#include "desktop/touch.h"

/* The board's part of the kernel's start and main loop (kernel/main.c):
 * each device's in its kernel_board.c (boards/redmi2, boards/gta7lite,
 * boards/nexus5, boards/pc), QEMU's machines' in boards/qemu/board.c. */

/* The loader's handoff checked (kernel/boot/memory.h) and its framebuffer,
 * if any, described: NULL, or why the system cannot start. */
const char *board_handoff(struct platform_devices *);
/* Once the desktop's pages have started (page_host_init): the board's
 * devices up to the first frame. */
void board_pages_ready(struct platform_devices *, struct framebuffer *screen);
/* After the protected processes start: what needs runtime files or device
 * mappings. True when the system starts in standby. */
bool board_processes_ready(const struct platform_devices *, const struct framebuffer *screen);

/* The power key's news, each pass of the main loop. */
enum board_power {
    BOARD_POWER_NONE,
    BOARD_POWER_PRESSED,    /* standby on or off */
    BOARD_POWER_SCREEN_OFF, /* the board's power driver says which */
    BOARD_POWER_SCREEN_ON
};

enum board_power board_power_poll(void);
/* Awake: input to the desktop's pages. */
void board_input(struct pointer_event *event);

/* Standby's first step, the pointer cancelled into cancel, and its last. */
void board_screen_standby(bool on, struct pointer_event *cancel);

/* The main loop's sleep in standby between polls, where the board has
 * nothing longer. */
enum { BOARD_STANDBY_POLL_US = 20000 };

/* What the start is at, in its order. Its long work reports it and polls in
 * between, so that a board's handler keeps its loading screen, its panel or
 * its watchdog going; the Redmi 2's loading screen fills one bar across the
 * phases. A handler must not allocate, access files, start processes or
 * re-enter a partially initialized service. */
enum boot_phase {
    BOOT_CONTROLS,
    BOOT_CHECK_ENGINE,
    BOOT_LOAD_ENGINE,
    BOOT_VERIFY_ENGINE,
    BOOT_MEMORY,
    BOOT_STORAGE,
    BOOT_SECURITY,
    BOOT_NETWORK,
    BOOT_CLOCK,
    BOOT_WIFI
};

typedef void (*boot_progress_handler)(enum boot_phase, uint32_t completed, uint32_t total);
void boot_progress_set_handler(boot_progress_handler);
void boot_progress_report(enum boot_phase, uint32_t completed, uint32_t total);
void boot_progress_poll(void);

/* What only some boards need of these steps, and the board's peripherals. An
 * absent callback means that it does not need that operation. */
struct battery_cell;
struct battery_view;
struct board_drivers {
    bool (*display_init)(const struct platform_devices *, struct framebuffer *);
    /* With the screen taken, before the desktop's pages, which draw into it. */
    void (*before_pages)(struct platform_devices *, struct framebuffer *screen);
    /* Each pass of the main loop, first; and awake, after the frame. */
    void (*poll)(void);
    void (*after_frame)(void);
    /* Entering standby once pages are frozen, and leaving it before they go
     * on; the sleep of a pass in it, else BOARD_STANDBY_POLL_US. */
    void (*system_standby)(bool on);
    void (*standby_sleep)(void);
    void (*display_poll)(void);
    /* Command-mode panels take a whole frame. Virtio takes a rectangle in
     * scanout pixels. Direct framebuffers need neither notification. */
    void (*frame_damaged)(void);
    void (*region_damaged)(unsigned x, unsigned y, unsigned width, unsigned height);
    void (*display_flush)(void);
    bool (*battery_read)(struct battery_view *);
    const struct battery_cell *battery_cell; /* voltage model, or NULL for a percentage gauge */
    bool (*vibrator_init)(void);
    bool (*vibrator_run)(bool on);
    uint32_t (*vibrator_brake)(void); /* braking time in microseconds */
    bool (*download_available)(void);
    bool (*download_mode)(bool arm); /* arm or clear the next boot into firmware download mode */
    void (*watchdog_feed)(void);
    /* After the panic screen, on the CPU that shows it; may not return. */
    void (*panic_recovery)(const char *message, uint32_t affinity, uint32_t timer_frequency);
};
extern const struct board_drivers board_drivers;

static inline void watchdog_feed(void) {
    if (board_drivers.watchdog_feed) board_drivers.watchdog_feed();
}
#endif

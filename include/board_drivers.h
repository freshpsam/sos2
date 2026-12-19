#ifndef SOS2_BOARD_DRIVERS_H
#define SOS2_BOARD_DRIVERS_H
#include <stdbool.h>
#include <stdint.h>

struct battery_cell;
struct battery_view;
struct framebuffer;
struct platform_devices;

/* Each linked kernel_board.c describes its peripherals. An absent callback
 * means the device does not need that operation. */
struct board_drivers {
    bool (*display_init)(const struct platform_devices *, struct framebuffer *);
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
#endif

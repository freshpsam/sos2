#include "platform.h"
#include "user_abi.h"
#include "desktop/graphics.h"
#include "desktop/display.h"
#include "desktop/haptics.h"
#include "smp.h"
#include "spinlock.h"
#include "board.h"
#include "boot/arm_trial.h"

static struct framebuffer *panic_screen;
static uint32_t panicking; /* CPU 0 has begun to stop the system. */

bool spinlocks_live CPU_PRIVATE;

void spinlocks_enable(void) {
    spinlocks_live = true;
    barrier();
}

void smp_stop_on_failure(void) {
    for (unsigned cpu = 1; cpu < CPU_MAX; ++cpu) {
        const char *failure = cpu_failure(cpu);
        if (failure) panic(failure);
    }
}

/* A lock another CPU holds. A CPU that failed holding it never lets go, so
 * CPU 0 looks for failed CPUs every 1024 tries, as its loop's turn would. */
void spin_lock_slow(struct spinlock *lock) {
    for (unsigned tries = 1;; ++tries) {
        if (!__atomic_load_n(&lock->held, __ATOMIC_RELAXED) && spin_try(lock)) return;
        arch_yield();
        if (!(tries % 1024) && !arch_cpu_affinity() &&
            !__atomic_load_n(&panicking, __ATOMIC_ACQUIRE))
            smp_stop_on_failure();
    }
}

void platform_set_framebuffer(struct framebuffer *fb) { panic_screen = fb; }

/* Boot error text at twice the desktop's small size, so a photo of the
 * phone's panel shows every character, in the pixel glyphs, which draw
 * without the face's renderer (it may be what failed): wrapped at spaces, to
 * the screen's width, and at newlines. Returns the y below its last line;
 * draws only when draw is set. */
static int panic_lines(int y, const char *text, bool draw) {
    enum { SCALE = 2, ADVANCE = 6 * SCALE, LINE = 10 * SCALE, COLUMNS = 120 };

    unsigned width = gfx_width(panic_screen);
    unsigned columns = width > 32 + ADVANCE ? (width - 32) / ADVANCE : 1;
    if (columns > COLUMNS) columns = COLUMNS;
    char line[COLUMNS + 1];
    while (*text && y < (int)gfx_height(panic_screen)) {
        unsigned n = 0, space = 0;
        for (; text[n] && text[n] != '\n' && n < columns; ++n)
            if (text[n] == ' ') space = n;
        /* A line that ends inside a word breaks at its last space, if any. */
        if (text[n] && text[n] != '\n' && text[n] != ' ' && space) n = space;
        memcpy(line, text, n);
        line[n] = 0;
        if (draw) gfx_text_dots(panic_screen, 16, y, line, SCALE, 0xffffff);
        y += LINE;
        text += n;
        if (*text == ' ' || *text == '\n') ++text;
    }
    return y;
}

/* The timer's frequency and floor((2^64 - 1) / frequency), set by the first
 * time_us(), on CPU 0 before any other starts; cached memory. */
static uint32_t timer_frequency CPU_PRIVATE;
static uint64_t timer_reciprocal CPU_PRIVATE;

static uint64_t multiply_high(uint64_t a, uint64_t b) {
#ifdef __SIZEOF_INT128__
    return (uint64_t)(((unsigned __int128)a * b) >> 64);
#else
    uint64_t low = (uint64_t)(uint32_t)a * (uint32_t)b, cross_a = (a >> 32) * (uint32_t)b,
             cross_b = (uint64_t)(uint32_t)a * (b >> 32);
    uint64_t middle = (low >> 32) + (uint32_t)cross_a + (uint32_t)cross_b;
    return (a >> 32) * (b >> 32) + (cross_a >> 32) + (cross_b >> 32) + (middle >> 32);
#endif
}

/* n / timer_frequency: the reciprocal's quotient is at most 2 short. */
static uint64_t timer_divide(uint64_t n, uint64_t *remainder) {
    uint64_t quotient = multiply_high(n, timer_reciprocal), rest = n - quotient * timer_frequency;
    while (rest >= timer_frequency) {
        rest -= timer_frequency;
        ++quotient;
    }
    *remainder = rest;
    return quotient;
}

/* The generic timer's virtual count in microseconds, exactly as
 * user_timer_us computes it, but multiplying by the frequency's reciprocal:
 * ARM32 has no 64-bit division, and libgcc's took half of the 950 cycles a
 * call cost on the Nexus 5, whose main loop reads the clock some 16 times a
 * turn. */
uint64_t time_us(void) {
    uint64_t count = arch_counter();
    if (!timer_frequency) {
        uint32_t frequency = arch_counter_frequency();
        if (!frequency) panic("architected timer has zero frequency");
        timer_reciprocal = UINT64_MAX / frequency;
        timer_frequency = frequency;
    }
    uint64_t remainder, seconds = timer_divide(count, &remainder);
    return seconds * 1000000 + timer_divide(remainder * 1000000, &remainder);
}

static uint64_t loop_time CPU_PRIVATE;

uint64_t loop_time_us(void) { return loop_time ? loop_time : time_us(); }

void loop_time_update(void) { loop_time = time_us(); }

void delay_us(uint64_t us) {
    for (uint64_t start = time_us(); time_us() - start < us;) { }
}

_Noreturn void panic(const char *message) {
    /* No loop is left to end a buzz. Only CPU 0 drives the vibrator, and its
     * SPMI wait reads the timer, whose zero frequency is itself a panic. */
    uint32_t affinity = arch_cpu_affinity(), frequency = arch_counter_frequency();
    if (affinity) {
        /* Another CPU leaves the report to CPU 0, which owns the display:
         * CPU 0 finds the failure on its loop's next turn, or while it waits
         * for a lock this CPU holds. Should it not take the report up within
         * 2 s, this CPU shows the message itself. */
        cpu_mark_failed(message);
        for (uint64_t at = arch_counter(); frequency && arch_counter() - at < 2ull * frequency;)
            if (__atomic_load_n(&panicking, __ATOMIC_ACQUIRE))
                for (;;) arch_wait_event();
    } else {
        __atomic_store_n(&panicking, 1, __ATOMIC_RELEASE);
    }
    if (!affinity && frequency) haptics_panic();
    if (panic_screen) {
        static const char stopped[] = "Boot stopped. Restart the device.";
        int bottom = panic_lines(panic_lines(52, message, false) + 12, stopped, false);
        int width = (int)gfx_width(panic_screen), height = (int)gfx_height(panic_screen);
        gfx_rect(panic_screen, 0, 0, width, height, 0x151a23);
        gfx_rect(panic_screen, 0, 0, width, bottom + 10, 0x801d25);
        gfx_text_dots(panic_screen, 16, 16, "sos2 BOOT ERROR", 2, 0xffffff);
        panic_lines(panic_lines(52, message, true) + 12, stopped, true);
        barrier();
        display_flush_error();
    }
#ifdef ARM_TRIALS
    if (!affinity && frequency) system_update_trial_panic();
#endif
    if (board_drivers.panic_recovery) board_drivers.panic_recovery(message, affinity, frequency);
    for (;;) arch_wait_event();
}

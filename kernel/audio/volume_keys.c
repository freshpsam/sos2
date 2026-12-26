#include "volume_keys.h"
#include "audio.h"
#include "desktop/page_host.h"
#include "platform.h"

enum { SAMPLE_US = 20000, STEADY_US = 40000, REPEAT_DELAY_US = 500000, REPEAT_US = 150000 };

/* +1 for a Volume Up step, -1 for Volume Down, 0 otherwise. */
static int step(int (*held)(void)) {
    static uint64_t sampled, since, stepped;
    static int candidate, steady;
    static bool started, repeating;
    uint64_t now = time_us();
    if (now - sampled < SAMPLE_US) return 0;
    sampled = now;
    int key = held();
    if (!started) {
        started = true;
        candidate = steady = key;
        since = now;
        return 0;
    }
    if (key != candidate) {
        candidate = key;
        since = now;
        return 0;
    }
    if (now - since < STEADY_US) return 0;
    if (key != steady) {
        steady = key;
        stepped = now;
        repeating = false;
        return key;
    }
    /* Nothing stepped yet: the key was held through the boot. */
    if (!key || !stepped || now - stepped < (repeating ? REPEAT_US : REPEAT_DELAY_US)) return 0;
    stepped = now;
    repeating = true;
    return key;
}

void volume_keys_poll(int (*held)(void)) {
    static bool headphones;
    int key = step(held);
    bool plugged = audio_headphones();
    if (!key && plugged == headphones) return;
    headphones = plugged;
    desktop_bar_volume(key);
}

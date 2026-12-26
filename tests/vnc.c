/* Feed the kernel's Tight encoder a looping picture beside static fine
 * detail. The host test drains each step to stdout in place of TCP. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "remote/desktop.c"

enum { WIDTH = 1280, HEIGHT = 720 };
static uint32_t pixels[HEIGHT][WIDTH], shadow[HEIGHT * WIDTH];
static uint32_t stream[DEFLATE_MEMORY / 4];
static uint8_t output[SEND_BYTES];

static void send_frame(void) {
    while (vnc.stage != IDLE || vnc.damaged) {
        bool progress = vnc_update_step();
        assert(progress && vnc.send_length <= sizeof(output));
        if (fwrite(output, 1, vnc.send_length, stdout) != vnc.send_length) abort();
        vnc.send_length = 0;
    }
}

int main(int argc, char **argv) {
    assert(argc == 2);
    struct framebuffer fb = {.pixels = pixels, .width = WIDTH, .height = HEIGHT,
                             .stride = sizeof(pixels[0]), .format = PIXEL_XRGB8888};
    remote_desktop_init(&fb);
    vnc.viewer = &vnc.clients[0];
    vnc.send = output;
    vnc.shadow = shadow;
    vnc.region = screen();
    vnc.continuous = true;
    vnc.wanted = (struct encodings){.encoding = ENCODING_TIGHT,
                                    .quality = 9, .lastrect = argv[1][0] == '1'};
    format_set(&vnc.format, native_format);
    deflate_init(&vnc.deflate, stream);

    for (unsigned y = 48; y < HEIGHT; ++y)
        for (unsigned x = 800; x < WIDTH; ++x)
            pixels[y][x] = x % 16 && y % 16 ? 0xffffff : 0x990000;

    vnc_mark(0, 0, WIDTH, HEIGHT, FORCED);
    for (unsigned frame = 0; frame < 5; ++frame) {
        /* Two noisy frames, each too large for a single JPEG. The page
         * invalidates its whole surface, including the unchanged grid. */
        uint32_t seed = 123 + frame % 2;
        for (unsigned y = 48; y < HEIGHT; ++y)
            for (unsigned x = 0; x < 800; ++x) {
                seed = seed * 1664525u + 1013904223u;
                pixels[y][x] = seed >> 8;
            }
        vnc.now += 33333;
        remote_desktop_damage(&fb, 0, 48, WIDTH, HEIGHT - 48);
        send_frame();
    }
    /* A clock update outside the measured region must not count. */
    pixels[0][0] = 0xffffff;
    remote_desktop_damage(&fb, 0, 0, 1, 1);
    send_frame();
    return 0;
}

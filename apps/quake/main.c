/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "render.h"
#include "maps/arena.inc"

#include <sos2.h>
#include <sos2/graphics.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

static uint32_t pixels[USER_SURFACE_WIDTH_MAX * USER_SURFACE_HEIGHT];

enum {
    KEY_1 = 2, KEY_2 = 3, KEY_TAB = 15, KEY_W = 17, KEY_R = 19, KEY_ENTER = 28,
    KEY_A = 30, KEY_S = 31, KEY_D = 32, KEY_F = 33, KEY_SPACE = 57,
    KEY_UP = 103, KEY_LEFT = 105, KEY_RIGHT = 106, KEY_DOWN = 108,
    FRAME_US = 33333, STEP_US = 8000, MAX_STEPS = 32,
    PAD_X = 70, PAD_Y = USER_SURFACE_HEIGHT - 70, PAD_HALF = 56,
    BUTTON_WIDTH = 84, BUTTON_HEIGHT = 33,
    JUMP_Y = USER_SURFACE_HEIGHT - 98, FIRE_Y = USER_SURFACE_HEIGHT - 55,
    WEAPON_WIDTH = 88, WEAPON_GAP = 6, WEAPON_Y = USER_SURFACE_HEIGHT - 47,
    SCORE_WIDTH = 96, SCORE_Y = 14,
    BOARD_WIDTH = 300, BOARD_Y = 100, PLAY_Y = BOARD_Y + 169
};

enum pointer_mode { POINTER_IDLE, POINTER_MOVE, POINTER_LOOK, POINTER_FIRE };

struct game {
    struct framebuffer screen;
    struct arena arena;
    bool keys[KEY_DOWN + 1];
    int pointer_x, pointer_y, press_x, press_y;
    enum pointer_mode pointer;
    float fire_until;
    bool visible, dirty, jump, dragging, scoreboard;
};

static uint64_t monotonic_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000u + (unsigned long)now.tv_nsec / 1000u;
}

static int weapon_x(const struct game *game, unsigned weapon) {
    return (int)game->screen.width / 2 - WEAPON_WIDTH - WEAPON_GAP / 2 +
        (int)weapon * (WEAPON_WIDTH + WEAPON_GAP);
}

static int right_x(const struct game *game, int width) {
    return (int)game->screen.width - width - 14;
}

static void reset_input(struct game *game) {
    memset(game->keys, 0, sizeof(game->keys));
    game->pointer = POINTER_IDLE;
    game->jump = false;
    game->fire_until = 0;
}

static void restart(struct game *game) {
    arena_restart(&game->arena);
    reset_input(game);
    game->scoreboard = false;
    game->dirty = true;
}

static void select_weapon(struct game *game, enum weapon weapon) {
    game->arena.fighters[0].weapon = weapon;
    game->dirty = true;
}

static void request_shot(struct game *game) {
    if (game->arena.fighters[0].health > 0 && game->arena.winner < 0)
        game->fire_until = game->arena.time + 0.25f;
}

static bool inside(int x, int y, int left, int top, int width, int height) {
    return x >= left && x < left + width && y >= top && y < top + height;
}

static void pointer_event(struct game *game, const struct user_event *input) {
    int x = input->x, y = input->y;
    if (!(input->flags & USER_EVENT_DOWN) || (input->flags & USER_EVENT_CANCEL)) {
        if (input->code == 2 && !(input->flags & USER_EVENT_CANCEL) &&
            game->pointer == POINTER_LOOK && !game->dragging &&
            abs(x - game->press_x) + abs(y - game->press_y) <= 6)
            request_shot(game);
        game->pointer = POINTER_IDLE;
        return;
    }

    if (input->code == 1) {
        game->press_x = x;
        game->press_y = y;
        game->dragging = false;
        if (game->arena.winner >= 0) {
            int center = (int)game->screen.width / 2;
            if (inside(x, y, center - 65, PLAY_Y, 130, BUTTON_HEIGHT))
                restart(game);
            return;
        }
        if (inside(x, y, right_x(game, SCORE_WIDTH), SCORE_Y, SCORE_WIDTH, BUTTON_HEIGHT)) {
            game->scoreboard = !game->scoreboard;
            game->dirty = true;
        } else if (inside(x, y, weapon_x(game, WEAPON_PULSE), WEAPON_Y, WEAPON_WIDTH, BUTTON_HEIGHT)) {
            select_weapon(game, WEAPON_PULSE);
        } else if (inside(x, y, weapon_x(game, WEAPON_ORB), WEAPON_Y, WEAPON_WIDTH, BUTTON_HEIGHT)) {
            select_weapon(game, WEAPON_ORB);
        } else if (inside(x, y, right_x(game, BUTTON_WIDTH), JUMP_Y, BUTTON_WIDTH, BUTTON_HEIGHT)) {
            game->jump = true;
        } else if (inside(x, y, right_x(game, BUTTON_WIDTH), FIRE_Y, BUTTON_WIDTH, BUTTON_HEIGHT)) {
            game->pointer = POINTER_FIRE;
            request_shot(game);
        } else if (abs(x - PAD_X) <= PAD_HALF && abs(y - PAD_Y) <= PAD_HALF) {
            game->pointer = POINTER_MOVE;
        } else {
            game->pointer = POINTER_LOOK;
        }
    } else if (game->pointer == POINTER_FIRE || game->pointer == POINTER_LOOK) {
        if (!game->dragging && abs(x - game->press_x) + abs(y - game->press_y) > 6) {
            game->dragging = true;
            game->pointer_x = game->press_x;
            game->pointer_y = game->press_y;
        }
        if (game->dragging && game->arena.fighters[0].health > 0) {
            arena_look(&game->arena.fighters[0], (game->pointer_x - x) * 0.23f,
                       (y - game->pointer_y) * 0.23f);
            game->dirty = true;
        }
    }
    game->pointer_x = x;
    game->pointer_y = y;
}

static void event(struct game *game, const struct user_event *input) {
    switch (input->type) {
    case USER_EVENT_SURFACE:
        game->visible = input->y != 0;
        game->dirty = true;
        if (!game->visible)
            reset_input(game);
        break;
    case USER_EVENT_FOCUS:
        if (!(input->flags & USER_EVENT_FOCUSED))
            reset_input(game);
        break;
    case USER_EVENT_RESET:
        reset_input(game);
        break;
    case USER_EVENT_KEY: {
        bool down = (input->flags & USER_EVENT_DOWN) != 0;
        if (input->code < sizeof(game->keys) / sizeof(game->keys[0]))
            game->keys[input->code] = down;
        if (down && !(input->flags & USER_EVENT_REPEAT)) {
            switch (input->code) {
            case KEY_R: restart(game); break;
            case KEY_1: select_weapon(game, WEAPON_PULSE); break;
            case KEY_2: select_weapon(game, WEAPON_ORB); break;
            case KEY_F:
            case KEY_ENTER: request_shot(game); break;
            case KEY_SPACE: game->jump = true; break;
            case KEY_TAB:
                game->scoreboard = !game->scoreboard;
                game->dirty = true;
                break;
            }
        }
        break;
    }
    case USER_EVENT_POINTER:
        pointer_event(game, input);
        break;
    }
}

static void tick(struct game *game) {
    struct controls controls = {
        .forward = game->keys[KEY_W] - game->keys[KEY_S],
        .side = game->keys[KEY_D] - game->keys[KEY_A],
        .turn = (game->keys[KEY_LEFT] - game->keys[KEY_RIGHT]) * 145.0f,
        .pitch = (game->keys[KEY_DOWN] - game->keys[KEY_UP]) * 115.0f,
        .jump = game->jump,
        .fire = game->keys[KEY_F] || game->keys[KEY_ENTER] || game->pointer == POINTER_FIRE ||
                game->fire_until > game->arena.time,
    };
    if (game->pointer == POINTER_MOVE) {
        controls.forward += (PAD_Y - game->pointer_y) / 43.0f;
        controls.side += (game->pointer_x - PAD_X) / 43.0f;
    }
    float fire_at = game->arena.fighters[0].fire_at;
    arena_step(&game->arena, &controls, STEP_US / 1000000.0f);
    if (game->arena.fighters[0].fire_at > fire_at)
        game->fire_until = 0;
    game->jump = false;
    game->dirty = true;
}

static void button(struct framebuffer *screen, int x, int y, int width, const char *label,
                   uint32_t accent, bool active) {
    gfx_rect(screen, x, y, width, BUTTON_HEIGHT, active ? 0x2c424b : 0x172630);
    gfx_rect(screen, x, y, width, active ? 3 : 1, accent);
    int text_width = gfx_text_width(label, 2);
    gfx_text(screen, x + (width - text_width) / 2, y + 10, label, 2, active ? 0xe8fff6 : 0xc7d8dc);
}

static void centered_text(struct framebuffer *screen, int y, const char *text, unsigned scale, uint32_t color) {
    int x = ((int)screen->width - gfx_text_width(text, scale)) / 2;
    gfx_text(screen, x, y, text, scale, color);
}

static void draw_scoreboard(struct game *game) {
    struct framebuffer *screen = &game->screen;
    const struct arena *arena = &game->arena;
    bool finished = arena->winner >= 0;
    int center = (int)screen->width / 2;
    int left = center - BOARD_WIDTH / 2;
    uint32_t accent = finished ? fighter_colors[arena->winner] : 0x68e5cb;
    gfx_rect(screen, left, BOARD_Y, BOARD_WIDTH, finished ? 210 : 164, 0x12212b);
    gfx_rect(screen, left, BOARD_Y, BOARD_WIDTH, 3, accent);

    char title[24];
    if (finished && arena->winner == 0)
        snprintf(title, sizeof(title), "YOU WIN");
    else if (finished)
        snprintf(title, sizeof(title), "%s WINS", arena_names[arena->winner]);
    else
        snprintf(title, sizeof(title), "FIRST TO %d", ARENA_FRAG_LIMIT);
    centered_text(screen, BOARD_Y + 17, title, 2, accent);
    for (int i = 0; i < ARENA_FIGHTERS; ++i) {
        char score[8];
        snprintf(score, sizeof(score), "%d", arena->fighters[i].score);
        int row = BOARD_Y + 52 + 24 * i;
        gfx_rect(screen, left + 19, row + 3, 6, 8, fighter_colors[i]);
        gfx_text(screen, left + 34, row, arena_names[i], 2, 0xd8e5e7);
        gfx_text(screen, left + BOARD_WIDTH - 42, row, score, 2, fighter_colors[i]);
    }
    if (finished)
        button(screen, center - 65, PLAY_Y, 130, "PLAY AGAIN", accent, true);
}

static void draw_hud(struct game *game) {
    struct framebuffer *screen = &game->screen;
    const struct arena *arena = &game->arena;
    const struct fighter *player = &arena->fighters[0];
    char text[56];
    int leader = 0;
    for (int i = 1; i < ARENA_FIGHTERS; ++i)
        if (arena->fighters[i].score > arena->fighters[leader].score)
            leader = i;
    snprintf(text, sizeof(text), "YOU %d   LEAD %d/%d", player->score,
             arena->fighters[leader].score, ARENA_FRAG_LIMIT);
    gfx_rect(screen, 14, 14, 201, 32, 0x142430);
    gfx_rect(screen, 14, 14, 3, 32, fighter_colors[leader]);
    gfx_text(screen, 25, 23, text, 2, 0xe0f2ef);
    button(screen, right_x(game, SCORE_WIDTH), SCORE_Y, SCORE_WIDTH, "SCORES",
           0x5f9e9e, game->scoreboard);

    if (arena->frag_until > arena->time) {
        snprintf(text, sizeof(text), "%s SCORED AGAINST %s",
                 arena_names[arena->last_attacker], arena_names[arena->last_victim]);
        centered_text(screen, 63, text, 1, 0xe9f1ea);
    }

    button(screen, PAD_X - 16, PAD_Y - 52, 32, "^", 0x52727e, false);
    button(screen, PAD_X - 16, PAD_Y + 20, 32, "V", 0x52727e, false);
    button(screen, PAD_X - 52, PAD_Y - 16, 32, "<", 0x52727e, false);
    button(screen, PAD_X + 20, PAD_Y - 16, 32, ">", 0x52727e, false);
    button(screen, right_x(game, BUTTON_WIDTH), JUMP_Y, BUTTON_WIDTH, "JUMP", 0x5f9e9e, false);
    button(screen, right_x(game, BUTTON_WIDTH), FIRE_Y, BUTTON_WIDTH, "FIRE",
           weapon_colors[player->weapon], game->pointer == POINTER_FIRE || game->keys[KEY_F]);
    for (unsigned i = 0; i < WEAPON_COUNT; ++i) {
        snprintf(text, sizeof(text), "%u %s", i + 1, weapon_names[i]);
        button(screen, weapon_x(game, i), WEAPON_Y, WEAPON_WIDTH, text,
               weapon_colors[i], player->weapon == (enum weapon)i);
    }

    uint32_t hp = player->health <= 25 || player->hurt_until > arena->time ? 0xff785e : 0x73e4be;
    int health_y = USER_SURFACE_HEIGHT - 43;
    gfx_rect(screen, 132, health_y, 80, 29, 0x172630);
    snprintf(text, sizeof(text), "HP %d", player->health);
    gfx_text(screen, 139, health_y + 5, text, 2, hp);
    gfx_rect(screen, 139, health_y + 22, 65, 3, 0x48545b);
    gfx_rect(screen, 139, health_y + 22, 65 * player->health / ARENA_MAX_HEALTH, 3, hp);

    if (arena->winner >= 0 || game->scoreboard) {
        draw_scoreboard(game);
    } else if (player->health <= 0) {
        snprintf(text, sizeof(text), "RESPAWN IN %d", (int)ceilf(player->respawn_at - arena->time));
        centered_text(screen, 188, text, 3, 0xffd2b0);
    } else {
        int cx = (int)screen->width / 2, cy = USER_SURFACE_HEIGHT / 2;
        uint32_t cross = arena->hit_until > arena->time ? 0xffbf77 : 0xe5faf5;
        int size = arena->hit_until > arena->time ? 7 : 4;
        gfx_rect(screen, cx - size, cy, 2 * size + 1, 1, cross);
        gfx_rect(screen, cx, cy - size, 1, 2 * size + 1, cross);
        if (player->shield_until > arena->time)
            centered_text(screen, WEAPON_Y - 15, "SPAWN SHIELD", 1, 0xb9f3e0);
    }
}

static const char *load_arena(unsigned width) {
    void *bsp = malloc(ARENA_BSP_SIZE);
    if (!bsp)
        return "Insufficient memory for the arena";
    unsigned long size = ARENA_BSP_SIZE;
    dheader_t header;
    if (uncompress(bsp, &size, arena_bsp_z, sizeof(arena_bsp_z)) != Z_OK ||
        size != ARENA_BSP_SIZE || !CM_LoadMap(bsp, size, &header)) {
        free(bsp);
        return "Could not load the built-in arena";
    }
    if (!arena_setup())
        return "Could not place all fighters on the map";
    return renderer_start(bsp, &header, width);
}

int main(void) {
    unsigned width = sos2_surface_width();
    struct game game = {.screen = {
        .pixels = pixels, .width = width, .height = USER_SURFACE_HEIGHT,
        .stride = width * sizeof(*pixels), .format = PIXEL_ARGB8888
    }};
    const char *error = load_arena(width);
    if (!error)
        restart(&game);
    uint64_t previous = 0, next_frame = 0;
    unsigned pending = 0;

    for (;;) {
        bool running = game.visible && !error && game.arena.winner < 0;
        uint32_t timeout = USER_THREAD_WAIT_FOREVER;
        if (game.visible && !error && (running || game.dirty)) {
            uint64_t now = monotonic_us();
            timeout = next_frame > now ? (uint32_t)(next_frame - now) : 0;
        }

        struct user_event events[16];
        int count = sos2_event_read(events, 16, timeout);
        if (count < 0)
            return 1;

        uint64_t now = monotonic_us();
        if (running && previous) {
            /* Advance held input before applying the newly arrived events. */
            uint64_t elapsed = now - previous;
            pending += elapsed > MAX_STEPS * STEP_US ? MAX_STEPS * STEP_US : (unsigned)elapsed;
            while (pending >= STEP_US) {
                tick(&game);
                pending -= STEP_US;
            }
        } else {
            pending = 0;
        }
        previous = now;
        for (int i = 0; i < count; ++i) {
            if (!error || events[i].type == USER_EVENT_SURFACE)
                event(&game, &events[i]);
        }
        if (!game.visible) {
            previous = next_frame = 0;
            continue;
        }

        if (!error && game.dirty && now >= next_frame) {
            next_frame = now + FRAME_US;
            if (renderer_draw(pixels, &game.arena)) {
                draw_hud(&game);
                sos2_surface_present(pixels, NULL, NULL, 0);
                game.dirty = false;
            } else {
                error = "Could not read the 3D framebuffer";
            }
        }
        if (error && game.dirty) {
            gfx_rect(&game.screen, 0, 0, width, USER_SURFACE_HEIGHT, 0x17282e);
            gfx_text_within(&game.screen, 24, 26, error, 2, 0xd3eee9, width - 48);
            sos2_surface_present(pixels, NULL, NULL, 0);
            game.dirty = false;
        }
    }
}

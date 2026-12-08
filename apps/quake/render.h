/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QUAKE_RENDER_H
#define QUAKE_RENDER_H

#include "arena.h"

extern const uint32_t fighter_colors[ARENA_FIGHTERS];
extern const uint32_t weapon_colors[WEAPON_COUNT];

const char *renderer_start(const void *bsp, const dheader_t *header, unsigned width);
bool renderer_draw(uint32_t *pixels, const struct arena *arena);

#endif

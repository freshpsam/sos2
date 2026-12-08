/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QUAKE_MOVEMENT_H
#define QUAKE_MOVEMENT_H

#include "../qcommon/cm_public.h"

enum {
    PLAYER_GRAVITY = 800, PLAYER_EYE = 26,
    PLAYER_RADIUS = 15, PLAYER_BELOW = 24, PLAYER_ABOVE = 32,
};

struct movement {
    vec3_t origin;
    vec3_t velocity;
};

void PM_Trace(trace_t *trace, const vec3_t start, const vec3_t end);
void PM_ClipVelocity(const vec3_t in, const vec3_t normal, vec3_t out, float overbounce);
void PM_StepSlideMove(struct movement *move, const float *ground, float dt, qboolean gravity);

#endif

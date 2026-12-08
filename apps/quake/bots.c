/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "arena.h"


enum {
    GRID_STEP = 32, GRID_X = -432, GRID_Y = -336,
    GRID_WIDTH = 28, GRID_HEIGHT = 22, GRID_COUNT = GRID_WIDTH * GRID_HEIGHT
};
static struct {
    vec3_t position;
    unsigned links;
    bool open;
} navigation[GRID_COUNT];

static const int neighbor[] = {1, GRID_WIDTH, -1, -GRID_WIDTH};

static bool walkable(const vec3_t from, const vec3_t to) {
    if (fabsf(from[2] - to[2]) > 18.25f)
        return false;
    const float height = fmaxf(from[2], to[2]) + 0.25f;
    const vec3_t start = {from[0], from[1], height};
    const vec3_t end = {to[0], to[1], height};
    trace_t trace;
    PM_Trace(&trace, start, end);
    return !trace.startsolid && trace.fraction == 1.0f;
}

void bots_build_navigation(void) {
    for (int row = 0; row < GRID_HEIGHT; ++row)
        for (int col = 0; col < GRID_WIDTH; ++col) {
            int node = row * GRID_WIDTH + col;
            const vec3_t high = {GRID_X + col * GRID_STEP, GRID_Y + row * GRID_STEP, 180};
            const vec3_t low = {high[0], high[1], 0};
            trace_t trace;
            PM_Trace(&trace, high, low);
            navigation[node].open = !trace.startsolid && trace.fraction < 1 &&
                                    trace.plane.normal[2] >= 0.7f;
            navigation[node].links = 0;
            VectorCopy(trace.endpos, navigation[node].position);
        }

    for (int node = 0; node < GRID_COUNT; ++node) {
        if (!navigation[node].open)
            continue;
        for (int dir = 0; dir < 2; ++dir) {
            if ((dir == 0 && node % GRID_WIDTH == GRID_WIDTH - 1) ||
                (dir == 1 && node / GRID_WIDTH == GRID_HEIGHT - 1))
                continue;
            int next = node + neighbor[dir];
            if (navigation[next].open && walkable(navigation[node].position, navigation[next].position)) {
                navigation[node].links |= 1u << dir;
                navigation[next].links |= 1u << (dir + 2);
            }
        }
    }
}

static int closest_node(const vec3_t position) {
    int best = -1;
    float distance = 96.0f * 96.0f;
    for (int i = 0; i < GRID_COUNT; ++i) {
        if (!navigation[i].links)
            continue;
        vec3_t delta;
        VectorSubtract(navigation[i].position, position, delta);
        float length = VectorLengthSquared(delta);
        if (length < distance && walkable(position, navigation[i].position)) {
            distance = length;
            best = i;
        }
    }
    return best;
}

static int next_waypoint(const vec3_t from, const vec3_t to) {
    int start = closest_node(from), goal = closest_node(to);
    if (start < 0 || goal < 0 || start == goal)
        return -1;

    /* This grid represents static BSP brush clearance. Dynamic opponents
     * stay in the movement and line-of-sight checks. */
    int16_t queue[GRID_COUNT], first[GRID_COUNT];
    for (int i = 0; i < GRID_COUNT; ++i)
        first[i] = -1;
    queue[0] = first[start] = start;
    int used = 1;
    for (int i = 0; i < used; ++i) {
        int node = queue[i];
        for (unsigned dir = 0; dir < sizeof(neighbor) / sizeof(neighbor[0]); ++dir) {
            if (!(navigation[node].links & (1u << dir)))
                continue;
            int next = node + neighbor[dir];
            if (first[next] >= 0)
                continue;
            first[next] = node == start ? next : first[node];
            if (next == goal)
                return first[next];
            queue[used++] = next;
        }
    }
    return -1;
}

static float aim_error(struct arena *arena, float spread) {
    return ((arena_random(arena) >> 16) / 32767.5f - 1.0f) * spread;
}

static void choose_target(struct arena *arena, int index) {
    struct bot *bot = &arena->bots[index - 1];
    const struct fighter *fighter = &arena->fighters[index];
    vec3_t eye;
    arena_eye(fighter, eye);

    int best = -1;
    float best_cost = INFINITY;
    bool visible = false;
    for (int i = 0; i < ARENA_FIGHTERS; ++i) {
        const struct fighter *opponent = &arena->fighters[i];
        if (i == index || opponent->health <= 0)
            continue;
        vec3_t target, delta;
        arena_eye(opponent, target);
        VectorSubtract(target, eye, delta);
        bool seen = arena_line_of_sight(eye, target);
        float cost = VectorLengthSquared(delta) + (seen ? 0.0f : 800.0f * 800.0f);
        if (cost < best_cost) {
            best = i;
            best_cost = cost;
            visible = seen;
        }
    }
    if (visible && (bot->target != best || !bot->sees_target))
        bot->attack_at = fmaxf(bot->attack_at, arena->time + 0.22f);

    bot->target = best;
    bot->sees_target = visible;
    bot->waypoint = -1;
    if (best >= 0) {
        const float *position = arena->fighters[best].move.origin;
        if (!walkable(fighter->move.origin, position))
            bot->waypoint = next_waypoint(fighter->move.origin, position);
    }
    bot->yaw_error = aim_error(arena, 5.2f);
    bot->pitch_error = aim_error(arena, 3.2f);
    bot->think_at = arena->time + 0.24f + (float)index * 0.012f;
}

void bot_drive(struct arena *arena, int index, struct drive *drive, float dt) {
    struct fighter *fighter = &arena->fighters[index];
    struct bot *bot = &arena->bots[index - 1];
    if (arena->time >= bot->think_at || bot->target < 0 || arena->fighters[bot->target].health <= 0)
        choose_target(arena, index);
    if (bot->target < 0)
        return;

    const struct fighter *opponent = &arena->fighters[bot->target];
    vec3_t pursuit;
    VectorSubtract(opponent->move.origin, fighter->move.origin, pursuit);

    if (bot->waypoint >= 0) {
        VectorSubtract(navigation[bot->waypoint].position, fighter->move.origin, drive->wish);
        drive->wish[2] = 0;
        if (VectorLengthSquared(drive->wish) < 11.0f * 11.0f)
            bot->think_at = 0;
    } else if (!bot->sees_target || VectorLengthSquared(pursuit) > 310.0f * 310.0f) {
        VectorSet(drive->wish, pursuit[0], pursuit[1], 0);
    } else {
        /* Change strafe direction over time so bots can move out of corners. */
        float direction = ((int)(arena->time * 0.8f) + index) % 2 ? 1.0f : -1.0f;
        float advance = VectorLengthSquared(pursuit) < 92.0f * 92.0f ? -0.75f : 0.18f;
        VectorSet(drive->wish, direction * pursuit[1] + advance * pursuit[0],
                  -direction * pursuit[0] + advance * pursuit[1], 0);
    }
    VectorNormalize(drive->wish);

    vec3_t aim;
    if (bot->sees_target || bot->waypoint < 0) {
        VectorCopy(pursuit, aim);
        aim[2] -= 9.0f;
    } else {
        VectorCopy(drive->wish, aim);
    }
    if (VectorLengthSquared(aim) < 1.0f)
        return;

    float yaw = atan2f(aim[1], aim[0]) / DEG2RAD(1.0f) + bot->yaw_error;
    float pitch = -atan2f(aim[2], hypotf(aim[0], aim[1])) / DEG2RAD(1.0f) + bot->pitch_error;
    float turn = remainderf(yaw - fighter->angles[YAW], 360.0f);
    float tilt = pitch - fighter->angles[PITCH];
    arena_look(fighter, fmaxf(-285.0f * dt, fminf(285.0f * dt, turn)),
               fmaxf(-245.0f * dt, fminf(245.0f * dt, tilt)));
    float range = fighter->weapon == WEAPON_ORB ? 470.0f : 810.0f;
    drive->fire = bot->sees_target && opponent->shield_until <= arena->time &&
                  arena->time >= bot->attack_at && fabsf(turn) < 8.0f && fabsf(tilt) < 6.0f &&
                  VectorLengthSquared(pursuit) <= range * range;
}

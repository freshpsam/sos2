/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "arena.h"
#include "engine/game/surfaceflags.h"

const char *const arena_names[ARENA_FIGHTERS] = {"YOU", "AMBER", "IRIS", "MINT"};
const char *const weapon_names[WEAPON_COUNT] = {"PULSE", "ORB"};

static const struct {
    vec2_t point;
    float yaw;
} spawn_sites[] = {
    {{-350,    0},    0},
    {{ 356,  146},  180},
    {{ 318, -224},  155},
    {{-142,  192},  -45},
    {{-358, -244},   30},
    {{ 138,  -44},  160},
    {{  83,  254},  -90},
    {{-137, -215},   30},
};

enum { SPAWN_COUNT = sizeof(spawn_sites) / sizeof(spawn_sites[0]) };
static vec3_t spawns[SPAWN_COUNT];
static bool spawn_open[SPAWN_COUNT];

bool arena_setup(void) {
    unsigned count = 0;
    for (unsigned i = 0; i < SPAWN_COUNT; ++i) {
        const vec3_t high = {spawn_sites[i].point[0], spawn_sites[i].point[1], 180};
        const vec3_t low = {high[0], high[1], 0};
        trace_t ground;
        PM_Trace(&ground, high, low);
        spawn_open[i] = !ground.startsolid && ground.fraction < 1 && ground.plane.normal[2] >= 0.7f;
        if (spawn_open[i]) {
            VectorCopy(ground.endpos, spawns[i]);
            ++count;
        }
    }
    if (count < ARENA_FIGHTERS)
        return false;
    bots_build_navigation();
    return true;
}

static void spawn(struct arena *arena, int index, int site) {
    struct fighter *fighter = &arena->fighters[index];
    VectorCopy(spawns[site], fighter->move.origin);
    VectorClear(fighter->move.velocity);
    VectorSet(fighter->angles, 0, spawn_sites[site].yaw, 0);
    fighter->health = ARENA_MAX_HEALTH;
    fighter->shield_until = arena->time + 1.15f;
    fighter->fire_at = arena->time;
    fighter->muzzle_until = fighter->hurt_until = 0;
    if (index > 0) {
        arena->bots[index - 1] = (struct bot){
            .target = -1, .waypoint = -1, .attack_at = arena->time + 0.55f
        };
    }
}

static int distant_spawn(const struct arena *arena) {
    int best = 0;
    float best_clearance = -1;
    for (int i = 0; i < SPAWN_COUNT; ++i) {
        if (!spawn_open[i])
            continue;
        float nearest = INFINITY;
        for (int j = 0; j < ARENA_FIGHTERS; ++j) {
            if (arena->fighters[j].health <= 0)
                continue;
            vec3_t separation;
            VectorSubtract(spawns[i], arena->fighters[j].move.origin, separation);
            nearest = fminf(nearest, VectorLengthSquared(separation));
        }
        if (nearest > best_clearance) {
            best_clearance = nearest;
            best = i;
        }
    }
    return best;
}

void arena_restart(struct arena *arena) {
    *arena = (struct arena){.winner = -1, .random = 0x58af4d1bu};
    int site = 0;
    for (int i = 0; i < ARENA_FIGHTERS; ++i) {
        while (!spawn_open[site])
            ++site;
        arena->fighters[i].weapon = i == 2 ? WEAPON_ORB : WEAPON_PULSE;
        spawn(arena, i, site++);
    }
}

uint32_t arena_random(struct arena *arena) {
    uint32_t value = arena->random;
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    arena->random = value;
    return value;
}

void arena_look(struct fighter *fighter, float yaw, float pitch) {
    fighter->angles[YAW] = remainderf(fighter->angles[YAW] + yaw, 360.0f);
    fighter->angles[PITCH] = fminf(82.0f, fmaxf(-82.0f, fighter->angles[PITCH] + pitch));
}

void arena_eye(const struct fighter *fighter, vec3_t eye) {
    VectorCopy(fighter->move.origin, eye);
    eye[2] += PLAYER_EYE;
}

static void trace_world(trace_t *trace, const vec3_t from, const vec3_t to) {
    const vec3_t point = {0, 0, 0};
    CM_BoxTrace(trace, from, to, point, point, CONTENTS_SOLID);
}

bool arena_line_of_sight(const vec3_t from, const vec3_t to) {
    trace_t wall;
    trace_world(&wall, from, to);
    return !wall.startsolid && wall.fraction == 1.0f;
}

static void move_fighter(struct arena *arena, int index, const struct drive *drive, float dt) {
    struct movement *move = &arena->fighters[index].move;
    vec3_t original, down;
    VectorCopy(move->origin, original);
    VectorCopy(original, down);
    down[2] -= 0.5f;
    trace_t ground;
    PM_Trace(&ground, original, down);

    float *velocity = move->velocity;
    bool grounded = ground.fraction < 1.0f && ground.plane.normal[2] >= 0.7f && velocity[2] <= 0.0f;
    if (grounded) {
        velocity[2] = 0;
        if (drive->jump) {
            velocity[2] = 270.0f;
            grounded = false;
        } else {
            /* Quake III ground friction with no water or timed movement states. */
            float speed = hypotf(velocity[0], velocity[1]);
            if (speed < 1.0f) {
                velocity[0] = velocity[1] = 0;
            } else {
                float scale = fmaxf(0.0f, speed - fmaxf(speed, 100.0f) * 6.0f * dt) / speed;
                VectorScale(velocity, scale, velocity);
            }
        }
    }

    vec3_t wish;
    float amount = VectorNormalize2(drive->wish, wish);
    if (amount > 0.0f) {
        float speed = (index == 0 ? 270.0f : 190.0f) * fminf(1.0f, amount);
        float gain = fminf((grounded ? 10.0f : 1.0f) * dt * speed,
                           speed - DotProduct(velocity, wish));
        if (gain > 0.0f)
            VectorMA(velocity, gain, wish, velocity);
    }

    if (grounded)
        PM_ClipVelocity(velocity, ground.plane.normal, velocity, 1.001f);
    PM_StepSlideMove(move, grounded ? ground.plane.normal : NULL, dt, !grounded);

    for (int j = 0; j < ARENA_FIGHTERS; ++j) {
        const struct fighter *other = &arena->fighters[j];
        if (j == index || other->health <= 0)
            continue;
        vec3_t delta;
        VectorSubtract(move->origin, other->move.origin, delta);
        if (fabsf(delta[0]) < 2 * PLAYER_RADIUS && fabsf(delta[1]) < 2 * PLAYER_RADIUS &&
            fabsf(delta[2]) < PLAYER_ABOVE + PLAYER_BELOW) {
            VectorCopy(original, move->origin);
            VectorClear(velocity);
            return;
        }
    }
}

static float fighter_intersection(const struct fighter *fighter, const vec3_t from, const vec3_t to) {
    const vec3_t low = {-PLAYER_RADIUS, -PLAYER_RADIUS, -PLAYER_BELOW};
    const vec3_t high = {PLAYER_RADIUS, PLAYER_RADIUS, PLAYER_ABOVE};
    float entry = 0, exit = 1;
    for (int axis = 0; axis < 3; ++axis) {
        float start = from[axis] - fighter->move.origin[axis];
        float travel = to[axis] - from[axis];
        if (fabsf(travel) < 0.00001f) {
            if (start < low[axis] || start > high[axis])
                return 1;
        } else {
            float a = (low[axis] - start) / travel;
            float b = (high[axis] - start) / travel;
            entry = fmaxf(entry, fminf(a, b));
            exit = fminf(exit, fmaxf(a, b));
            if (entry > exit)
                return 1;
        }
    }
    return entry;
}

/* The world clips the shot before the fighter search, including when a
 * projectile crosses several units between ticks. */
static int trace_attack(const struct arena *arena, int owner, const vec3_t from,
                        const vec3_t to, vec3_t impact, bool *blocked) {
    trace_t wall;
    trace_world(&wall, from, to);
    if (wall.startsolid) {
        *blocked = true;
        VectorCopy(from, impact);
        return -1;
    }
    float best = wall.fraction;
    int hit = -1;
    for (int i = 0; i < ARENA_FIGHTERS; ++i) {
        if (i == owner || arena->fighters[i].health <= 0)
            continue;
        float fraction = fighter_intersection(&arena->fighters[i], from, to);
        if (fraction < best) {
            best = fraction;
            hit = i;
        }
    }
    *blocked = best < 1;
    for (int axis = 0; axis < 3; ++axis)
        impact[axis] = from[axis] + best * (to[axis] - from[axis]);
    return hit;
}

static void damage(struct arena *arena, int owner, int victim, int amount) {
    struct fighter *other = &arena->fighters[victim];
    if (other->health <= 0 || other->shield_until > arena->time)
        return;
    other->health -= amount;
    other->hurt_until = arena->time + 0.20f;
    if (owner == 0)
        arena->hit_until = arena->time + 0.14f;
    if (other->health <= 0) {
        other->health = 0;
        other->respawn_at = arena->time + 2.0f;
        VectorClear(other->move.velocity);
        arena->last_attacker = owner;
        arena->last_victim = victim;
        arena->frag_until = arena->time + 2.5f;
        if (++arena->fighters[owner].score >= ARENA_FRAG_LIMIT)
            arena->winner = owner;
    }
}

static void add_effect(struct arena *arena, enum effect_kind kind, enum weapon weapon,
                       int owner, const vec3_t from, const vec3_t to, float duration) {
    struct effect *effect = &arena->effects[arena->next_effect];
    arena->next_effect = (arena->next_effect + 1) % ARENA_EFFECTS;
    *effect = (struct effect){
        .kind = kind, .weapon = weapon, .owner = owner, .expires = arena->time + duration
    };
    VectorCopy(from, effect->from);
    VectorCopy(to, effect->to);
}

static void fire_weapon(struct arena *arena, int index) {
    struct fighter *fighter = &arena->fighters[index];
    const enum weapon weapon = fighter->weapon;
    fighter->fire_at = arena->time + (weapon == WEAPON_PULSE ? 0.23f : 0.78f) *
        (index == 0 ? 1.0f : 1.55f);
    fighter->shield_until = arena->time;
    fighter->muzzle_until = arena->time + 0.11f;

    vec3_t eye, forward;
    arena_eye(fighter, eye);
    AngleVectors(fighter->angles, forward, NULL, NULL);

    if (weapon == WEAPON_PULSE) {
        vec3_t end, impact;
        VectorMA(eye, 1200.0f, forward, end);
        bool blocked;
        int victim = trace_attack(arena, index, eye, end, impact, &blocked);
        add_effect(arena, EFFECT_BEAM, weapon, index, eye, impact, 0.12f);
        if (blocked)
            add_effect(arena, EFFECT_IMPACT, weapon, index, impact, impact, 0.16f);
        if (victim >= 0)
            damage(arena, index, victim, index == 0 ? 20 : 15);
        return;
    }

    for (int i = 0; i < ARENA_ORBS; ++i) {
        struct orb *orb = &arena->orbs[i];
        if (orb->expires > arena->time)
            continue;
        VectorCopy(eye, orb->position);
        VectorScale(forward, 490.0f, orb->velocity);
        orb->owner = index;
        orb->expires = arena->time + 2.1f;
        return;
    }
}

static void step_orbs(struct arena *arena, float dt) {
    for (int i = 0; i < ARENA_ORBS && arena->winner < 0; ++i) {
        struct orb *orb = &arena->orbs[i];
        if (orb->expires <= arena->time)
            continue;
        vec3_t end, impact;
        VectorMA(orb->position, dt, orb->velocity, end);
        bool blocked;
        int victim = trace_attack(arena, orb->owner, orb->position, end, impact, &blocked);
        VectorCopy(impact, orb->position);
        if (!blocked)
            continue;

        orb->expires = 0;
        add_effect(arena, EFFECT_IMPACT, WEAPON_ORB, orb->owner, impact, impact, 0.31f);
        if (victim >= 0)
            damage(arena, orb->owner, victim, orb->owner == 0 ? 58 : 50);
        for (int other = 0; other < ARENA_FIGHTERS && arena->winner < 0; ++other) {
            if (other == victim || other == orb->owner || arena->fighters[other].health <= 0)
                continue;
            vec3_t center, delta;
            VectorCopy(arena->fighters[other].move.origin, center);
            center[2] += 5;
            VectorSubtract(center, impact, delta);
            float distance = sqrtf(VectorLengthSquared(delta));
            if (distance < 76.0f && arena_line_of_sight(impact, center)) {
                int amount = (int)(1.0f + 34.0f * (1.0f - distance / 76.0f));
                damage(arena, orb->owner, other, amount);
            }
        }
    }
}

void arena_step(struct arena *arena, const struct controls *controls, float dt) {
    if (arena->winner >= 0)
        return;
    arena->time += dt;

    struct drive drives[ARENA_FIGHTERS] = {0};
    struct fighter *player = &arena->fighters[0];
    for (int i = 0; i < ARENA_FIGHTERS; ++i)
        if (arena->fighters[i].health <= 0 && arena->fighters[i].respawn_at <= arena->time)
            spawn(arena, i, distant_spawn(arena));

    if (player->health > 0) {
        if (controls->turn || controls->pitch)
            arena_look(player, controls->turn * dt, controls->pitch * dt);
        const vec3_t yaw = {0, player->angles[YAW], 0};
        vec3_t forward, right;
        AngleVectors(yaw, forward, right, NULL);
        VectorScale(forward, controls->forward, drives[0].wish);
        VectorMA(drives[0].wish, controls->side, right, drives[0].wish);
        drives[0].jump = controls->jump;
        drives[0].fire = controls->fire;
    }

    for (int i = 1; i < ARENA_FIGHTERS; ++i)
        if (arena->fighters[i].health > 0)
            bot_drive(arena, i, &drives[i], dt);
    for (int i = 0; i < ARENA_FIGHTERS; ++i)
        if (arena->fighters[i].health > 0)
            move_fighter(arena, i, &drives[i], dt);
    for (int i = 0; i < ARENA_FIGHTERS && arena->winner < 0; ++i)
        if (arena->fighters[i].health > 0 && drives[i].fire && arena->fighters[i].fire_at <= arena->time)
            fire_weapon(arena, i);
    step_orbs(arena, dt);
}

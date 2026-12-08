/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QUAKE_ARENA_H
#define QUAKE_ARENA_H

#include "engine/game/movement.h"

enum {
    ARENA_FIGHTERS = 4,
    ARENA_FRAG_LIMIT = 8,
    ARENA_MAX_HEALTH = 100,
    ARENA_ORBS = 24,
    ARENA_EFFECTS = 24,
};

enum weapon { WEAPON_PULSE, WEAPON_ORB, WEAPON_COUNT };
enum effect_kind { EFFECT_BEAM, EFFECT_IMPACT };

struct fighter {
    struct movement move;
    vec3_t angles;
    int health, score;
    enum weapon weapon;
    float fire_at, respawn_at, shield_until, muzzle_until, hurt_until;
};

struct bot {
    int target, waypoint;
    float think_at, attack_at, yaw_error, pitch_error;
    bool sees_target;
};

struct orb {
    vec3_t position, velocity;
    float expires;
    int owner;
};

struct effect {
    vec3_t from, to;
    float expires;
    enum effect_kind kind;
    enum weapon weapon;
    int owner;
};

struct arena {
    struct fighter fighters[ARENA_FIGHTERS];
    struct bot bots[ARENA_FIGHTERS - 1];
    struct orb orbs[ARENA_ORBS];
    struct effect effects[ARENA_EFFECTS];
    int winner, last_attacker, last_victim;
    unsigned next_effect;
    uint32_t random;
    float time, hit_until, frag_until;
};

struct controls {
    float forward, side, turn, pitch;
    bool fire, jump;
};

struct drive {
    vec3_t wish;
    bool fire, jump;
};

extern const char *const arena_names[ARENA_FIGHTERS];
extern const char *const weapon_names[WEAPON_COUNT];

bool arena_setup(void);
void arena_restart(struct arena *arena);
void arena_step(struct arena *arena, const struct controls *controls, float dt);
void arena_look(struct fighter *fighter, float yaw, float pitch);
void arena_eye(const struct fighter *fighter, vec3_t eye);
bool arena_line_of_sight(const vec3_t from, const vec3_t to);
uint32_t arena_random(struct arena *arena);

void bots_build_navigation(void);
void bot_drive(struct arena *arena, int index, struct drive *drive, float dt);

#endif

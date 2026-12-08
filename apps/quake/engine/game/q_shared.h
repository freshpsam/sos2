/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Foobar; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

/* SOS2 port: Keep the native vector and collision types. */

#ifndef QUAKE_Q_SHARED_H
#define QUAKE_Q_SHARED_H

#include <math.h>
#include <stdint.h>

typedef unsigned char byte;
typedef enum {qfalse, qtrue} qboolean;
typedef float vec_t;
typedef vec_t vec2_t[2];
typedef vec_t vec3_t[3];

#define MAX_QPATH 64
#define PITCH 0
#define YAW   1
#define ROLL  2
#define DEG2RAD(a) ((a) * (3.14159265358979323846f / 180.0f))

#define DotProduct(x,y) ((x)[0]*(y)[0]+(x)[1]*(y)[1]+(x)[2]*(y)[2])
#define VectorSubtract(a,b,c) ((c)[0]=(a)[0]-(b)[0],(c)[1]=(a)[1]-(b)[1],(c)[2]=(a)[2]-(b)[2])
#define VectorAdd(a,b,c) ((c)[0]=(a)[0]+(b)[0],(c)[1]=(a)[1]+(b)[1],(c)[2]=(a)[2]+(b)[2])
#define VectorCopy(a,b) ((b)[0]=(a)[0],(b)[1]=(a)[1],(b)[2]=(a)[2])
#define VectorScale(v,s,o) ((o)[0]=(v)[0]*(s),(o)[1]=(v)[1]*(s),(o)[2]=(v)[2]*(s))
#define VectorMA(v,s,b,o) ((o)[0]=(v)[0]+(b)[0]*(s),(o)[1]=(v)[1]+(b)[1]*(s),(o)[2]=(v)[2]+(b)[2]*(s))
#define VectorClear(a) ((a)[0]=(a)[1]=(a)[2]=0)
#define VectorSet(v,x,y,z) ((v)[0]=(x),(v)[1]=(y),(v)[2]=(z))

static inline vec_t VectorLengthSquared(const vec3_t v) {
    return DotProduct(v, v);
}

static inline void CrossProduct(const vec3_t a, const vec3_t b, vec3_t cross) {
    cross[0] = a[1]*b[2] - a[2]*b[1];
    cross[1] = a[2]*b[0] - a[0]*b[2];
    cross[2] = a[0]*b[1] - a[1]*b[0];
}

vec_t VectorNormalize(vec3_t v);
vec_t VectorNormalize2(const vec3_t v, vec3_t out);
void AngleVectors(const vec3_t angles, vec3_t forward, vec3_t right, vec3_t up);

typedef struct cplane_s {
    vec3_t normal;
    float dist;
    byte type;
    byte signbits;
    byte pad[2];
} cplane_t;

void SetPlaneSignbits(cplane_t *plane);
int BoxOnPlaneSide(vec3_t mins, vec3_t maxs, cplane_t *plane);

typedef struct {
    qboolean allsolid;
    qboolean startsolid;
    float fraction;
    vec3_t endpos;
    cplane_t plane;
    int surfaceFlags;
    int contents;
} trace_t;

#endif

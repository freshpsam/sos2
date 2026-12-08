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

/* SOS2 port: Keep only the collision world and bounding-box trace state. */

#ifndef QUAKE_CM_LOCAL_H
#define QUAKE_CM_LOCAL_H

#include "cm_public.h"

#define SURFACE_CLIP_EPSILON 0.125f

typedef struct {
    cplane_t *plane;
    int children[2];
} cNode_t;

typedef struct {
    int cluster;
    int firstLeafBrush;
    int numLeafBrushes;
} cLeaf_t;

typedef struct {
    cplane_t *plane;
    int surfaceFlags;
} cbrushside_t;

typedef struct {
    int contents;
    vec3_t bounds[2];
    int numsides;
    cbrushside_t *sides;
    uint32_t checkcount;
} cbrush_t;

typedef struct {
    cNode_t *nodes;
    cLeaf_t *leafs;
    const int *leafbrushes;
    cbrush_t *brushes;
    int numClusters;
    int clusterBytes;
    const byte *visibility;
    uint32_t checkcount;
    size_t numBrushes;
} clipMap_t;

typedef struct {
    vec3_t start;
    vec3_t end;
    vec3_t size[2];
    vec3_t offsets[8];
    vec3_t extents;
    vec3_t bounds[2];
    int contents;
    trace_t trace;
} traceWork_t;

extern clipMap_t cm;

#endif

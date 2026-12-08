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

/* SOS2 port: Expose the static world collision and visibility APIs. */

#ifndef QUAKE_CM_PUBLIC_H
#define QUAKE_CM_PUBLIC_H

#include <stdbool.h>
#include <stddef.h>
#include "qfiles.h"

/* The BSP is built and embedded with the app. All SOS2 targets are little-endian. */
bool CM_LoadMap(const void *data, size_t size, dheader_t *header);
void CM_BoxTrace(trace_t *result, const vec3_t start, const vec3_t end,
                const vec3_t mins, const vec3_t maxs, int brushmask);
int CM_PointLeafnum(const vec3_t point);
int CM_LeafCluster(int leaf);
const byte *CM_ClusterPVS(int cluster);

#endif

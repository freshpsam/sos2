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

/* SOS2 port: Load the BSP collision world from memory without the engine FS,
 * inline models, area portals, or console variables. */

#include "cm_local.h"
#include <stdlib.h>
#include <string.h>

clipMap_t cm;

bool CM_LoadMap(const void *data, size_t size, dheader_t *header) {
    if (cm.nodes || size < sizeof(*header))
        return false;
    memcpy(header, data, sizeof(*header));
    if (header->ident != BSP_IDENT || header->version != BSP_VERSION)
        return false;

    for (int i = 0; i < HEADER_LUMPS; ++i) {
        lump_t lump = header->lumps[i];
        if (lump.fileofs < 0 || (lump.fileofs & 3) || lump.filelen < 0 ||
            (size_t)lump.fileofs > size || (size_t)lump.filelen > size - lump.fileofs)
            return false;
    }

    int shader_count = BSP_Count(header, LUMP_SHADERS, sizeof(dshader_t));
    int plane_count = BSP_Count(header, LUMP_PLANES, sizeof(dplane_t));
    int node_count = BSP_Count(header, LUMP_NODES, sizeof(dnode_t));
    int leaf_count = BSP_Count(header, LUMP_LEAFS, sizeof(dleaf_t));
    int side_count = BSP_Count(header, LUMP_BRUSHSIDES, sizeof(dbrushside_t));
    int brush_count = BSP_Count(header, LUMP_BRUSHES, sizeof(dbrush_t));
    int leaf_brush_count = BSP_Count(header, LUMP_LEAFBRUSHES, sizeof(int));
    if (!shader_count || !plane_count || !node_count || !leaf_count || !side_count ||
        !brush_count || !leaf_brush_count || header->lumps[LUMP_MODELS].filelen != (int)sizeof(dmodel_t))
        return false;

    const dshader_t *map_shaders = BSP_Lump(data, header, LUMP_SHADERS);
    const dplane_t *map_planes = BSP_Lump(data, header, LUMP_PLANES);
    const dnode_t *map_nodes = BSP_Lump(data, header, LUMP_NODES);
    const dleaf_t *map_leafs = BSP_Lump(data, header, LUMP_LEAFS);
    const dbrushside_t *map_sides = BSP_Lump(data, header, LUMP_BRUSHSIDES);
    const dbrush_t *map_brushes = BSP_Lump(data, header, LUMP_BRUSHES);
    const int *leaf_brushes = BSP_Lump(data, header, LUMP_LEAFBRUSHES);
    int clusters = 0, cluster_bytes = 0;
    const byte *visibility = NULL;
    int vis_bytes = header->lumps[LUMP_VISIBILITY].filelen;
    if (vis_bytes) {
        const int *vis = BSP_Lump(data, header, LUMP_VISIBILITY);
        if (vis_bytes < 8)
            return false;
        clusters = vis[0];
        cluster_bytes = vis[1];
        if (clusters <= 0 || cluster_bytes <= 0 || (clusters - 1) / 8 >= cluster_bytes ||
            clusters > (vis_bytes - 8) / cluster_bytes)
            return false;
        visibility = (const byte *)(vis + 2);
    }

    cplane_t *planes = calloc(plane_count, sizeof(*planes));
    cNode_t *nodes = calloc(node_count, sizeof(*nodes));
    cLeaf_t *leafs = calloc(leaf_count, sizeof(*leafs));
    cbrushside_t *sides = calloc(side_count, sizeof(*sides));
    cbrush_t *brushes = calloc(brush_count, sizeof(*brushes));
    if (!planes || !nodes || !leafs || !sides || !brushes)
        goto invalid;

    for (int i = 0; i < plane_count; ++i) {
        const dplane_t *in = &map_planes[i];
        cplane_t *out = &planes[i];
        VectorCopy(in->normal, out->normal);
        out->dist = in->dist;
        out->type = 3;
        for (int axis = 0; axis < 3; ++axis)
            if (in->normal[axis] == 1.0f)
                out->type = axis;
        SetPlaneSignbits(out);
    }

    for (int i = 0; i < node_count; ++i) {
        const dnode_t *in = &map_nodes[i];
        if (in->planeNum < 0 || in->planeNum >= plane_count)
            goto invalid;
        nodes[i].plane = &planes[in->planeNum];
        for (int side = 0; side < 2; ++side) {
            int child = in->children[side];
            if (child < -leaf_count || child >= node_count || (child >= 0 && child <= i))
                goto invalid;
            nodes[i].children[side] = child;
        }
    }

    for (int i = 0; i < leaf_count; ++i) {
        const dleaf_t *in = &map_leafs[i];
        if ((visibility && (in->cluster < -1 || in->cluster >= clusters)) ||
            !BSP_Range(in->firstLeafBrush, in->numLeafBrushes, leaf_brush_count))
            goto invalid;
        leafs[i] = (cLeaf_t){in->cluster, in->firstLeafBrush, in->numLeafBrushes};
    }
    for (int i = 0; i < leaf_brush_count; ++i)
        if (leaf_brushes[i] < 0 || leaf_brushes[i] >= brush_count)
            goto invalid;

    for (int i = 0; i < side_count; ++i) {
        const dbrushside_t *in = &map_sides[i];
        if (in->planeNum < 0 || in->planeNum >= plane_count ||
            in->shaderNum < 0 || in->shaderNum >= shader_count)
            goto invalid;
        sides[i] = (cbrushside_t){&planes[in->planeNum], map_shaders[in->shaderNum].surfaceFlags};
    }
    for (int i = 0; i < brush_count; ++i) {
        const dbrush_t *in = &map_brushes[i];
        cbrush_t *out = &brushes[i];
        if (in->shaderNum < 0 || in->shaderNum >= shader_count || in->numSides < 6 ||
            !BSP_Range(in->firstSide, in->numSides, side_count))
            goto invalid;
        out->contents = map_shaders[in->shaderNum].contentFlags;
        out->numsides = in->numSides;
        out->sides = &sides[in->firstSide];
        /* BSP brush bevels begin with the six axial sides, as in CM_BoundBrush. */
        for (int axis = 0; axis < 3; ++axis) {
            out->bounds[0][axis] = -out->sides[axis * 2].plane->dist;
            out->bounds[1][axis] = out->sides[axis * 2 + 1].plane->dist;
        }
    }

    cm = (clipMap_t){.nodes = nodes, .leafs = leafs, .leafbrushes = leaf_brushes,
        .brushes = brushes, .numClusters = clusters, .clusterBytes = cluster_bytes,
        .visibility = visibility, .numBrushes = brush_count};
    return true;

invalid:
    free(planes);
    free(nodes);
    free(leafs);
    free(sides);
    free(brushes);
    return false;
}

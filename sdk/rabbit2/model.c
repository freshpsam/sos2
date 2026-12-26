/* Models out of .glb files (glTF 2.0, https://registry.khronos.org/glTF/),
 * their clips and poses. */
#include "model.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Matrices and vectors ---- */

const float r2_identity[16] = {[0] = 1.0f, [5] = 1.0f, [10] = 1.0f, [15] = 1.0f};

void r2_mat4_apply(float out[4], const float m[16], const float v[4]) {
    for (int row = 0; row < 4; row++)
        out[row] = m[row] * v[0] + m[4 + row] * v[1] + m[8 + row] * v[2] + m[12 + row] * v[3];
}

void r2_mat4_mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int column = 0; column < 16; column += 4) r2_mat4_apply(r + column, a, b + column);
    memcpy(out, r, sizeof(r));
}

void r2_mat4_from_trs(float out[16], const r2_trs *trs) {
    const float x = trs->r[0], y = trs->r[1], z = trs->r[2], w = trs->r[3];
    const float rot[3][3] = {
        {1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y + w * z), 2.0f * (x * z - w * y)},
        {2.0f * (x * y - w * z), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z + w * x)},
        {2.0f * (x * z + w * y), 2.0f * (y * z - w * x), 1.0f - 2.0f * (x * x + y * y)},
    };
    memcpy(out, r2_identity, sizeof(r2_identity));
    for (int i = 0; i < 3; i++) {
        for (int row = 0; row < 3; row++) out[i * 4 + row] = rot[i][row] * trs->s[i];
        out[12 + i] = trs->t[i];
    }
}

static float length(const float *v, int size) {
    float sum = 0.0f;
    for (int i = 0; i < size; i++) sum += v[i] * v[i];
    return sqrtf(sum);
}

/* A rotation of length 1, or none for one without length. */
static void turn(float q[4]) {
    if (!r2_quat_unit(q)) memcpy(q, r2_identity + 12, 4 * sizeof(float));
}

void r2_mat4_to_trs(r2_trs *out, const float m[16]) {
    float rot[3][3], *q = out->r;
    float volume = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[4] * (m[1] * m[10] - m[2] * m[9]) +
                   m[8] * (m[1] * m[6] - m[2] * m[5]);
    for (int i = 0; i < 3; i++) {
        float size = length(m + i * 4, 3);
        if (i == 2 && volume < 0.0f) size = -size; /* mirrored */
        for (int row = 0; row < 3; row++) {
            rot[row][i] = fabsf(size) > 1e-8f ? m[i * 4 + row] / size : row == i ? 1.0f : 0.0f;
        }
        out->s[i] = size;
        out->t[i] = m[12 + i];
    }
    /* The quaternion from its largest part, w or that of a row. */
    float trace = rot[0][0] + rot[1][1] + rot[2][2];
    if (trace > 0.0f) {
        float k = sqrtf(trace + 1.0f) * 2.0f;
        for (int i = 0; i < 3; i++) {
            int j = (i + 1) % 3, l = (i + 2) % 3;
            q[i] = (rot[l][j] - rot[j][l]) / k;
        }
        q[3] = 0.25f * k;
    } else {
        int i = rot[0][0] > rot[1][1] && rot[0][0] > rot[2][2] ? 0 : rot[1][1] > rot[2][2] ? 1 : 2;
        int j = (i + 1) % 3, l = (i + 2) % 3;
        float k = 1.0f + rot[i][i];
        for (int other = 0; other < 3; other++) k -= other == i ? 0.0f : rot[other][other];
        k = sqrtf(k) * 2.0f;
        q[i] = 0.25f * k;
        q[j] = (rot[j][i] + rot[i][j]) / k;
        q[l] = (rot[l][i] + rot[i][l]) / k;
        q[3] = (rot[l][j] - rot[j][l]) / k;
    }
    turn(q);
}

void r2_cross(float out[3], const float a[3], const float b[3]) {
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3, k = (i + 2) % 3;
        out[i] = a[j] * b[k] - a[k] * b[j];
    }
}

bool r2_unit(float *v, int size) {
    float len = length(v, size);
    if (!(len > 1e-8f)) return false;
    for (int i = 0; i < size; i++) v[i] /= len;
    return true;
}

void r2_bounds_add(r2_bounds *b, const float p[3]) {
    for (int i = 0; i < 3; i++) {
        if (p[i] < b->min[i]) b->min[i] = p[i];
        if (p[i] > b->max[i]) b->max[i] = p[i];
    }
}

/* ---- The file ---- */

typedef struct {
    r2_vm *vm;
    r2_model *m;
    const char *path;
    const r2_map *root;
    const uint8_t *bin;
    size_t bin_len;
    bool failed; /* out of memory */
} glb_t;

static void *make(glb_t *g, size_t count, size_t size) {
    void *array = calloc(count ? count : 1, size);
    if (!array) g->failed = true;
    return array;
}

/* An array with an item for each of the list. */
static void *make_all(glb_t *g, const r2_list *list, size_t size, uint32_t *count) {
    void *array = list && list->len ? make(g, list->len, size) : NULL;
    *count = array ? list->len : 0;
    return array;
}

static uint32_t le32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* A field of the file's JSON, NULL if there is none of this type. */
static const void *get(const r2_map *m, const char *name, uint32_t type) {
    r2_val v;
    return m && r2_map_get_cstr(m, name, &v) && v.type == type ? v.obj : NULL;
}

static const r2_map *item(const r2_list *list, int32_t i) {
    bool found = list && i >= 0 && (uint32_t)i < list->len && list->items[i].type == R2_MAP;
    return found ? (const r2_map *)list->items[i].obj : NULL;
}

static bool is_true(const r2_map *m, const char *name) {
    r2_val v;
    return m && r2_map_get_cstr(m, name, &v) && v.type == R2_BOOL && v.i;
}

static float number(r2_val v) {
    return v.type == R2_FLOAT ? v.f : v.type == R2_INT ? (float)v.i : 0.0f;
}

static int32_t whole(const r2_map *m, const char *name, int32_t otherwise) {
    r2_val v;
    if (!m || !r2_map_get_cstr(m, name, &v)) return otherwise;
    return v.type == R2_INT ? v.i : v.type == R2_FLOAT ? (int32_t)v.f : otherwise;
}

/* The place of an item in an array of this size, or -1. */
static int32_t place(const r2_map *m, const char *name, uint32_t count) {
    int32_t i = whole(m, name, -1);
    return i >= 0 && (uint32_t)i < count ? i : -1;
}

static bool numbers(const r2_map *m, const char *name, float *out, uint32_t count) {
    const r2_list *list = (const r2_list *)get(m, name, R2_LIST);
    if (!list || list->len < count) return false;
    for (uint32_t i = 0; i < count; i++) out[i] = number(list->items[i]);
    return true;
}

/* The part of the file's data that a buffer view names. */
static const uint8_t *view_of(const glb_t *g, const r2_map *view, size_t *len) {
    int32_t at = whole(view, "byteOffset", 0), size = whole(view, "byteLength", 0);
    if (at < 0 || size <= 0 || (size_t)at > g->bin_len || (size_t)size > g->bin_len - (size_t)at)
        return NULL;
    *len = (size_t)size;
    return g->bin + at;
}

static const r2_map *root_item(const glb_t *g, const char *list, int32_t i) {
    return item((const r2_list *)get(g->root, list, R2_LIST), i);
}

/* Elements of the file's data, one to 16 numbers each. */
typedef struct {
    const uint8_t *at;
    uint32_t count, stride, size, type;
    bool normalized;
} accessor_t;

static bool accessor(const glb_t *g, const r2_map *from, const char *name, int parts,
                     accessor_t *out) {
    static const char *const shapes[] = {
        [1] = "SCALAR", [2] = "VEC2", [3] = "VEC3", [4] = "VEC4", [16] = "MAT4",
    };
    static const uint8_t sizes[] = {1, 1, 2, 2, 0, 4, 4}; /* GL_BYTE to GL_FLOAT */
    const r2_map *a = root_item(g, "accessors", whole(from, name, -1));
    const r2_map *view = root_item(g, "bufferViews", whole(a, "bufferView", -1));
    const r2_str *shape = (const r2_str *)get(a, "type", R2_STR);
    uint32_t type = (uint32_t)whole(a, "componentType", 0) - 5120;
    int32_t count = whole(a, "count", 0), at = whole(a, "byteOffset", 0);
    int32_t stride = whole(view, "byteStride", 0);
    size_t len = 0;
    const uint8_t *data = view_of(g, view, &len);
    if (!data || !shape || strcmp(shape->data, shapes[parts]) != 0 || type > 6 || !sizes[type] ||
        count <= 0 || count > 1000000 || at < 0)
        return false;
    uint32_t element = (uint32_t)parts * sizes[type];
    if (stride <= 0) stride = (int32_t)element;
    uint64_t end = (uint64_t)at + (uint64_t)(count - 1) * (uint32_t)stride + element;
    if ((uint32_t)stride < element || end > len) return false;
    *out = (accessor_t){
        .at = data + at, .count = (uint32_t)count, .stride = (uint32_t)stride, .size = sizes[type],
        .type = type, .normalized = is_true(a, "normalized"),
    };
    return true;
}

/* A number as its bits, and as what they mean. */
static uint32_t bits(const accessor_t *a, uint32_t i, uint32_t part) {
    uint32_t v = 0;
    memcpy(&v, a->at + (size_t)i * a->stride + part * a->size, a->size);
    return v;
}

static float value(const accessor_t *a, uint32_t i, uint32_t part) {
    static const float most[] = {127.0f, 255.0f, 32767.0f, 65535.0f};
    uint32_t v = bits(a, i, part);
    float f;
    switch (a->type) {
        case 0: f = (float)(int8_t)v; break;
        case 2: f = (float)(int16_t)v; break;
        case 6: memcpy(&f, &v, sizeof(f)); return f;
        default: f = (float)v;
    }
    if (!a->normalized || a->type > 3) return f;
    f /= most[a->type];
    return f < -1.0f ? -1.0f : f;
}

static void values(const accessor_t *a, uint32_t i, float *out, uint32_t count) {
    for (uint32_t part = 0; part < count; part++) out[part] = value(a, i, part);
}

/* ---- Its parts ---- */

static void read_images(glb_t *g) {
    const r2_list *images = (const r2_list *)get(g->root, "images", R2_LIST);
    const char *slash = strrchr(g->path, '/');
    g->m->images = (r2_image *)make_all(g, images, sizeof(r2_image), &g->m->image_count);
    for (uint32_t i = 0; i < g->m->image_count; i++) {
        const r2_map *from = item(images, (int32_t)i);
        const r2_map *view = root_item(g, "bufferViews", whole(from, "bufferView", -1));
        const r2_str *uri = (const r2_str *)get(from, "uri", R2_STR);
        r2_image *im = &g->m->images[i];
        const uint8_t *data = NULL;
        uint8_t *own = NULL;
        size_t len;
        if (view) {
            data = view_of(g, view, &len);
        } else if (uri && uri->len && strncmp(uri->data, "data:", 5) != 0) {
            char name[256]; /* of a file beside the model */
            int folder = slash && uri->data[0] != '/' ? (int)(slash - g->path) + 1 : 0;
            int n = snprintf(name, sizeof(name), "%.*s%s", folder, g->path, uri->data);
            if (n < (int)sizeof(name)) data = r2_read_asset(g->vm, name, &len, &own);
        }
        if (data) im->rgba = r2_decode_image_mem(data, len, &im->w, &im->h);
        free(own);
    }
}

static void read_materials(glb_t *g) {
    const r2_list *materials = (const r2_list *)get(g->root, "materials", R2_LIST);
    g->m->materials =
        (r2_material *)make_all(g, materials, sizeof(r2_material), &g->m->material_count);
    for (uint32_t i = 0; i < g->m->material_count; i++) {
        const r2_map *from = item(materials, (int32_t)i);
        const r2_map *look = (const r2_map *)get(from, "pbrMetallicRoughness", R2_MAP);
        const r2_map *texture = (const r2_map *)get(look, "baseColorTexture", R2_MAP);
        const r2_map *source = root_item(g, "textures", whole(texture, "index", -1));
        r2_material *mat = &g->m->materials[i];
        *mat = (r2_material){
            .color = {1.0f, 1.0f, 1.0f, 1.0f},
            .image = place(source, "source", g->m->image_count),
            .double_sided = is_true(from, "doubleSided"),
        };
        numbers(look, "baseColorFactor", mat->color, 4);
    }
}

/* The directions the triangles face, for a file that has none. */
static void add_normals(r2_prim *p) {
    for (uint32_t i = 0; i + 2 < p->index_count; i += 3) {
        r2_vertex *v[3];
        float a[3], b[3], n[3];
        for (int k = 0; k < 3; k++) v[k] = &p->verts[p->indices[i + k]];
        for (int k = 0; k < 3; k++) {
            a[k] = v[1]->pos[k] - v[0]->pos[k];
            b[k] = v[2]->pos[k] - v[0]->pos[k];
        }
        r2_cross(n, a, b);
        for (int k = 0; k < 9; k++) v[k / 3]->norm[k % 3] += n[k % 3];
    }
    for (uint32_t i = 0; i < p->vert_count; i++) {
        float *n = p->verts[i].norm;
        if (!r2_unit(n, 3)) memcpy(n, r2_identity + 4, 3 * sizeof(float)); /* up */
    }
}

static bool read_prim(glb_t *g, const r2_map *from, r2_prim *p) {
    const r2_map *names = (const r2_map *)get(from, "attributes", R2_MAP);
    accessor_t pos, norm, uv, color, joints, weights, index;
    if (whole(from, "mode", 4) != 4) return false; /* no triangles */
    if (!accessor(g, names, "POSITION", 3, &pos)) return false;
    bool has_norm = accessor(g, names, "NORMAL", 3, &norm) && norm.count == pos.count;
    bool has_uv = accessor(g, names, "TEXCOORD_0", 2, &uv) && uv.count == pos.count;
    int colors = accessor(g, names, "COLOR_0", 4, &color) ? 4 :
                 accessor(g, names, "COLOR_0", 3, &color) ? 3 : 0;
    if (colors && color.count != pos.count) colors = 0;
    bool indexed = accessor(g, from, "indices", 1, &index);
    bool skinned = accessor(g, names, "JOINTS_0", 4, &joints) && joints.count == pos.count &&
                   accessor(g, names, "WEIGHTS_0", 4, &weights) && weights.count == pos.count;
    *p = (r2_prim){
        .vert_count = pos.count, .index_count = indexed ? index.count : pos.count,
        .verts = (r2_vertex *)make(g, pos.count, sizeof(r2_vertex)),
        .material = place(from, "material", g->m->material_count),
        .skinned = skinned, .bounds = R2_NO_BOUNDS,
    };
    p->indices = (uint32_t *)make(g, p->index_count, sizeof(uint32_t));
    if (!p->verts || !p->indices) return false;

    for (uint32_t i = 0; i < p->vert_count; i++) {
        r2_vertex *v = &p->verts[i];
        *v = (r2_vertex){.color = {1.0f, 1.0f, 1.0f, 1.0f}, .weights = {1.0f}};
        values(&pos, i, v->pos, 3);
        r2_bounds_add(&p->bounds, v->pos);
        if (has_norm) values(&norm, i, v->norm, 3);
        if (has_uv) values(&uv, i, v->uv, 2);
        values(&color, i, v->color, (uint32_t)colors);
        if (!skinned) continue;
        float w[4], sum = 0.0f;
        values(&weights, i, w, 4);
        for (int k = 0; k < 4; k++) sum += w[k] = w[k] > 0.0f ? w[k] : 0.0f;
        for (uint32_t k = 0; k < 4 && sum > 1e-6f; k++) {
            uint32_t joint = bits(&joints, i, k);
            v->weights[k] = w[k] / sum;
            v->joints[k] = w[k] > 0.0f && joint <= UINT16_MAX ? (uint16_t)joint : 0;
        }
    }
    for (uint32_t i = 0; i < p->index_count; i++) {
        p->indices[i] = indexed ? bits(&index, i, 0) : i;
        if (p->indices[i] >= p->vert_count) return false;
    }
    if (!has_norm) add_normals(p);
    return true;
}

static void free_prim(r2_prim *p) {
    free(p->verts);
    free(p->indices);
}

static void read_meshes(glb_t *g) {
    const r2_list *meshes = (const r2_list *)get(g->root, "meshes", R2_LIST);
    g->m->meshes = (r2_mesh *)make_all(g, meshes, sizeof(r2_mesh), &g->m->mesh_count);
    for (uint32_t i = 0; i < g->m->mesh_count; i++) {
        const r2_list *prims =
            (const r2_list *)get(item(meshes, (int32_t)i), "primitives", R2_LIST);
        r2_mesh *mesh = &g->m->meshes[i];
        uint32_t count;
        mesh->prims = (r2_prim *)make_all(g, prims, sizeof(r2_prim), &count);
        for (uint32_t k = 0; k < count; k++) {
            r2_prim p = {0};
            if (read_prim(g, item(prims, (int32_t)k), &p)) mesh->prims[mesh->prim_count++] = p;
            else free_prim(&p);
        }
    }
}

static void read_skins(glb_t *g) {
    const r2_list *skins = (const r2_list *)get(g->root, "skins", R2_LIST);
    const r2_list *nodes = (const r2_list *)get(g->root, "nodes", R2_LIST);
    g->m->skins = (r2_skin *)make_all(g, skins, sizeof(r2_skin), &g->m->skin_count);
    for (uint32_t i = 0; i < g->m->skin_count; i++) {
        const r2_map *from = item(skins, (int32_t)i);
        const r2_list *joints = (const r2_list *)get(from, "joints", R2_LIST);
        r2_skin *skin = &g->m->skins[i];
        accessor_t inverse;
        if (!joints || joints->len > 4096) continue;
        bool has_inverse = accessor(g, from, "inverseBindMatrices", 16, &inverse);
        skin->joints = (r2_joint *)make_all(g, joints, sizeof(r2_joint), &skin->count);
        for (uint32_t j = 0; j < skin->count; j++) {
            r2_joint *joint = &skin->joints[j];
            joint->node = (int32_t)number(joints->items[j]);
            if (joint->node < 0 || !nodes || (uint32_t)joint->node >= nodes->len) joint->node = -1;
            memcpy(joint->inverse, r2_identity, sizeof(r2_identity));
            if (has_inverse && j < inverse.count) values(&inverse, j, joint->inverse, 16);
        }
    }
}

/* Parents before their children. What hangs in a circle gets no parent. */
static void order_nodes(glb_t *g) {
    r2_model *m = g->m;
    m->order = (uint32_t *)make(g, m->node_count, sizeof(uint32_t));
    bool *done = (bool *)make(g, m->node_count, sizeof(bool));
    for (uint32_t count = 0; done && m->order && count < m->node_count;) {
        uint32_t before = count;
        for (uint32_t i = 0; i < m->node_count; i++) {
            int32_t parent = m->nodes[i].parent;
            if (done[i] || (parent >= 0 && !done[parent])) continue;
            done[i] = true;
            m->order[count++] = i;
        }
        for (uint32_t i = 0; count == before && i < m->node_count; i++) {
            if (!done[i]) m->nodes[i].parent = -1;
        }
    }
    free(done);
}

static void read_nodes(glb_t *g) {
    const r2_list *nodes = (const r2_list *)get(g->root, "nodes", R2_LIST);
    bool any = nodes && nodes->len;
    r2_model *m = g->m;
    m->nodes = (r2_node *)make_all(g, nodes, sizeof(r2_node), &m->node_count);
    if (!any) { /* a file without nodes shows every mesh as it is */
        m->nodes = (r2_node *)make(g, m->mesh_count, sizeof(r2_node));
        m->node_count = m->nodes ? m->mesh_count : 0;
    }
    for (uint32_t i = 0; i < m->node_count; i++) {
        m->nodes[i] = (r2_node){.parent = -1, .mesh = -1, .skin = -1,
                                .local = {.r[3] = 1.0f, .s = {1.0f, 1.0f, 1.0f}}};
    }
    for (uint32_t i = 0; i < m->node_count; i++) {
        const r2_map *from = item(nodes, (int32_t)i);
        const r2_str *name = (const r2_str *)get(from, "name", R2_STR);
        const r2_list *children = (const r2_list *)get(from, "children", R2_LIST);
        r2_node *node = &m->nodes[i];
        if (name) node->name = strdup(name->data);
        node->mesh = any ? place(from, "mesh", m->mesh_count) : (int32_t)i;
        node->skin = place(from, "skin", m->skin_count);
        if (node->skin >= 0 && !m->skins[node->skin].count) node->skin = -1;
        if (numbers(from, "matrix", node->matrix, 16)) {
            r2_mat4_to_trs(&node->local, node->matrix);
        } else {
            numbers(from, "translation", node->local.t, 3);
            numbers(from, "scale", node->local.s, 3);
            if (numbers(from, "rotation", node->local.r, 4)) turn(node->local.r);
            r2_mat4_from_trs(node->matrix, &node->local);
        }
        for (uint32_t k = 0; children && k < children->len; k++) {
            int32_t child = (int32_t)number(children->items[k]);
            if (child < 0 || (uint32_t)child >= m->node_count || child == (int32_t)i) continue;
            m->nodes[child].parent = (int32_t)i;
        }
    }
    order_nodes(g);
}

static bool read_channel(glb_t *g, const r2_map *from, const r2_list *samplers, r2_channel *ch,
                         float *duration) {
    static const struct {
        const char *name;
        uint32_t at, size;
    } paths[] = {
        {"translation", offsetof(r2_trs, t), 3}, {"rotation", offsetof(r2_trs, r), 4},
        {"scale", offsetof(r2_trs, s), 3},
    };
    const r2_map *target = (const r2_map *)get(from, "target", R2_MAP);
    const r2_map *sampler = item(samplers, whole(from, "sampler", -1));
    const r2_str *path = (const r2_str *)get(target, "path", R2_STR);
    const r2_str *way = (const r2_str *)get(sampler, "interpolation", R2_STR);
    int32_t node = place(target, "node", g->m->node_count);
    accessor_t in, out;
    unsigned p = 0;
    while (path && p < 3 && strcmp(path->data, paths[p].name) != 0) p++;
    if (!path || p == 3 || node < 0 || !accessor(g, sampler, "input", 1, &in) ||
        !accessor(g, sampler, "output", (int)paths[p].size, &out))
        return false;
    bool step = way && strcmp(way->data, "STEP") == 0;
    bool cubic = way && strcmp(way->data, "CUBICSPLINE") == 0;
    uint32_t count = cubic ? in.count * 3 : in.count;
    if (count > out.count) return false;
    *ch = (r2_channel){
        .node = (uint32_t)node, .at = paths[p].at, .size = paths[p].size, .count = in.count,
        .way = step ? R2_STEP : cubic ? R2_CUBIC : R2_LINEAR,
    };
    ch->times = (float *)make(g, in.count, sizeof(float));
    ch->values = (float *)make(g, count, ch->size * sizeof(float));
    for (uint32_t i = 0; ch->times && i < in.count; i++) {
        ch->times[i] = value(&in, i, 0);
        if (ch->times[i] > *duration) *duration = ch->times[i];
    }
    for (uint32_t i = 0; ch->values && i < count; i++) {
        values(&out, i, ch->values + (size_t)i * ch->size, ch->size);
    }
    return true;
}

static void read_clips(glb_t *g) {
    const r2_list *clips = (const r2_list *)get(g->root, "animations", R2_LIST);
    g->m->clips = (r2_clip *)make_all(g, clips, sizeof(r2_clip), &g->m->clip_count);
    for (uint32_t i = 0; i < g->m->clip_count; i++) {
        const r2_map *from = item(clips, (int32_t)i);
        const r2_str *name = (const r2_str *)get(from, "name", R2_STR);
        const r2_list *channels = (const r2_list *)get(from, "channels", R2_LIST);
        const r2_list *samplers = (const r2_list *)get(from, "samplers", R2_LIST);
        r2_clip *clip = &g->m->clips[i];
        char numbered[32];
        uint32_t count;
        snprintf(numbered, sizeof(numbered), "anim_%u", (unsigned)i);
        if (from) clip->name = strdup(name && name->len ? name->data : numbered);
        clip->channels = (r2_channel *)make_all(g, channels, sizeof(r2_channel), &count);
        for (uint32_t k = 0; k < count; k++) {
            r2_channel *ch = &clip->channels[clip->channel_count];
            if (read_channel(g, item(channels, (int32_t)k), samplers, ch, &clip->duration))
                clip->channel_count++;
        }
    }
}

/* Where a vertex's joints put it. */
static void skin_vertex(float out[3], const r2_vertex *v, const r2_rows *rows, uint32_t joints) {
    memset(out, 0, 3 * sizeof(float));
    for (int k = 0; k < 4; k++) {
        const float *row = rows[v->joints[k] < joints ? v->joints[k] : 0];
        for (int i = 0; i < 3 && v->weights[k] > 0.0f; i++, row += 4) {
            out[i] += v->weights[k] *
                      (row[0] * v->pos[0] + row[1] * v->pos[1] + row[2] * v->pos[2] + row[3]);
        }
    }
}

/* What the model takes in without a clip. */
static void find_bounds(glb_t *g) {
    r2_model *m = g->m;
    r2_pose *pose = r2_model_pose(m, -1, 0.0f, -1, 0.0f, 0.0f);
    m->bounds = R2_NO_BOUNDS;
    for (uint32_t i = 0; pose && i < m->node_count; i++) {
        const r2_node *node = &m->nodes[i];
        const r2_skin *skin = node->skin >= 0 ? &m->skins[node->skin] : NULL;
        const r2_mesh *mesh = node->mesh >= 0 ? &m->meshes[node->mesh] : NULL;
        r2_rows *rows = skin && mesh ? r2_skin_rows(skin, pose) : NULL;
        for (uint32_t n = 0; mesh && n < mesh->prim_count; n++) {
            const r2_prim *p = &mesh->prims[n];
            bool skinned = rows && p->skinned;
            for (uint32_t k = 0; skinned && k < p->vert_count; k++) {
                float at[3];
                skin_vertex(at, &p->verts[k], rows, skin->count);
                r2_bounds_add(&m->bounds, at);
            }
            for (int corner = 0; !skinned && corner < 8; corner++) {
                float at[4] = {1.0f, 1.0f, 1.0f, 1.0f}, moved[4];
                for (int k = 0; k < 3; k++) {
                    at[k] = corner >> k & 1 ? p->bounds.max[k] : p->bounds.min[k];
                }
                r2_mat4_apply(moved, skin ? r2_identity : pose[i].world, at);
                r2_bounds_add(&m->bounds, moved);
            }
        }
        free(rows);
    }
    free(pose);
    if (m->bounds.min[0] > m->bounds.max[0]) m->bounds = (r2_bounds){0};
}

/* ---- Meshes for skins ---- */

/* One of the parts a mesh is cut into, for the shader's room for joints. */
typedef struct {
    uint32_t count;
    uint16_t bones[R2_MAX_BONES];
    uint8_t local[4096]; /* a joint's place in bones, or 0xFF */
} part_t;

/* Take a triangle's joints in too, if there is room for them. */
static bool part_takes(part_t *part, const r2_prim *p, const uint32_t *triangle) {
    uint32_t before = part->count;
    for (int i = 0; i < 12; i++) {
        const r2_vertex *v = &p->verts[triangle[i / 4]];
        uint16_t joint = v->joints[i % 4];
        if (v->weights[i % 4] <= 0.0f || part->local[joint] != 0xFF) continue;
        if (part->count == R2_MAX_BONES) {
            while (part->count > before) part->local[part->bones[--part->count]] = 0xFF;
            return false;
        }
        part->local[joint] = (uint8_t)part->count;
        part->bones[part->count++] = joint;
    }
    return true;
}

static void add_prim(glb_t *g, r2_mesh *mesh, r2_prim p) {
    r2_prim *more = (r2_prim *)realloc(mesh->prims, (mesh->prim_count + 1) * sizeof(p));
    if (!more || !p.verts || !p.indices) {
        g->failed = true;
        free_prim(&p);
        return;
    }
    mesh->prims = more;
    mesh->prims[mesh->prim_count++] = p;
}

/* A part of p of its own: this part's triangles, with the vertices they use. */
static r2_prim take_part(glb_t *g, const r2_prim *p, const part_t *part, const uint32_t *part_of,
                         uint32_t which) {
    r2_prim out = *p;
    /* Each vertex's new place and 1, or 0. */
    uint32_t *moved = (uint32_t *)make(g, p->vert_count, sizeof(uint32_t));
    out.verts = (r2_vertex *)make(g, p->vert_count, sizeof(r2_vertex));
    out.indices = (uint32_t *)make(g, p->index_count, sizeof(uint32_t));
    out.vert_count = out.index_count = 0;
    out.bone_count = part->count;
    memcpy(out.bones, part->bones, sizeof(out.bones));
    for (uint32_t i = 0; !g->failed && i < p->index_count / 3 * 3; i++) {
        uint32_t from = p->indices[i];
        if (part_of[i / 3] != which) continue;
        if (!moved[from]) {
            r2_vertex *v = &out.verts[out.vert_count];
            *v = p->verts[from];
            for (int k = 0; k < 4; k++) {
                v->joints[k] = v->weights[k] > 0.0f ? part->local[v->joints[k]] : 0;
            }
            moved[from] = ++out.vert_count;
        }
        out.indices[out.index_count++] = moved[from] - 1;
    }
    free(moved);
    return out;
}

static void cut_prim(glb_t *g, r2_mesh *mesh, const r2_prim *p) {
    part_t *parts = NULL;
    uint32_t count = 0;
    /* Each triangle's. */
    uint32_t *part_of = (uint32_t *)make(g, p->index_count / 3, sizeof(uint32_t));
    for (uint32_t i = 0; part_of && i < p->index_count / 3; i++) {
        uint32_t which = 0;
        while (which < count && !part_takes(&parts[which], p, &p->indices[i * 3])) which++;
        if (which == count) {
            part_t *more = (part_t *)realloc(parts, (count + 1) * sizeof(part_t));
            if (!more) {
                g->failed = true;
                break;
            }
            parts = more;
            memset(&parts[count], 0xFF, sizeof(part_t));
            parts[count].count = 0;
            part_takes(&parts[count++], p, &p->indices[i * 3]);
        }
        part_of[i] = which;
    }
    for (uint32_t i = 0; !g->failed && i < count; i++) {
        add_prim(g, mesh, take_part(g, p, &parts[i], part_of, i));
    }
    free(part_of);
    free(parts);
}

static void *copy(glb_t *g, const void *from, size_t count, size_t size) {
    void *to = make(g, count, size);
    if (to) memcpy(to, from, count * size);
    return to;
}

/* A mesh has one skin, whose joints its vertices name, no more than the
 * shader has room for: a copy for each other one, cut into parts. */
static void fit_skins(glb_t *g) {
    r2_model *m = g->m;
    for (uint32_t i = 0; !g->failed && i < m->node_count; i++) {
        r2_node *node = &m->nodes[i];
        r2_mesh *mesh = node->mesh >= 0 ? &m->meshes[node->mesh] : NULL;
        if (!mesh || (mesh->shown && mesh->skin == node->skin)) continue;
        if (mesh->shown) {
            r2_mesh *more = (r2_mesh *)realloc(m->meshes, (m->mesh_count + 1) * sizeof(*more));
            if (!more) {
                g->failed = true;
                return;
            }
            const r2_mesh *from = &more[node->mesh];
            m->meshes = more;
            node->mesh = (int32_t)m->mesh_count;
            mesh = &more[m->mesh_count++];
            *mesh = (r2_mesh){0};
            for (uint32_t k = 0; !g->failed && k < from->prim_count; k++) {
                r2_prim p = from->prims[k];
                p.verts = (r2_vertex *)copy(g, p.verts, p.vert_count, sizeof(*p.verts));
                p.indices = (uint32_t *)copy(g, p.indices, p.index_count, sizeof(*p.indices));
                add_prim(g, mesh, p);
            }
        }
        mesh->shown = true;
        mesh->skin = node->skin;
    }
    for (uint32_t i = 0; !g->failed && i < m->mesh_count; i++) {
        r2_mesh *mesh = &m->meshes[i], old = *mesh;
        uint32_t joints = mesh->shown && mesh->skin >= 0 ? m->skins[mesh->skin].count : 0;
        for (uint32_t k = 0; joints && k < mesh->prim_count; k++) {
            r2_prim *p = &mesh->prims[k];
            for (uint32_t j = 0; j < p->vert_count * 4; j++) {
                uint16_t *joint = &p->verts[j / 4].joints[j % 4];
                if (*joint >= joints) *joint = 0;
            }
        }
        if (joints <= R2_MAX_BONES) continue;
        mesh->prims = NULL;
        mesh->prim_count = 0;
        for (uint32_t k = 0; k < old.prim_count; k++) {
            if (!old.prims[k].skinned) {
                add_prim(g, mesh, old.prims[k]);
                continue;
            }
            cut_prim(g, mesh, &old.prims[k]);
            free_prim(&old.prims[k]);
        }
        free(old.prims);
    }
}

/* ---- A model ---- */

bool r2_model_load(r2_vm *vm, const char *path, r2_model *m) {
    glb_t g = {.vm = vm, .m = m, .path = path};
    size_t len = 0, json_len = 0;
    uint8_t *own;
    const uint8_t *file = r2_read_asset(vm, path, &len, &own), *json = NULL;
    r2_val root = R2_VNIL();
    if (len >= 20 && le32(file) == 0x46546C67 && le32(file + 4) == 2) {
        for (size_t at = 12; at + 8 <= len;) {
            uint32_t size = le32(file + at), type = le32(file + at + 4);
            at += 8;
            if (size > len - at) break;
            if (type == 0x4E4F534A && !json) {
                json = file + at;
                json_len = size;
            } else if (type == 0x004E4942 && !g.bin) {
                g.bin = file + at;
                g.bin_len = size;
            }
            at += size;
        }
    }
    bool found = json_len && r2_json_parse_str(vm, (const char *)json, json_len, &root) &&
                 root.type == R2_MAP;
    if (found) {
        g.root = (const r2_map *)root.obj;
        read_images(&g);
        read_materials(&g);
        read_meshes(&g);
        read_skins(&g);
        read_nodes(&g);
        read_clips(&g);
        if (!g.failed) find_bounds(&g);
        fit_skins(&g);
    }
    free(own);
    if (found && !g.failed) return true;
    r2_model_free(m);
    return false;
}

void r2_model_free(r2_model *m) {
    for (uint32_t i = 0; i < m->mesh_count; i++) {
        for (uint32_t k = 0; k < m->meshes[i].prim_count; k++) free_prim(&m->meshes[i].prims[k]);
        free(m->meshes[i].prims);
    }
    for (uint32_t i = 0; i < m->image_count; i++) free(m->images[i].rgba);
    for (uint32_t i = 0; i < m->node_count; i++) free(m->nodes[i].name);
    for (uint32_t i = 0; i < m->skin_count; i++) free(m->skins[i].joints);
    for (uint32_t i = 0; i < m->clip_count; i++) {
        r2_clip *clip = &m->clips[i];
        for (uint32_t k = 0; k < clip->channel_count; k++) {
            free(clip->channels[k].times);
            free(clip->channels[k].values);
        }
        free(clip->channels);
        free(clip->name);
    }
    free(m->meshes);
    free(m->materials);
    free(m->images);
    free(m->nodes);
    free(m->order);
    free(m->skins);
    free(m->clips);
    *m = (r2_model){0};
}

int32_t r2_model_clip(const r2_model *m, const char *name) {
    for (uint32_t i = 0; i < m->clip_count; i++) {
        if (m->clips[i].name && strcmp(m->clips[i].name, name) == 0) return (int32_t)i;
    }
    return -1;
}

/* ---- Poses ---- */

static void mix(float *out, const float *a, const float *b, float t, uint32_t size) {
    if (size == 3) {
        for (int i = 0; i < 3; i++) out[i] = a[i] + (b[i] - a[i]) * t;
    } else if (!r2_quat_slerp(out, a, b, t)) {
        memcpy(out, r2_identity + 12, 4 * sizeof(float));
    }
}

static void sample(const r2_channel *ch, float t, float *out) {
    uint32_t n = ch->size, step = ch->way == R2_CUBIC ? n * 3 : n, at = 0, end = ch->count - 1;
    bool between = t > ch->times[0] && t < ch->times[end];
    if (between) {
        for (uint32_t high = end; at + 1 < high;) {
            uint32_t middle = (at + high) / 2;
            if (ch->times[middle] <= t) at = middle;
            else high = middle;
        }
    } else if (t > ch->times[0]) {
        at = end;
    }
    const float *a = ch->values + (size_t)at * step + (ch->way == R2_CUBIC ? n : 0);
    if (!between || ch->way == R2_STEP) {
        memcpy(out, a, n * sizeof(float));
    } else {
        const float *b = a + step;
        float span = ch->times[at + 1] - ch->times[at];
        float u = span > 1e-8f ? (t - ch->times[at]) / span : 0.0f;
        if (ch->way == R2_LINEAR) {
            mix(out, a, b, u, n);
            return;
        }
        float u2 = u * u, u3 = u2 * u;
        float from = 2.0f * u3 - 3.0f * u2 + 1.0f, leave = (u3 - 2.0f * u2 + u) * span;
        float to = -2.0f * u3 + 3.0f * u2, arrive = (u3 - u2) * span;
        for (uint32_t i = 0; i < n; i++) {
            out[i] = from * a[i] + leave * a[n + i] + to * b[i] + arrive * (b - n)[i];
        }
    }
    if (n == 4) turn(out);
}

/* The nodes' own places, those a clip moves at this time. */
static void play(const r2_model *m, int32_t which, float t, r2_pose *pose, int way) {
    for (uint32_t i = 0; i < m->node_count; i++) pose[i].local[way] = m->nodes[i].local;
    if (which < 0) return;
    const r2_clip *clip = &m->clips[which];
    if (clip->duration <= 1e-8f) {
        t = 0.0f;
    } else if (!(t >= 0.0f && t <= clip->duration)) {
        t = fmodf(t, clip->duration);
        if (t < 0.0f) t += clip->duration;
    }
    for (uint32_t i = 0; i < clip->channel_count; i++) {
        const r2_channel *ch = &clip->channels[i];
        sample(ch, t, (float *)((char *)&pose[ch->node].local[way] + ch->at));
    }
}

r2_pose *r2_model_pose(const r2_model *m, int32_t a, float time_a, int32_t b, float time_b,
                       float weight) {
    r2_pose *pose = (r2_pose *)malloc((m->node_count + 1) * sizeof(r2_pose));
    bool both = b >= 0 && weight > 0.0f, moving = a >= 0 || both;
    if (!pose) return NULL;
    play(m, a, time_a, pose, 0);
    if (both) play(m, b, time_b, pose, 1);
    for (uint32_t k = 0; k < m->node_count; k++) {
        const r2_node *node = &m->nodes[m->order[k]];
        r2_pose *p = &pose[m->order[k]];
        if (both) {
            float w = weight > 1.0f ? 1.0f : weight;
            mix(p->local[0].t, p->local[0].t, p->local[1].t, w, 3);
            mix(p->local[0].r, p->local[0].r, p->local[1].r, w, 4);
            mix(p->local[0].s, p->local[0].s, p->local[1].s, w, 3);
        }
        if (moving) r2_mat4_from_trs(p->world, &p->local[0]);
        else memcpy(p->world, node->matrix, sizeof(p->world));
        if (node->parent >= 0) r2_mat4_mul(p->world, pose[node->parent].world, p->world);
    }
    return pose;
}

r2_rows *r2_skin_rows(const r2_skin *skin, const r2_pose *pose) {
    r2_rows *rows = (r2_rows *)malloc(skin->count * sizeof(*rows));
    for (uint32_t i = 0; rows && i < skin->count; i++) {
        const r2_joint *joint = &skin->joints[i];
        float m[16];
        memcpy(m, r2_identity, sizeof(m));
        if (joint->node >= 0) r2_mat4_mul(m, pose[joint->node].world, joint->inverse);
        for (int k = 0; k < 12; k++) rows[i][k] = m[k % 4 * 4 + k / 4];
    }
    return rows;
}

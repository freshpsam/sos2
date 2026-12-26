#ifndef SOS2_RABBIT2_MODEL_H
#define SOS2_RABBIT2_MODEL_H
/* Models out of .glb files and their poses (model.c), which gfx3d.c
 * draws. A matrix is 16 floats, column after column. */
#include "internal.h"

#define R2_MAX_BONES 64 /* the joints one draw's vertices may name */

typedef struct {
    float min[3], max[3];
} r2_bounds;
#define R2_NO_BOUNDS ((r2_bounds){{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}})

typedef struct {
    float pos[3];
    float norm[3];
    float uv[2];
    float color[4];
    uint16_t joints[4];
    float weights[4];
} r2_vertex;

/* What one draw shows. The GPU's copy replaces the vertices at the first. */
typedef struct {
    r2_vertex *verts;
    uint32_t *indices;
    uint32_t vert_count, index_count;
    uint32_t vao, vbo, ibo;
    int32_t material; /* -1 for white */
    bool skinned;
    uint16_t bones[R2_MAX_BONES]; /* the skin's joints that the vertices' number, */
    uint32_t bone_count;          /* or 0 if they number those themselves */
    r2_bounds bounds;
} r2_prim;

typedef struct {
    r2_prim *prims;
    uint32_t prim_count;
    int32_t skin; /* of the nodes that show it, or -1 */
    bool shown;
} r2_mesh;

typedef struct {
    float color[4];
    int32_t image;    /* of the model, or -1 */
    int32_t override; /* a script's image instead, or 0 */
    bool double_sided;
} r2_material;

typedef struct {
    float t[3], r[4], s[3]; /* r: a quaternion, x y z w */
} r2_trs;

typedef struct {
    char *name;
    int32_t parent, mesh, skin; /* or -1 */
    float matrix[16];
    r2_trs local; /* the same, for clips to change */
} r2_node;

typedef struct {
    int32_t node; /* or -1 */
    float inverse[16];
} r2_joint;

typedef struct {
    r2_joint *joints;
    uint32_t count;
} r2_skin;

typedef struct {
    uint32_t node;
    uint32_t at; /* what it moves in r2_trs, */
    uint32_t size; /* so many floats */
    enum { R2_LINEAR, R2_STEP, R2_CUBIC } way;
    uint32_t count;
    float *times;
    float *values; /* R2_CUBIC: tangent, value, tangent for each time */
} r2_channel;

typedef struct {
    char *name;
    float duration;
    r2_channel *channels;
    uint32_t channel_count;
} r2_clip;

typedef struct {
    int32_t handle;
    r2_mesh *meshes;
    uint32_t mesh_count;
    r2_material *materials;
    uint32_t material_count;
    r2_image *images;
    uint32_t image_count;
    r2_node *nodes;
    uint32_t node_count;
    uint32_t *order; /* the nodes, parents before their children */
    r2_skin *skins;
    uint32_t skin_count;
    r2_clip *clips;
    uint32_t clip_count;
    r2_bounds bounds;
} r2_model;

/* Where a node is. */
typedef struct {
    float world[16];
    r2_trs local[2]; /* by one clip and by another */
} r2_pose;

extern const float r2_identity[16];
void r2_mat4_mul(float out[16], const float a[16], const float b[16]);
void r2_mat4_apply(float out[4], const float m[16], const float v[4]);
void r2_mat4_from_trs(float out[16], const r2_trs *trs);
void r2_mat4_to_trs(r2_trs *out, const float m[16]);
void r2_cross(float out[3], const float a[3], const float b[3]);
bool r2_unit(float *v, int size); /* false and as it was if it has no length */
void r2_bounds_add(r2_bounds *b, const float p[3]);

/* False if the file is none or memory ran out: then m is freed. */
bool r2_model_load(r2_vm *vm, const char *path, r2_model *m);
void r2_model_free(r2_model *m);
int32_t r2_model_clip(const r2_model *m, const char *name); /* -1 for none */

/* Every node's place at a time of clip a, or -1 for none, mixed with weight
 * of clip b's; then every joint's matrix, its first three rows. Both for the
 * caller to free, NULL without memory. */
typedef float r2_rows[12];
r2_pose *r2_model_pose(const r2_model *m, int32_t a, float time_a, int32_t b, float time_b,
                       float weight);
r2_rows *r2_skin_rows(const r2_skin *skin, const r2_pose *pose);

#endif

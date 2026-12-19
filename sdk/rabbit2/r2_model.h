#ifndef SOS2_RABBIT2_MODEL_H
#define SOS2_RABBIT2_MODEL_H

#include "r2_internal.h"
#include <stdbool.h>
#include <stdint.h>

#define R2_MAX_BONES 64u

/* Interleaved vertex format shared by procedural meshes and .glb models. */
typedef struct {
    float pos[3];
    float norm[3];
    float uv[2];
    float color[4];
    uint16_t joints[4];
    float weights[4];
} r2_vertex;

typedef struct {
    r2_vertex *verts;
    uint32_t vert_count;
    uint32_t *indices;
    uint32_t index_count;
    int32_t material_idx; /* -1 = default white */
    bool skinned;
    uint16_t *bone_map;      /* optional local->skin joint map when skin has > R2_MAX_BONES */
    uint32_t bone_map_count; /* 0 = identity mapping 0..skin.joint_count-1 */
    float bounds_min[3];
    float bounds_max[3];
    /* GPU handles owned by r2_gfx3d.c (0 on host tests or before upload). */
    uint32_t gl_vao;
    uint32_t gl_vbo;
    uint32_t gl_ibo;
} r2_prim;

typedef struct {
    r2_prim *prims;
    uint32_t prim_count;
} r2_mesh_data;

typedef struct {
    float base_color[4];
    int32_t image_idx;        /* index into model->images, or -1 */
    int32_t override_img;     /* user-supplied R2_HANDLE_IMAGE, or 0 */
    bool double_sided;
} r2_material;

typedef struct {
    uint32_t w, h;
    uint8_t *rgba;
    uint32_t gl_tex;
} r2_model_image;

typedef struct {
    char *name;
    int32_t parent;
    int32_t mesh_idx;
    int32_t skin_idx;
    float t[3];
    float r[4]; /* xyzw quaternion */
    float s[3];
    bool has_matrix;
    float matrix[16];
} r2_node;

typedef struct {
    uint32_t joint_count;
    int32_t *joints;  /* joint_count node indices */
    float *inv_bind;  /* joint_count * 16 column-major mat4s */
} r2_skin;

enum {
    R2_ANIM_T = 0,
    R2_ANIM_R = 1,
    R2_ANIM_S = 2,
};

enum {
    R2_INTERP_LINEAR = 0,
    R2_INTERP_STEP = 1,
    R2_INTERP_CUBICSPLINE = 2,
};

typedef struct {
    int32_t node_idx;
    uint8_t path;
    uint8_t interp;
    uint32_t count;
    float *times;
    float *values; /* stride 3 (T/S) or 4 (R), x3 for CUBICSPLINE */
} r2_anim_channel;

typedef struct {
    char *name;
    float duration;
    r2_anim_channel *channels;
    uint32_t channel_count;
} r2_anim_clip;

typedef struct {
    r2_mesh_data *meshes;
    uint32_t mesh_count;
    r2_material *materials;
    uint32_t material_count;
    r2_model_image *images;
    uint32_t image_count;
    r2_node *nodes;
    uint32_t node_count;
    uint32_t *topo_order; /* parent-before-child evaluation order */
    r2_skin *skins;
    uint32_t skin_count;
    r2_anim_clip *clips;
    uint32_t clip_count;
    float bounds_min[3];
    float bounds_max[3];
} r2_model;

/* Evaluated pose (local TRS + world mat4 per node). */
typedef struct {
    float *local_t;   /* node_count * 3 */
    float *local_r;   /* node_count * 4 */
    float *local_s;   /* node_count * 3 */
    float *world_mat; /* node_count * 16 (column-major) */
} r2_pose;

/* Column-major 4x4 matrix math helpers shared by r2_assets.c and r2_gfx3d.c. */
void r2_mat4_identity(float out[16]);
void r2_mat4_mul(float out[16], const float a[16], const float b[16]);
void r2_mat4_from_trs(float out[16], const float t[3], const float q[4], const float s[3]);
void r2_mat4_decompose_trs(const float m[16], float t[3], float r[4], float s[3]);
void r2_mat4_transform_point(float out[3], const float m[16], const float p[3]);
void r2_mat4_to_3x4_rows(float out_rows[12], const float m[16]);

/* GLB loader & animation evaluator (r2_assets.c). */
r2_model *r2_load_glb(r2_vm *vm, const char *path);
void r2_model_free(r2_model *m);
int32_t r2_model_find_clip(const r2_model *m, const char *name);
int32_t r2_model_find_node(const r2_model *m, const char *name);

bool r2_pose_alloc(r2_pose *pose, uint32_t node_count);
void r2_pose_free(r2_pose *pose);
void r2_model_eval_pose(const r2_model *m, int32_t clip_a, float time_a,
                        int32_t clip_b, float time_b, float blend_w, r2_pose *pose);
void r2_model_compute_bones_3x4(const r2_model *m, const r2_pose *pose, uint32_t skin_idx,
                                float out_bones[R2_MAX_BONES * 12]);
void r2_model_compute_bones_3x4_mapped(const r2_model *m, const r2_pose *pose, uint32_t skin_idx,
                                       const uint16_t *bone_map, uint32_t bone_map_count,
                                       float out_bones[R2_MAX_BONES * 12]);

#endif

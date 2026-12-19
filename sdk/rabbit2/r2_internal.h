#ifndef SOS2_RABBIT2_INTERNAL_H
#define SOS2_RABBIT2_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Value types (11 user types + internal R2_PROTO for constant tables). */
typedef enum {
    R2_NIL = 0,
    R2_BOOL,
    R2_INT,
    R2_FLOAT,
    R2_VEC2,
    R2_VEC3,
    R2_VEC4,
    R2_STR,
    R2_LIST,
    R2_MAP,
    R2_FN,
    R2_PROTO, /* internal only: function prototype entry in proto->consts */
} r2_val_type;

typedef enum {
    OBJ_STR = 1,
    OBJ_LIST,
    OBJ_MAP,
    OBJ_PROTO,
    OBJ_CLOSURE,
    OBJ_UPVALUE,
    OBJ_NATIVE,
} r2_obj_type;

typedef struct r2_obj {
    uint8_t type;
    uint8_t marked;
    struct r2_obj *next;
} r2_obj;

typedef struct {
    uint32_t type;
    union {
        int32_t i;
        float f;
        float v[4];
        r2_obj *obj;
    };
} r2_val;

#define R2_VNIL()          ((r2_val){.type = R2_NIL,   .i = 0})
#define R2_VBOOL(x)        ((r2_val){.type = R2_BOOL,  .i = (x) ? 1 : 0})
#define R2_VINT(x)         ((r2_val){.type = R2_INT,   .i = (int32_t)(x)})
#define R2_VFLT(x)         ((r2_val){.type = R2_FLOAT, .f = (float)(x)})
#define R2_VVEC2(x, y)     ((r2_val){.type = R2_VEC2,  .v = {(x), (y), 0.0f, 0.0f}})
#define R2_VVEC3(x, y, z)  ((r2_val){.type = R2_VEC3,  .v = {(x), (y), (z), 0.0f}})
#define R2_VVEC4(x, y, z, w) ((r2_val){.type = R2_VEC4, .v = {(x), (y), (z), (w)}})
#define R2_VOBJ(t, o)      ((r2_val){.type = (t),      .obj = (r2_obj *)(o)})

typedef struct {
    r2_obj hdr;
    uint32_t len;
    uint32_t hash;
    char data[];
} r2_str;

typedef struct {
    r2_obj hdr;
    uint32_t len;
    uint32_t cap;
    r2_val *items;
} r2_list;

typedef struct {
    r2_str *key; /* NULL = empty, R2_MAP_TOMBSTONE = deleted */
    r2_val val;
} r2_map_entry;

#define R2_MAP_TOMBSTONE ((r2_str *)(uintptr_t)1)

typedef struct {
    r2_obj hdr;
    uint32_t count;      /* live entries */
    uint32_t used;       /* live + tombstones */
    uint32_t cap;        /* power of 2, or 0 */
    r2_map_entry *entries;
} r2_map;

typedef struct {
    uint8_t index;
    uint8_t is_local;
} r2_upval_desc;

typedef struct {
    r2_obj hdr;
    r2_str *name;
    r2_str *file;
    uint8_t arity;
    uint8_t upval_count;
    uint32_t code_len;
    uint32_t code_cap;
    uint8_t *code;
    uint32_t *lines;
    uint32_t const_len;
    uint32_t const_cap;
    r2_val *consts;
    r2_upval_desc *upvals;
} r2_proto;

typedef struct r2_upvalue {
    r2_obj hdr;
    r2_val *location;
    r2_val closed;
    struct r2_upvalue *next_open;
} r2_upvalue;

typedef struct {
    r2_obj hdr;
    r2_proto *proto;
    uint8_t upval_count;
    r2_upvalue **upvals;
} r2_closure;

struct r2_vm;
typedef r2_val (*r2_native_fn)(struct r2_vm *vm, int argc, r2_val *argv);

typedef struct {
    r2_obj hdr;
    const char *name;
    r2_native_fn fn;
    int8_t arity; /* -1 = variadic */
} r2_native;

/* Bytecode opcodes. */
typedef enum {
    OP_NIL = 0,
    OP_TRUE,
    OP_FALSE,
    OP_CONST,          /* u16 const index */
    OP_POP,
    OP_DUP,
    OP_DUP2,
    OP_GET_LOCAL,      /* u16 slot */
    OP_SET_LOCAL,      /* u16 slot */
    OP_GET_UPVAL,      /* u8 upval index */
    OP_SET_UPVAL,      /* u8 upval index */
    OP_CLOSE_UPVAL,
    OP_GET_GLOBAL,     /* u16 global index */
    OP_SET_GLOBAL,     /* u16 global index */
    OP_LIST,           /* u16 count */
    OP_MAP,            /* u16 pair count */
    OP_GET_INDEX,
    OP_SET_INDEX,
    OP_GET_VEC,        /* u8 component 0..3 */
    OP_NEG,
    OP_NOT,
    OP_BITNOT,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_MOD,
    OP_BITAND,
    OP_BITOR,
    OP_BITXOR,
    OP_SHL,
    OP_SHR,
    OP_EQ,
    OP_NEQ,
    OP_LT,
    OP_LE,
    OP_GT,
    OP_GE,
    OP_JUMP,           /* u16 forward offset */
    OP_JUMP_FALSE,     /* u16 forward offset (pops) */
    OP_JUMP_FALSE_PEEK,/* u16 forward offset (for &&) */
    OP_JUMP_TRUE_PEEK, /* u16 forward offset (for ||) */
    OP_LOOP,           /* u16 backward offset */
    OP_FOR_INIT,       /* u16 list_slot (expects list in slot, sets slot+1 to 0) */
    OP_FOR_NEXT,       /* u16 list_slot, u16 jump_end */
    OP_CLOSURE,        /* u16 const proto index */
    OP_CALL,           /* u8 argc */
    OP_RETURN,
} r2_opcode;

/* Bundle image format ("R2BG", version 1). */
#define R2_BUNDLE_MAGIC   0x47423252u
#define R2_BUNDLE_VERSION 1u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t builtin_count;
    uint32_t global_count;
    uint32_t proto_count;
    int32_t  main_global;     /* global index of main(), or -1 */
    uint32_t asset_count;
    uint32_t code_offset;
    uint32_t code_size;
    uint32_t assets_offset;
    uint32_t assets_size;
    uint32_t total_size;
} r2_bundle_header;

typedef struct {
    uint32_t name_offset; /* relative to assets_offset */
    uint32_t name_len;
    uint32_t data_offset; /* relative to assets_offset */
    uint32_t data_size;
} r2_asset_toc_entry;

/* Runtime call frame and VM state. */
#define R2_STACK_MAX   4096
#define R2_FRAMES_MAX  256
#define R2_TROOTS_MAX  256
#define R2_ERR_MAX     512

typedef struct {
    r2_closure *closure;
    uint8_t *ip;
    r2_val *slots;
} r2_frame;

typedef struct {
    const char *name;
    r2_native_fn fn;
    int8_t arity;
} r2_builtin_def;

/* Generational handle kinds packed into positive 31-bit int:
 * (kind << 28) | (gen << 16) | slot  (kind 1..7, gen 1..4095, slot 0..65535). */
enum {
    R2_HANDLE_IMAGE  = 1,
    R2_HANDLE_MESH   = 2,
    R2_HANDLE_MODEL  = 3,
    R2_HANDLE_SOUND  = 4,
    R2_HANDLE_STREAM = 5,
    R2_HANDLE_SOCKET = 6,
};

static inline int32_t r2_handle_make(int kind, uint32_t gen, uint32_t slot) {
    return (int32_t)((((uint32_t)kind & 7u) << 28) | ((gen & 0xFFFu) << 16) | (slot & 0xFFFFu));
}

static inline int r2_handle_kind(int32_t h) {
    return h > 0 ? (int)(((uint32_t)h >> 28) & 7u) : 0;
}

static inline uint32_t r2_handle_gen(int32_t h) {
    return ((uint32_t)h >> 16) & 0xFFFu;
}

static inline uint32_t r2_handle_slot(int32_t h) {
    return (uint32_t)h & 0xFFFFu;
}

/* Asset bundle view attached to the VM during rabbit2_run. */
typedef struct {
    const uint8_t *base;
    uint32_t size;
    uint32_t count;
} r2_asset_bundle;

/* Output & polling hooks so host tests and SOS2 terminal/surface share one VM. */
typedef void (*r2_print_fn)(void *ctx, const char *data, size_t len);
typedef int  (*r2_input_fn)(void *ctx, char *buf, size_t cap);
typedef int  (*r2_poll_fn)(void *ctx); /* returns nonzero to abort ("stopped") */

typedef struct r2_vm {
    r2_val stack[R2_STACK_MAX];
    r2_val *sp;
    r2_frame frames[R2_FRAMES_MAX];
    int frame_count;

    r2_val *globals;
    r2_str **global_names;
    uint32_t global_count;
    uint32_t global_cap;
    uint32_t builtin_count;

    r2_obj *objects;
    r2_upvalue *open_upvals;
    size_t bytes_allocated;
    size_t next_gc;
    int gc_paused;

    r2_val troots[R2_TROOTS_MAX];
    int ntroot;

    bool has_error;
    char error[R2_ERR_MAX];
    char trace[1024];

    const char *file_root; /* NULL = unrestricted /data, else Shell cwd sandbox */
    r2_asset_bundle assets;

    uint64_t rng_state;

    r2_print_fn print_fn;
    r2_input_fn input_fn;
    r2_poll_fn poll_fn;
    void *io_ctx;

    void *platform; /* r2_platform_state * (NULL in Shell REPL / host VM tests) */
    void *gfx3d;    /* r2_gfx3d_state *    (NULL until lazy GLES3 init) */
} r2_vm;

/* ---- VM & GC (r2_vm.c) ---- */
void r2_vm_init(r2_vm *vm);
void r2_vm_free(r2_vm *vm);
void r2_error(r2_vm *vm, const char *fmt, ...);
void r2_clear_error(r2_vm *vm);

void r2_gc_push(r2_vm *vm, r2_val v);
void r2_gc_pop(r2_vm *vm, int count);
void r2_gc_collect(r2_vm *vm);
void *r2_realloc(r2_vm *vm, void *ptr, size_t old_size, size_t new_size);

uint32_t r2_hash_bytes(const char *data, uint32_t len);
r2_str *r2_str_new(r2_vm *vm, const char *data, uint32_t len);
r2_str *r2_str_from_cstr(r2_vm *vm, const char *cstr);
r2_str *r2_str_concat(r2_vm *vm, r2_str *a, r2_str *b);
bool r2_str_eq(const r2_str *a, const r2_str *b);

r2_list *r2_list_new(r2_vm *vm, uint32_t cap);
void r2_list_push(r2_vm *vm, r2_list *list, r2_val v);

r2_map *r2_map_new(r2_vm *vm);
bool r2_map_get(const r2_map *map, const r2_str *key, r2_val *out);
bool r2_map_get_cstr(const r2_map *map, const char *key, r2_val *out);
void r2_map_set(r2_vm *vm, r2_map *map, r2_str *key, r2_val val);
void r2_map_set_cstr(r2_vm *vm, r2_map *map, const char *key, r2_val val);
bool r2_map_del(r2_map *map, const r2_str *key);

r2_proto *r2_proto_new(r2_vm *vm, r2_str *name, r2_str *file);
r2_closure *r2_closure_new(r2_vm *vm, r2_proto *proto);
r2_native *r2_native_new(r2_vm *vm, const char *name, r2_native_fn fn, int8_t arity);

int32_t r2_find_global(const r2_vm *vm, const char *name, uint32_t len);
int32_t r2_add_global(r2_vm *vm, r2_str *name, r2_val val);
bool r2_val_truthy(r2_val v);
bool r2_val_eq(r2_val a, r2_val b);
r2_str *r2_val_to_str(r2_vm *vm, r2_val v);

bool r2_vm_call(r2_vm *vm, r2_val callee, int argc, r2_val *argv, r2_val *out);
bool r2_vm_run_closure(r2_vm *vm, r2_closure *cl, r2_val *out);

/* ---- Compiler & Bundle (r2_compile.c) ---- */
r2_closure *r2_compile_source(r2_vm *vm, const char *src, size_t len, const char *filename,
                              const char *base_dir, bool repl_mode);
bool r2_bundle_load(r2_vm *vm, const void *data, size_t max_size,
                    r2_closure **out_init, int32_t *out_main_global);

/* ---- Builtins (r2_core.c, r2_platform.c, r2_gfx3d.c, r2_assets.c) ---- */
void r2_register_builtins(r2_vm *vm, bool with_runtime);
bool r2_resolve_path(const r2_vm *vm, const char *path, char *out, size_t cap);
bool r2_allowed_path(const r2_vm *vm, const char *path);
void r2_normalize_path(char *path);

/* JSON parser / serializer exposed for both json_parse builtin and .glb loader. */
bool r2_json_parse_str(r2_vm *vm, const char *src, size_t len, r2_val *out);
r2_str *r2_json_encode_val(r2_vm *vm, r2_val v);

/* Asset bundle + /data lookup helper. Returns malloc'd buffer (caller frees). */
uint8_t *r2_read_asset_or_file(r2_vm *vm, const char *path, size_t *out_len);
const uint8_t *r2_bundle_find_asset(const r2_asset_bundle *bundle, const char *path, size_t *out_len);

/* Runtime-only platform / 2D / 3D / asset subsystem hooks. */
#ifdef RABBIT2_RUNTIME
void r2_platform_init(r2_vm *vm);
void r2_platform_shutdown(r2_vm *vm);
void r2_platform_show_error(r2_vm *vm);
void r2_platform_audio_pump(r2_vm *vm);
bool r2_platform_is_graphics(const r2_vm *vm);
void r2_platform_ensure_graphics(r2_vm *vm);
uint32_t *r2_platform_pixels(r2_vm *vm, uint32_t *w, uint32_t *h, uint32_t *cols, uint32_t *rows);

/* Handle allocators / lookups shared between r2_platform.c, r2_assets.c, r2_gfx3d.c. */
typedef struct {
    uint32_t w, h;
    uint8_t *rgba;    /* w * h * 4 RGBA8888 */
    uint32_t gl_tex;  /* 0 until lazily uploaded to GLES3 */
    uint32_t gen;
    bool used;
} r2_image_slot;

int32_t r2_image_alloc(r2_vm *vm, uint32_t w, uint32_t h, uint8_t *rgba);
r2_image_slot *r2_image_get(r2_vm *vm, int32_t handle);
bool r2_image_free(r2_vm *vm, int32_t handle);

int32_t r2_sound_alloc(r2_vm *vm, int16_t *pcm, uint32_t frame_count);
bool r2_sound_free(r2_vm *vm, int32_t handle);

void r2_gfx3d_shutdown(r2_vm *vm);
void r2_gfx3d_delete_tex(r2_vm *vm, uint32_t gl_tex);
#endif

/* Asset decoding helpers (also compilable in host tests without GLES!). */
uint8_t *r2_decode_image_mem(const uint8_t *data, size_t len, uint32_t *w, uint32_t *h);
int16_t *r2_decode_wav_mem(const uint8_t *data, size_t len, uint32_t *out_frames);

/* Built-in native handlers (declared for the canonical table in r2_core.c). */
#define R2_DECL_BUILTIN(fn) r2_val fn(r2_vm *vm, int argc, r2_val *argv)
R2_DECL_BUILTIN(r2_b_frame);
R2_DECL_BUILTIN(r2_b_screen_size);
R2_DECL_BUILTIN(r2_b_key_down);
R2_DECL_BUILTIN(r2_b_key_pressed);
R2_DECL_BUILTIN(r2_b_key_released);
R2_DECL_BUILTIN(r2_b_input_text);
R2_DECL_BUILTIN(r2_b_keyboard_show);
R2_DECL_BUILTIN(r2_b_clipboard_get);
R2_DECL_BUILTIN(r2_b_clipboard_set);
R2_DECL_BUILTIN(r2_b_haptic);
R2_DECL_BUILTIN(r2_b_pointer);
R2_DECL_BUILTIN(r2_b_touches);
R2_DECL_BUILTIN(r2_b_pad_connected);
R2_DECL_BUILTIN(r2_b_pad_axis);
R2_DECL_BUILTIN(r2_b_pad_down);
R2_DECL_BUILTIN(r2_b_pad_pressed);

R2_DECL_BUILTIN(r2_b_draw_rect);
R2_DECL_BUILTIN(r2_b_draw_line);
R2_DECL_BUILTIN(r2_b_draw_tri);
R2_DECL_BUILTIN(r2_b_draw_image);
R2_DECL_BUILTIN(r2_b_draw_text);
R2_DECL_BUILTIN(r2_b_text_width);
R2_DECL_BUILTIN(r2_b_draw_clip);

R2_DECL_BUILTIN(r2_b_load_image);
R2_DECL_BUILTIN(r2_b_image_size);
R2_DECL_BUILTIN(r2_b_free_image);

R2_DECL_BUILTIN(r2_b_load_sound);
R2_DECL_BUILTIN(r2_b_sound_from_pcm);
R2_DECL_BUILTIN(r2_b_free_sound);
R2_DECL_BUILTIN(r2_b_audio_play);
R2_DECL_BUILTIN(r2_b_audio_stop);
R2_DECL_BUILTIN(r2_b_audio_volume);
R2_DECL_BUILTIN(r2_b_audio_playing);

R2_DECL_BUILTIN(r2_b_g3d_begin);
R2_DECL_BUILTIN(r2_b_g3d_begin_ortho);
R2_DECL_BUILTIN(r2_b_g3d_end);
R2_DECL_BUILTIN(r2_b_g3d_light);
R2_DECL_BUILTIN(r2_b_g3d_fog);
R2_DECL_BUILTIN(r2_b_g3d_push);
R2_DECL_BUILTIN(r2_b_g3d_pop);
R2_DECL_BUILTIN(r2_b_g3d_transform);
R2_DECL_BUILTIN(r2_b_g3d_mesh);
R2_DECL_BUILTIN(r2_b_free_mesh);
R2_DECL_BUILTIN(r2_b_mesh_bounds);
R2_DECL_BUILTIN(r2_b_g3d_draw);
R2_DECL_BUILTIN(r2_b_load_model);
R2_DECL_BUILTIN(r2_b_free_model);
R2_DECL_BUILTIN(r2_b_model_set_tex);
R2_DECL_BUILTIN(r2_b_model_anims);
R2_DECL_BUILTIN(r2_b_model_anim_len);
R2_DECL_BUILTIN(r2_b_model_bounds);
R2_DECL_BUILTIN(r2_b_model_node_xform);
R2_DECL_BUILTIN(r2_b_g3d_draw_model);
R2_DECL_BUILTIN(r2_b_g3d_draw_anim);
R2_DECL_BUILTIN(r2_b_g3d_draw_anim_blend);
R2_DECL_BUILTIN(r2_b_g3d_project);
R2_DECL_BUILTIN(r2_b_g3d_ray);

#endif

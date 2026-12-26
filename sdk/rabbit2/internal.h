#ifndef SOS2_RABBIT2_INTERNAL_H
#define SOS2_RABBIT2_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <user_abi.h>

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
    struct r2_obj *queued; /* while the collector marks */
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

/* An instruction of the VM. What arg is stands at its opcode. */
typedef struct {
    uint16_t op;
    uint16_t arg;
    uint32_t line;
} r2_ins;

typedef struct {
    r2_obj hdr;
    r2_str *name;
    r2_str *file;
    uint8_t arity;
    uint8_t upval_count;
    uint32_t code_len;
    uint32_t code_cap;
    r2_ins *code;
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
    r2_upvalue *upvals[];
} r2_closure;

struct r2_vm;
typedef r2_val (*r2_native_fn)(struct r2_vm *vm, r2_val *argv);

/* A built-in. args has a letter for each argument, which the VM checks before
 * the call: b, i, f, 2, 3, 4 (vectors), s, l, m, * for any value, I and S for
 * an int or str that may be nil. Without args it takes any number, unchecked. */
typedef struct {
    const char *name;
    r2_native_fn fn;
    const char *args;
    const char *expected; /* for its error, or NULL: "wrong argument type" */
} r2_builtin;

/* The head of a built-in's function, which need not use both. */
#define R2_BUILTIN(name) r2_val r2_b_##name(struct r2_vm *vm __attribute__((unused)), \
                                            r2_val *argv __attribute__((unused)))

typedef struct {
    r2_obj hdr;
    const r2_builtin *def;
} r2_native;

/* The VM's instructions, with what arg is. */
typedef enum {
    OP_NIL = 0,
    OP_TRUE,
    OP_FALSE,
    OP_CONST,           /* a constant */
    OP_POP,
    OP_DUP2,
    OP_GET_LOCAL,       /* a slot of the frame */
    OP_SET_LOCAL,
    OP_GET_UPVAL,       /* a captured variable */
    OP_SET_UPVAL,
    OP_CLOSE_UPVAL,
    OP_GET_GLOBAL,      /* a global */
    OP_SET_GLOBAL,
    OP_LIST,            /* how many items */
    OP_MAP,             /* how many pairs */
    OP_GET_INDEX,
    OP_SET_INDEX,
    OP_GET_VEC,         /* a component, 0 to 3 */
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
    OP_JUMP,            /* how many instructions to skip */
    OP_JUMP_FALSE,      /* the same, takes the condition */
    OP_JUMP_FALSE_PEEK, /* the same for &&, leaves false */
    OP_JUMP_TRUE_PEEK,  /* the same for ||, leaves true */
    OP_LOOP,            /* how many instructions to go back */
    OP_FOR_INIT,        /* puts the index 0 above a list */
    OP_FOR_NEXT,        /* puts the next item above them, or skips arg instructions */
    OP_CLOSURE,         /* a constant, the function */
    OP_CALL,            /* how many arguments */
    OP_RETURN,
} r2_opcode;

/* Runtime call frame and VM state. */
#define R2_STACK_MAX   4096
#define R2_FRAMES_MAX  256
#define R2_ERR_MAX     512

typedef struct {
    r2_closure *closure;
    const r2_ins *ip;
    r2_val *slots;
} r2_frame;

typedef struct {
    r2_str *name;
    r2_val val;
    const r2_str *file; /* where it was used first, until it is defined */
    uint32_t line;      /* then 0 */
} r2_global;

/* An app's image: this, the program (pack.c writes it, bundle.c reads
 * it), then the files of src/assets, each after an r2_asset and its name. */
typedef struct {
    uint32_t magic;
    uint32_t builtin_count; /* its globals follow these, of the same system */
    uint32_t global_count;
    uint32_t code_size;
    uint32_t assets_size;
} r2_bundle_header;

typedef struct {
    uint32_t name_len;
    uint32_t size;
} r2_asset;

#define R2_BUNDLE_MAGIC 0x47423252u /* "R2BG" */
#define R2_MAX_NESTING 200 /* statements, expressions and functions within each other */
#define R2_SOURCE_MAX (4u * 1024u * 1024u)
#define R2_ASSET_MAX (64u * 1024u * 1024u)

typedef struct r2_vm {
    r2_val stack[R2_STACK_MAX];
    r2_val *sp;
    r2_frame frames[R2_FRAMES_MAX];
    int frame_count;

    r2_global *globals;
    uint32_t global_count;
    uint32_t builtin_count;

    r2_obj *objects; /* all of them, the newest first */
    r2_obj *settled; /* the newest from before the running instruction */
    r2_obj *queue;   /* the collector's */
    r2_upvalue *open_upvals;
    size_t bytes_allocated;
    size_t next_gc;

    bool has_error;
    char error[R2_ERR_MAX];
    char trace[1024];

    const char *file_root; /* NULL = unrestricted /data, else Shell cwd sandbox */
    const uint8_t *assets; /* the app image's */
    uint32_t assets_size;

    uint64_t rng_state;

    /* Where print, input and Ctrl-C come from: the prompt or an app. */
    void (*print_fn)(const char *data, size_t len);
    int (*input_fn)(char *buf, size_t cap);
    bool (*poll_fn)(void); /* true to stop */
    void (*idle_fn)(void); /* while sleep() waits, or NULL */
} r2_vm;

/* ---- VM & GC (vm.c) ---- */
void r2_vm_init(r2_vm *vm);
void r2_vm_free(r2_vm *vm);
/* Records the first error and where it happened. Returns false; r2_fail is nil. */
bool r2_error(r2_vm *vm, const char *fmt, ...);
#define r2_fail(...) (r2_error(__VA_ARGS__), R2_VNIL())
void r2_clear_error(r2_vm *vm);
/* Runs a function without arguments to its end; false after an error. */
bool r2_vm_run(r2_vm *vm, r2_val fn);
/* Memory of the VM's objects. Now and then it frees those that nothing refers
 * to first, but none that was made since the running instruction began. */
void *r2_realloc(r2_vm *vm, void *ptr, size_t old_size, size_t new_size);
/* An array with twice the room for its *cap items, or for 8. */
void *r2_grow(r2_vm *vm, void *items, uint32_t *cap, size_t size);

r2_str *r2_str_new(r2_vm *vm, const char *data, uint32_t len);
r2_str *r2_str_from_cstr(r2_vm *vm, const char *cstr);
r2_val r2_str_val(r2_str *s); /* nil for NULL */

r2_list *r2_list_new(r2_vm *vm, uint32_t cap);
void r2_list_push(r2_vm *vm, r2_list *list, r2_val v);

r2_map *r2_map_new(r2_vm *vm);
static inline bool r2_map_live(const r2_map_entry *e) {
    return e->key && e->key != R2_MAP_TOMBSTONE;
}
bool r2_map_get(const r2_map *map, const r2_str *key, r2_val *out);
bool r2_map_get_cstr(const r2_map *map, const char *key, r2_val *out);
void r2_map_set(r2_vm *vm, r2_map *map, r2_str *key, r2_val val);
bool r2_map_del(r2_map *map, const r2_str *key);
/* A map for a script, its fields added in this order. */
typedef struct {
    const char *name;
    r2_val val;
} r2_field;
r2_val r2_map_of(r2_vm *vm, const r2_field *fields, uint32_t count);
#define R2_MAP_OF(vm, ...) r2_map_of(vm, (const r2_field[]){__VA_ARGS__}, \
                                     sizeof((const r2_field[]){__VA_ARGS__}) / sizeof(r2_field))

r2_proto *r2_proto_new(r2_vm *vm, r2_str *name, r2_str *file);
r2_closure *r2_closure_new(r2_vm *vm, r2_proto *proto);
r2_native *r2_native_new(r2_vm *vm, const r2_builtin *def);

int32_t r2_find_global(const r2_vm *vm, const char *name, uint32_t len);
int32_t r2_add_global(r2_vm *vm, r2_str *name, r2_val val); /* a new one; -1 after an error */
int r2_vec_dim(uint32_t type); /* 0 if it is no vector */
bool r2_val_eq(r2_val a, r2_val b);
r2_str *r2_val_to_str(r2_vm *vm, r2_val v);

/* ---- Compiler (compile.c) and an app's image (bundle.c) ---- */
/* A script as a function that runs its top level. A NUL follows src. The
 * paths of its imports start at the VM's root. */
r2_closure *r2_compile_source(r2_vm *vm, const char *src, size_t len, const char *file,
                              bool prompt);
/* The same out of an image. */
r2_closure *r2_bundle_load(r2_vm *vm, const uint8_t *image, size_t max_size);

/* ---- Built-ins (core.c, json.c, platform.c, gfx3d.c) ---- */
void r2_register_builtins(r2_vm *vm);
void r2_close_sockets(void);
/* Rotations, for scripts and models: from angles, of length 1 (false without
 * any length) and between two. */
void r2_quat_from_euler(float q[4], const float angles[3]);
bool r2_quat_unit(float q[4]);
bool r2_quat_slerp(float out[4], const float a[4], const float b[4], float t);

/* The terminal's side of a program without graphics, also the prompt's. */
void r2_term_print(const char *data, size_t len);
int r2_term_input(char *buf, size_t cap);
bool r2_term_poll(void);
void r2_print_error(const r2_vm *vm);

/* What path names below the VM's root, absolute; false outside it. */
bool r2_resolve_path(const r2_vm *vm, const char *path, char out[USER_PATH_MAX + 1]);
/* A whole file, a NUL after it, for the caller to free. */
uint8_t *r2_read_file(const char *path, size_t limit, size_t *out_len);
/* An app's asset, or a file: *own is the caller's to free, NULL for an asset. */
const uint8_t *r2_read_asset(r2_vm *vm, const char *path, size_t *out_len, uint8_t **own);

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    bool failed;
} r2_buf;
void r2_buf_put(r2_buf *b, const void *data, size_t len);

int r2_hex_digit(char c); /* -1 if it is none */
bool r2_json_parse_str(r2_vm *vm, const char *src, size_t len, r2_val *out);
r2_str *r2_json_encode_val(r2_vm *vm, r2_val v);

/* ---- The runtime's (platform.c, gfx3d.c, assets.c) ---- */

/* The surface, once graphics are on. Scripts draw on its columns by rows. */
extern struct framebuffer r2_surface;
bool r2_open_surface(r2_vm *vm);

/* What a script holds by number (an image, a sound, a stream, a mesh, a
 * model) is a slot of a table that starts with this number, 0 when free. No
 * number is used twice, so an old one finds nothing. Its low byte is the
 * slot: a table has 256 of them or a part of 256. */
void *r2_slot_new(void *table, size_t size, uint32_t count);
void *r2_slot_get(void *table, size_t size, uint32_t count, int32_t handle);
#define R2_TABLE(table) (table), sizeof((table)[0]), sizeof(table) / sizeof((table)[0])

typedef struct {
    int32_t handle;
    uint32_t w, h;
    uint8_t *rgba;
    uint32_t gl_tex; /* 0 until 3D draws it */
} r2_image;
r2_image *r2_image_get(int32_t handle);
void r2_gfx3d_delete_tex(uint32_t gl_tex);

uint8_t *r2_decode_image_mem(const uint8_t *data, size_t len, uint32_t *w, uint32_t *h);
int16_t *r2_decode_wav_mem(const uint8_t *data, size_t len, uint32_t *out_frames);
int16_t r2_pcm16(float sample);

/* The runtime's own built-ins: name, arguments and what they are called in
 * its error (r2_builtin). */
#define R2_RUNTIME_BUILTINS(X) \
    X(frame, "", NULL) \
    X(screen_size, "", NULL) \
    X(key_down, "*", NULL) \
    X(key_pressed, "*", NULL) \
    X(key_released, "*", NULL) \
    X(input_text, "", NULL) \
    X(keyboard_show, "b", "bool") \
    X(clipboard_get, "", NULL) \
    X(clipboard_set, "s", "str") \
    X(haptic, "", NULL) \
    X(pointer, "", NULL) \
    X(touches, "", NULL) \
    X(draw_rect, "ffff4", "(float, float, float, float, vec4)") \
    X(draw_line, "ffff4", "(float, float, float, float, vec4)") \
    X(draw_tri, "ffffff*", "6 floats and vec4 color") \
    X(draw_image, "i********4", "(int, 8 floats, vec4)") \
    X(draw_text, "ffsf4", "(float, float, str, float, vec4)") \
    X(text_width, "sf", "(str, float)") \
    X(draw_clip, NULL, NULL) \
    X(load_image, "s", "str") \
    X(image_size, "i", "int") \
    X(free_image, "i", "int") \
    X(load_sound, "s", "str") \
    X(sound_from_pcm, "l", "list of float") \
    X(free_sound, "i", "int") \
    X(audio_play, "ifb", "(int, float, bool)") \
    X(audio_stop, "i", "int") \
    X(audio_volume, "if", "(int, float)") \
    X(audio_playing, "i", "int") \
    X(g3d_begin, "333ff4", "(vec3, vec3, vec3, float, float, vec4)") \
    X(g3d_begin_ortho, "333ff4", "(vec3, vec3, vec3, float, float, vec4)") \
    X(g3d_end, "", NULL) \
    X(g3d_light, "344", "(vec3 dir, vec4 color, vec4 ambient)") \
    X(g3d_fog, "ff4", "(float near, float far, vec4 color)") \
    X(g3d_push, "", NULL) \
    X(g3d_pop, "", NULL) \
    X(g3d_transform, "3*3", "(vec3 pos, vec3|vec4 rot, vec3 scale)") \
    X(g3d_mesh, "llll", "4 lists (positions, normals, uvs, indices)") \
    X(free_mesh, "i", "int") \
    X(mesh_bounds, "i", "int") \
    X(g3d_draw, "iI4", "(int mesh, int|nil tex, vec4 color)") \
    X(load_model, "s", "str") \
    X(free_model, "i", "int") \
    X(model_set_tex, "iiI", "(int model, int mat_idx, int|nil img)") \
    X(model_anims, "i", "int") \
    X(model_anim_len, "is", "(int model, str clip)") \
    X(model_bounds, "i", "int") \
    X(model_node_xform, "iSfs", "(int model, str|nil clip, float time, str node)") \
    X(g3d_draw_model, "iI4", "(int model, int|nil tex, vec4 color)") \
    X(g3d_draw_anim, "isfI4", "(int model, str clip, float time, int|nil tex, vec4 color)") \
    X(g3d_draw_anim_blend, "isfsffI4", "(int, str, float, str, float, float, int|nil, vec4)") \
    X(g3d_project, "3", "vec3") \
    X(g3d_ray, "ff", "(float sx, float sy)")

#define R2_COUNT(name, args, expected) +1
#define R2_ROW(name, args, expected) {#name, r2_b_##name, args, expected},
/* Their rows: the runtime's, or in Shell's prompt stand-ins that say so. */
extern const r2_builtin r2_runtime_builtins[0 R2_RUNTIME_BUILTINS(R2_COUNT)];

#endif

/* Rabbit2 bytecode virtual machine, value objects, and mark-sweep GC. */
#include "internal.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R2_GC_INITIAL (256u * 1024u)

/* ---- Memory & GC ---- */

/* Mark an object and queue it, through its own link, for a look at what it
 * refers to: no recursion, however deep the objects nest. */
static void mark(r2_vm *vm, void *ptr) {
    r2_obj *obj = (r2_obj *)ptr;
    if (!obj || obj->marked) return;
    obj->marked = 1;
    obj->queued = vm->queue;
    vm->queue = obj;
}

static void mark_val(r2_vm *vm, r2_val v) {
    if (v.type >= R2_STR) mark(vm, v.obj);
}

static void free_obj(r2_vm *vm, r2_obj *obj) {
    size_t size = 0;
    switch ((r2_obj_type)obj->type) {
        case OBJ_STR:
            size = sizeof(r2_str) + ((r2_str *)obj)->len + 1;
            break;
        case OBJ_LIST: {
            r2_list *l = (r2_list *)obj;
            r2_realloc(vm, l->items, l->cap * sizeof(r2_val), 0);
            size = sizeof(*l);
            break;
        }
        case OBJ_MAP: {
            r2_map *m = (r2_map *)obj;
            r2_realloc(vm, m->entries, m->cap * sizeof(r2_map_entry), 0);
            size = sizeof(*m);
            break;
        }
        case OBJ_PROTO: {
            r2_proto *p = (r2_proto *)obj;
            r2_realloc(vm, p->code, p->code_cap * sizeof(r2_ins), 0);
            r2_realloc(vm, p->consts, p->const_cap * sizeof(r2_val), 0);
            r2_realloc(vm, p->upvals, p->upval_count * sizeof(r2_upval_desc), 0);
            size = sizeof(*p);
            break;
        }
        case OBJ_CLOSURE:
            size = sizeof(r2_closure) + ((r2_closure *)obj)->upval_count * sizeof(r2_upvalue *);
            break;
        case OBJ_UPVALUE: size = sizeof(r2_upvalue); break;
        case OBJ_NATIVE:  size = sizeof(r2_native); break;
    }
    r2_realloc(vm, obj, size, 0);
}

/* Frees what nothing refers to. What was made since the running instruction
 * began stays: a built-in may still hold it where nobody else can see it. */
static void collect(r2_vm *vm) {
    for (r2_obj *obj = vm->objects; obj != vm->settled; obj = obj->next) mark(vm, obj);
    for (r2_val *slot = vm->stack; slot < vm->sp; slot++) mark_val(vm, *slot);
    for (int i = 0; i < vm->frame_count; i++) mark(vm, vm->frames[i].closure);
    for (r2_upvalue *uv = vm->open_upvals; uv; uv = uv->next_open) mark(vm, uv);
    for (uint32_t i = 0; i < vm->global_count; i++) {
        mark_val(vm, vm->globals[i].val);
        mark(vm, vm->globals[i].name);
    }
    for (r2_obj *obj; (obj = vm->queue);) {
        vm->queue = obj->queued;
        switch ((r2_obj_type)obj->type) {
            case OBJ_STR:
            case OBJ_NATIVE:
                break;
            case OBJ_UPVALUE:
                mark_val(vm, ((r2_upvalue *)obj)->closed);
                break;
            case OBJ_LIST: {
                r2_list *l = (r2_list *)obj;
                for (uint32_t i = 0; i < l->len; i++) mark_val(vm, l->items[i]);
                break;
            }
            case OBJ_MAP: {
                r2_map *m = (r2_map *)obj;
                for (uint32_t i = 0; i < m->cap; i++) {
                    if (!r2_map_live(&m->entries[i])) continue;
                    mark(vm, m->entries[i].key);
                    mark_val(vm, m->entries[i].val);
                }
                break;
            }
            case OBJ_PROTO: {
                r2_proto *p = (r2_proto *)obj;
                mark(vm, p->name);
                mark(vm, p->file);
                for (uint32_t i = 0; i < p->const_len; i++) mark_val(vm, p->consts[i]);
                break;
            }
            case OBJ_CLOSURE: {
                r2_closure *c = (r2_closure *)obj;
                mark(vm, c->proto);
                for (uint8_t i = 0; i < c->upval_count; i++) mark(vm, c->upvals[i]);
                break;
            }
        }
    }
    for (r2_obj **cur = &vm->objects, *obj; (obj = *cur);) {
        if (obj->marked) {
            obj->marked = 0;
            cur = &obj->next;
        } else {
            if (obj == vm->settled) vm->settled = obj->next;
            *cur = obj->next;
            free_obj(vm, obj);
        }
    }
    vm->next_gc = vm->bytes_allocated * 2;
    if (vm->next_gc < R2_GC_INITIAL) vm->next_gc = R2_GC_INITIAL;
}

void *r2_realloc(r2_vm *vm, void *ptr, size_t old_size, size_t new_size) {
    void *res = NULL;
    if (new_size > old_size && vm->bytes_allocated + new_size - old_size > vm->next_gc) collect(vm);
    if (new_size == 0) {
        free(ptr);
    } else if (!(res = realloc(ptr, new_size))) {
        collect(vm);
        if (!(res = realloc(ptr, new_size))) {
            r2_error(vm, "out of memory");
            return NULL; /* the old allocation stays, and so does its size */
        }
    }
    vm->bytes_allocated += new_size - old_size;
    return res;
}

void *r2_grow(r2_vm *vm, void *items, uint32_t *cap, size_t size) {
    uint32_t more = *cap ? *cap * 2 : 8;
    items = r2_realloc(vm, items, *cap * size, more * size);
    if (items) *cap = more;
    return items;
}

static void *alloc_obj(r2_vm *vm, size_t size, r2_obj_type type) {
    r2_obj *obj = (r2_obj *)r2_realloc(vm, NULL, 0, size);
    if (!obj) return NULL;
    memset(obj, 0, size);
    obj->type = (uint8_t)type;
    obj->next = vm->objects;
    vm->objects = obj;
    return obj;
}

/* ---- VM Lifecycle & Errors ---- */

void r2_vm_init(r2_vm *vm) {
    memset(vm, 0, sizeof(*vm));
    vm->sp = vm->stack;
    vm->next_gc = R2_GC_INITIAL;
    vm->rng_state = 0x853c49e6748fea9bull;
}

void r2_vm_free(r2_vm *vm) {
    for (r2_obj *obj; (obj = vm->objects);) {
        vm->objects = obj->next;
        free_obj(vm, obj);
    }
    free(vm->globals);
}

void r2_clear_error(r2_vm *vm) {
    vm->has_error = false;
    vm->error[0] = '\0';
    vm->trace[0] = '\0';
}

bool r2_error(r2_vm *vm, const char *fmt, ...) {
    if (vm->has_error) return false;
    vm->has_error = true;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(vm->error, sizeof(vm->error), fmt, ap);
    va_end(ap);

    size_t pos = 0;
    vm->trace[0] = '\0';
    for (int i = vm->frame_count - 1; i >= 0 && pos + 64 < sizeof(vm->trace); i--) {
        const r2_frame *f = &vm->frames[i];
        const r2_proto *p = f->closure->proto;
        uint32_t line = f->ip > p->code ? f->ip[-1].line : 0;
        int n = snprintf(vm->trace + pos, sizeof(vm->trace) - pos, "  at %s:%u in %s\n",
                         p->file->data, (unsigned)line, p->name->data);
        if (n < 0 || (size_t)n >= sizeof(vm->trace) - pos) break;
        pos += (size_t)n;
    }
    return false;
}

/* ---- Strings ---- */

static uint32_t hash_bytes(const char *data, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; i++) {
        h ^= (uint8_t)data[i];
        h *= 16777619u;
    }
    return h;
}

/* A string of two parts, for r2_str_new and for +. */
static r2_str *join(r2_vm *vm, const char *a, uint32_t alen, const char *b, uint32_t blen) {
    if (alen > UINT32_MAX - blen - 1) {
        r2_error(vm, "string too long");
        return NULL;
    }
    r2_str *s = (r2_str *)alloc_obj(vm, sizeof(r2_str) + alen + blen + 1, OBJ_STR);
    if (!s) return NULL;
    if (alen) memcpy(s->data, a, alen);
    if (blen) memcpy(s->data + alen, b, blen);
    s->len = alen + blen;
    s->hash = hash_bytes(s->data, s->len);
    return s;
}

r2_str *r2_str_new(r2_vm *vm, const char *data, uint32_t len) {
    return join(vm, data, len, NULL, 0);
}

r2_str *r2_str_from_cstr(r2_vm *vm, const char *cstr) {
    return r2_str_new(vm, cstr, (uint32_t)strlen(cstr));
}

r2_val r2_str_val(r2_str *s) {
    return s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
}

/* ---- Lists ---- */

r2_list *r2_list_new(r2_vm *vm, uint32_t cap) {
    r2_list *l = (r2_list *)alloc_obj(vm, sizeof(r2_list), OBJ_LIST);
    if (!l || !cap) return l;
    l->items = (r2_val *)r2_realloc(vm, NULL, 0, cap * sizeof(r2_val));
    if (!l->items) return NULL;
    l->cap = cap;
    return l;
}

void r2_list_push(r2_vm *vm, r2_list *list, r2_val v) {
    if (list->len == list->cap) {
        r2_val *items = (r2_val *)r2_grow(vm, list->items, &list->cap, sizeof(r2_val));
        if (!items) return;
        list->items = items;
    }
    list->items[list->len++] = v;
}

/* ---- Maps ---- */

r2_map *r2_map_new(r2_vm *vm) {
    return (r2_map *)alloc_obj(vm, sizeof(r2_map), OBJ_MAP);
}

static r2_map_entry *map_find_slot(r2_map_entry *entries, uint32_t cap,
                                   const char *key, uint32_t len, uint32_t hash) {
    uint32_t mask = cap - 1;
    uint32_t idx = hash & mask;
    r2_map_entry *tomb = NULL;
    for (;;) {
        r2_map_entry *e = &entries[idx];
        if (!e->key) {
            return tomb ? tomb : e;
        }
        if (e->key == R2_MAP_TOMBSTONE) {
            if (!tomb) tomb = e;
        } else if (e->key->hash == hash && e->key->len == len &&
                   memcmp(e->key->data, key, len) == 0) {
            return e;
        }
        idx = (idx + 1) & mask;
    }
}

static r2_map_entry *map_find(const r2_map *map, const char *key, uint32_t len, uint32_t hash) {
    if (map->count == 0) return NULL;
    r2_map_entry *e = map_find_slot(map->entries, map->cap, key, len, hash);
    return r2_map_live(e) ? e : NULL;
}

static bool map_grow(r2_vm *vm, r2_map *map, uint32_t ncap) {
    r2_map_entry *ne = (r2_map_entry *)r2_realloc(vm, NULL, 0, ncap * sizeof(r2_map_entry));
    if (!ne) return false;
    memset(ne, 0, ncap * sizeof(r2_map_entry));
    for (uint32_t i = 0; i < map->cap; i++) {
        r2_map_entry *e = &map->entries[i];
        if (r2_map_live(e)) *map_find_slot(ne, ncap, e->key->data, e->key->len, e->key->hash) = *e;
    }
    r2_realloc(vm, map->entries, map->cap * sizeof(r2_map_entry), 0);
    map->entries = ne;
    map->cap = ncap;
    map->used = map->count;
    return true;
}

bool r2_map_get(const r2_map *map, const r2_str *key, r2_val *out) {
    r2_map_entry *e = map_find(map, key->data, key->len, key->hash);
    if (e) *out = e->val;
    return e != NULL;
}

bool r2_map_get_cstr(const r2_map *map, const char *key, r2_val *out) {
    uint32_t len = (uint32_t)strlen(key);
    r2_map_entry *e = map_find(map, key, len, hash_bytes(key, len));
    if (e) *out = e->val;
    return e != NULL;
}

void r2_map_set(r2_vm *vm, r2_map *map, r2_str *key, r2_val val) {
    if ((map->used + 1) * 4 >= map->cap * 3) {
        uint32_t ncap = map->cap ? map->cap * 2 : 8;
        if (map->count * 4 < map->cap && map->cap >= 16) ncap = map->cap; /* reclaim tombstones */
        if (!map_grow(vm, map, ncap)) return;
    }
    r2_map_entry *e = map_find_slot(map->entries, map->cap, key->data, key->len, key->hash);
    if (!r2_map_live(e)) {
        map->count++;
        if (!e->key) map->used++;
    }
    e->key = key;
    e->val = val;
}

bool r2_map_del(r2_map *map, const r2_str *key) {
    r2_map_entry *e = map_find(map, key->data, key->len, key->hash);
    if (!e) return false;
    e->key = R2_MAP_TOMBSTONE;
    map->count--;
    return true;
}

r2_val r2_map_of(r2_vm *vm, const r2_field *fields, uint32_t count) {
    r2_map *m = r2_map_new(vm);
    for (uint32_t i = 0; m && i < count; i++) {
        r2_str *key = r2_str_from_cstr(vm, fields[i].name);
        if (key) r2_map_set(vm, m, key, fields[i].val);
    }
    return m ? R2_VOBJ(R2_MAP, m) : R2_VNIL();
}

/* ---- Protos, Closures, Upvalues, Natives ---- */

r2_proto *r2_proto_new(r2_vm *vm, r2_str *name, r2_str *file) {
    r2_proto *p = (r2_proto *)alloc_obj(vm, sizeof(r2_proto), OBJ_PROTO);
    if (!p) return NULL;
    p->name = name;
    p->file = file;
    return p;
}

r2_closure *r2_closure_new(r2_vm *vm, r2_proto *proto) {
    size_t upvals = proto->upval_count * sizeof(r2_upvalue *);
    r2_closure *c = (r2_closure *)alloc_obj(vm, sizeof(r2_closure) + upvals, OBJ_CLOSURE);
    if (!c) return NULL;
    c->proto = proto;
    c->upval_count = proto->upval_count;
    return c;
}

r2_native *r2_native_new(r2_vm *vm, const r2_builtin *def) {
    r2_native *n = (r2_native *)alloc_obj(vm, sizeof(r2_native), OBJ_NATIVE);
    if (n) n->def = def;
    return n;
}

static r2_upvalue *capture_upvalue(r2_vm *vm, r2_val *local) {
    r2_upvalue **link = &vm->open_upvals;
    while (*link && (*link)->location > local) link = &(*link)->next_open;
    if (*link && (*link)->location == local) return *link;
    r2_upvalue *uv = (r2_upvalue *)alloc_obj(vm, sizeof(r2_upvalue), OBJ_UPVALUE);
    if (!uv) return NULL;
    uv->location = local;
    uv->next_open = *link;
    *link = uv;
    return uv;
}

static void close_upvalues(r2_vm *vm, r2_val *last) {
    while (vm->open_upvals && vm->open_upvals->location >= last) {
        r2_upvalue *uv = vm->open_upvals;
        uv->closed = *uv->location;
        uv->location = &uv->closed;
        vm->open_upvals = uv->next_open;
    }
}

/* ---- Globals ---- */

int32_t r2_find_global(const r2_vm *vm, const char *name, uint32_t len) {
    for (uint32_t i = 0; i < vm->global_count; i++) {
        const r2_str *s = vm->globals[i].name;
        if (s->len == len && memcmp(s->data, name, len) == 0) return (int32_t)i;
    }
    return -1;
}

int32_t r2_add_global(r2_vm *vm, r2_str *name, r2_val val) {
    uint32_t i = vm->global_count;
    if (i >= 65535u) {
        r2_error(vm, "too many globals");
        return -1;
    }
    if (i % 128 == 0) {
        r2_global *more = (r2_global *)realloc(vm->globals, (i + 128) * sizeof(r2_global));
        if (!more) {
            r2_error(vm, "out of memory");
            return -1;
        }
        vm->globals = more;
    }
    vm->globals[i] = (r2_global){.name = name, .val = val};
    return (int32_t)vm->global_count++;
}

/* ---- Value Operations & Formatting ---- */

static bool truthy(r2_val v) {
    return v.type != R2_NIL && (v.type != R2_BOOL || v.i != 0);
}

int r2_vec_dim(uint32_t type) {
    return type >= R2_VEC2 && type <= R2_VEC4 ? (int)(type - R2_VEC2) + 2 : 0;
}

bool r2_val_eq(r2_val a, r2_val b) {
    if (a.type != b.type) return false;
    switch (a.type) {
        case R2_NIL:   return true;
        case R2_BOOL:
        case R2_INT:   return a.i == b.i;
        case R2_FLOAT: return a.f == b.f;
        case R2_STR: {
            const r2_str *sa = (const r2_str *)a.obj, *sb = (const r2_str *)b.obj;
            return sa->len == sb->len && sa->hash == sb->hash &&
                memcmp(sa->data, sb->data, sa->len) == 0;
        }
    }
    int dim = r2_vec_dim(a.type);
    if (!dim) return a.obj == b.obj;
    for (int k = 0; k < dim; k++) {
        if (a.v[k] != b.v[k]) return false;
    }
    return true;
}

static int float_text(char *out, float f) {
    if (isnan(f)) return sprintf(out, "nan");
    int n = sprintf(out, "%.7g", (double)f);
    const char *end = !isfinite(f) ? "" : strpbrk(out, ".e") ? "f" : ".0f";
    strcpy(out + n, end);
    return n + (int)strlen(end);
}

static r2_str *value_text(r2_vm *vm, r2_val v, int depth);

/* A list or map: up to 512 characters, then "...". */
static r2_str *items_text(r2_vm *vm, r2_val v, int depth) {
    const r2_list *l = v.type == R2_LIST ? (const r2_list *)v.obj : NULL;
    const r2_map *m = v.type == R2_MAP ? (const r2_map *)v.obj : NULL;
    if (depth >= 6) return r2_str_from_cstr(vm, l ? "[...]" : "{...}");
    char out[512], *at = out;
    *at++ = l ? '[' : '{';
    for (uint32_t i = 0; i < (l ? l->len : m->cap); i++) {
        if (m && !r2_map_live(&m->entries[i])) continue;
        const r2_str *key = m ? m->entries[i].key : NULL;
        r2_val item = m ? m->entries[i].val : l->items[i];
        const r2_str *text = value_text(vm, item, depth + 1);
        if (!text) return NULL;
        size_t quotes = item.type == R2_STR ? 2 : 0, comma = at > out + 1 ? 2 : 0;
        size_t need = comma + (key ? key->len + 4 : 0) + quotes + text->len + 6;
        at = (char *)memcpy(at, ", ", comma) + comma;
        if ((size_t)(at - out) - comma + need >= sizeof(out)) {
            at = (char *)memcpy(at, "...", 3) + 3;
            break;
        }
        if (key) {
            *at++ = '"';
            at = (char *)memcpy(at, key->data, key->len) + key->len;
            at = (char *)memcpy(at, "\": ", 3) + 3;
        }
        if (quotes) *at++ = '"';
        at = (char *)memcpy(at, text->data, text->len) + text->len;
        if (quotes) *at++ = '"';
    }
    *at++ = l ? ']' : '}';
    return r2_str_new(vm, out, (uint32_t)(at - out));
}

static r2_str *value_text(r2_vm *vm, r2_val v, int depth) {
    char buf[160];
    int n = 0, dim = r2_vec_dim(v.type);
    switch (v.type) {
        case R2_NIL:   return r2_str_from_cstr(vm, "nil");
        case R2_BOOL:  return r2_str_from_cstr(vm, v.i ? "true" : "false");
        case R2_INT:   sprintf(buf, "%d", (int)v.i); break;
        case R2_FLOAT: float_text(buf, v.f); break;
        case R2_STR:   return (r2_str *)v.obj;
        case R2_LIST:
        case R2_MAP:   return items_text(vm, v, depth);
        case R2_FN:
            if (v.obj->type == OBJ_NATIVE) {
                sprintf(buf, "<builtin %s>", ((r2_native *)v.obj)->def->name);
            } else {
                snprintf(buf, sizeof(buf), "<func %s>", ((r2_closure *)v.obj)->proto->name->data);
            }
            break;
        default:
            n = sprintf(buf, "vec%d(", dim);
            for (int k = 0; k < dim; k++) {
                n += float_text(buf + n, v.v[k]);
                n += sprintf(buf + n, k + 1 < dim ? ", " : ")");
            }
    }
    return r2_str_from_cstr(vm, buf);
}

r2_str *r2_val_to_str(r2_vm *vm, r2_val v) {
    return value_text(vm, v, 0);
}

/* ---- Bytecode Execution ---- */

/* Whether argv has the arguments a built-in takes (r2_builtin). Every call of
 * one comes through here, so they are only counted for an error. */
static bool args_fit(r2_vm *vm, const r2_builtin *def, int argc, const r2_val *argv) {
    if (!def->args) return true;
    int fit = 0;
    for (; fit < argc && def->args[fit]; fit++) {
        char want = def->args[fit], have = "-bif234slm-"[argv[fit].type];
        if (want == have || want == '*') continue;
        bool or_nil = want == 'I' || want == 'S';
        if (!or_nil || (argv[fit].type != R2_NIL && have != (want | 0x20))) break;
    }
    if (fit == argc && !def->args[fit]) return true;
    int count = (int)strlen(def->args);
    if (argc != count) return r2_error(vm, "%s expects %d args, got %d", def->name, count, argc);
    if (!def->expected) return r2_error(vm, "%s: wrong argument type", def->name);
    return r2_error(vm, "%s(): expected %s", def->name, def->expected);
}

static bool call_value(r2_vm *vm, r2_val callee, int argc) {
    if (callee.type != R2_FN) return r2_error(vm, "cannot call non-function");
    r2_val *args = vm->sp - argc;
    if (callee.obj->type == OBJ_NATIVE) {
        const r2_builtin *def = ((r2_native *)callee.obj)->def;
        if (!args_fit(vm, def, argc, args)) return false;
        r2_val res = def->fn(vm, args);
        args[-1] = res;
        vm->sp = args;
        return !vm->has_error;
    }
    r2_closure *cl = (r2_closure *)callee.obj;
    const r2_proto *p = cl->proto;
    if (argc != p->arity)
        return r2_error(vm, "%s expects %d args, got %d", p->name->data, (int)p->arity, argc);
    if (vm->frame_count >= R2_FRAMES_MAX) return r2_error(vm, "stack overflow");
    vm->frames[vm->frame_count++] = (r2_frame){cl, p->code, args - 1};
    return true;
}

static inline float apply(r2_opcode op, float x, float y) {
    return op == OP_ADD ? x + y : op == OP_SUB ? x - y : op == OP_MUL ? x * y : x / y;
}

/* These leave the result of a op b in a. */

/* + - * /: two of one type, or a vector and a float. */
static bool arithmetic(r2_vm *vm, r2_opcode op, r2_val *a, const r2_val *b) {
    if (a->type == R2_INT && b->type == R2_INT) {
        uint32_t x = (uint32_t)a->i, y = (uint32_t)b->i;
        if (op == OP_DIV && !y) return r2_error(vm, "division by zero");
        a->i = (int32_t)(op == OP_ADD ? x + y : op == OP_SUB ? x - y : op == OP_MUL ? x * y :
                         b->i == -1 ? 0 - x : (uint32_t)(a->i / b->i)); /* INT_MIN / -1 wraps */
        return true;
    }
    if (a->type == R2_FLOAT && b->type == R2_FLOAT && (op != OP_DIV || b->f != 0.0f)) {
        a->f = apply(op, a->f, b->f);
        return true;
    }
    int da = r2_vec_dim(a->type), db = r2_vec_dim(b->type), dim = da ? da : db;
    bool fa = a->type == R2_FLOAT, fb = b->type == R2_FLOAT;
    if (!((fa && fb) || (da && da == db && op != OP_DIV) || (da && fb && op >= OP_MUL) ||
          (fa && db && op == OP_MUL)))
        return r2_error(vm, "type mismatch in '%c'", "+-*/"[op - OP_ADD]);
    if (op == OP_DIV && b->f == 0.0f) return r2_error(vm, "division by zero");
    float first = a->f;
    if (db) a->type = b->type;
    for (int k = 0; k < dim; k++) {
        a->v[k] = apply(op, da ? a->v[k] : first, b->v[db ? k : 0]);
    }
    return true;
}

/* + of two strings or two lists. */
static bool concat(r2_vm *vm, r2_val *a, const r2_val *b) {
    if (a->type == R2_STR) {
        r2_str *sa = (r2_str *)a->obj, *sb = (r2_str *)b->obj;
        *a = r2_str_val(join(vm, sa->data, sa->len, sb->data, sb->len));
        return !vm->has_error;
    }
    r2_list *la = (r2_list *)a->obj, *lb = (r2_list *)b->obj;
    if ((uint64_t)la->len + lb->len > 0x0FFFFFFFu) return r2_error(vm, "list too large");
    r2_list *l = r2_list_new(vm, la->len + lb->len);
    if (!l) return false;
    if (la->len) memcpy(l->items, la->items, la->len * sizeof(r2_val));
    if (lb->len) memcpy(l->items + la->len, lb->items, lb->len * sizeof(r2_val));
    l->len = la->len + lb->len;
    *a = R2_VOBJ(R2_LIST, l);
    return true;
}

/* The item a list index names, or NULL with an error. */
static r2_val *list_item(r2_vm *vm, const r2_val *list, const r2_val *idx) {
    r2_list *l = (r2_list *)list->obj;
    if (idx->type != R2_INT) r2_error(vm, "list index must be int");
    else if (idx->i < 0 || (uint32_t)idx->i >= l->len) r2_error(vm, "list index out of bounds");
    else return &l->items[idx->i];
    return NULL;
}

static bool get_index(r2_vm *vm, r2_val *a, const r2_val *idx) {
    if (a->type == R2_LIST) {
        r2_val *item = list_item(vm, a, idx);
        if (item) *a = *item;
        return item != NULL;
    }
    if (a->type == R2_MAP) {
        if (idx->type != R2_STR) return r2_error(vm, "map key must be string");
        if (!r2_map_get((r2_map *)a->obj, (r2_str *)idx->obj, a)) *a = R2_VNIL();
        return true;
    }
    if (a->type != R2_STR) return r2_error(vm, "value is not indexable");
    const r2_str *s = (r2_str *)a->obj;
    if (idx->type != R2_INT) return r2_error(vm, "string index must be int");
    if (idx->i < 0 || (uint32_t)idx->i >= s->len) return r2_error(vm, "string index out of bounds");
    *a = R2_VINT((unsigned char)s->data[idx->i]);
    return true;
}

static bool set_index(r2_vm *vm, const r2_val *obj, const r2_val *idx, const r2_val *val) {
    if (obj->type == R2_LIST) {
        r2_val *item = list_item(vm, obj, idx);
        if (item) *item = *val;
        return item != NULL;
    }
    if (obj->type != R2_MAP)
        return r2_error(vm, obj->type == R2_STR ? "string is immutable" : "value is not indexable");
    if (idx->type != R2_STR) return r2_error(vm, "map key must be string");
    r2_map_set(vm, (r2_map *)obj->obj, (r2_str *)idx->obj, *val);
    return !vm->has_error;
}

static bool in_order(r2_vm *vm, r2_opcode op, r2_val *a, const r2_val *b) {
    bool less, same, more;
    if (a->type != b->type) return r2_error(vm, "type mismatch in comparison");
    if (a->type == R2_INT) {
        less = a->i < b->i;
        same = a->i == b->i;
        more = a->i > b->i;
    } else if (a->type == R2_FLOAT) {
        less = a->f < b->f;
        same = a->f == b->f;
        more = a->f > b->f;
    } else if (a->type == R2_STR) {
        r2_str *sa = (r2_str *)a->obj, *sb = (r2_str *)b->obj;
        int cmp = memcmp(sa->data, sb->data, sa->len < sb->len ? sa->len : sb->len);
        less = cmp < 0 || (cmp == 0 && sa->len < sb->len);
        same = cmp == 0 && sa->len == sb->len;
        more = !less && !same;
    } else {
        return r2_error(vm, "values are not orderable");
    }
    *a = R2_VBOOL(op == OP_LT ? less : op == OP_GT ? more : same || (op == OP_LE ? less : more));
    return true;
}

static bool bitwise(r2_vm *vm, r2_opcode op, r2_val *a, const r2_val *b) {
    if (a->type != R2_INT || b->type != R2_INT) return r2_error(vm, "bitwise op requires int");
    uint32_t x = (uint32_t)a->i, y = (uint32_t)b->i;
    switch (op) {
        case OP_BITAND: x &= y; break;
        case OP_BITOR:  x |= y; break;
        case OP_BITXOR: x ^= y; break;
        case OP_SHL:    x = y < 32 ? x << y : 0; break;
        default:        x = (uint32_t)(a->i >> (y < 32 ? y : 31)); break;
    }
    a->i = (int32_t)x;
    return true;
}

static bool modulo(r2_vm *vm, r2_val *a, const r2_val *b) {
    if (a->type != R2_INT || b->type != R2_INT) return r2_error(vm, "'%%' requires int");
    if (b->i == 0) return r2_error(vm, "modulo by zero");
    a->i = b->i == -1 ? 0 : a->i % b->i;
    return true;
}

static bool binary(r2_vm *vm, r2_opcode op, r2_val *a, const r2_val *b) {
    switch (op) {
        case OP_GET_INDEX:
            return get_index(vm, a, b);
        case OP_ADD:
            if (a->type == b->type && (a->type == R2_STR || a->type == R2_LIST))
                return concat(vm, a, b);
            return arithmetic(vm, op, a, b);
        case OP_SUB: case OP_MUL: case OP_DIV:
            return arithmetic(vm, op, a, b);
        case OP_MOD:
            return modulo(vm, a, b);
        case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR:
            return bitwise(vm, op, a, b);
        case OP_EQ: case OP_NEQ:
            *a = R2_VBOOL(r2_val_eq(*a, *b) == (op == OP_EQ));
            return true;
        default:
            return in_order(vm, op, a, b);
    }
}

static bool negate(r2_vm *vm, r2_val *v) {
    if (v->type == R2_INT) {
        *v = R2_VINT(0 - (uint32_t)v->i);
        return true;
    }
    int dim = v->type == R2_FLOAT ? 1 : r2_vec_dim(v->type);
    if (!dim) return r2_error(vm, "bad unary '-' operand");
    for (int k = 0; k < dim; k++) v->v[k] = -v->v[k];
    return true;
}

static bool run_vm(r2_vm *vm) {
    uint32_t poll_tick = 0;

#define NEED(n) do { \
    if (vm->sp - frame->slots < (ptrdiff_t)(n)) return r2_error(vm, "value stack underflow"); \
} while (0)
#define PUSH(v) do { \
    if (vm->sp >= vm->stack + R2_STACK_MAX) return r2_error(vm, "value stack overflow"); \
    *vm->sp = (v); \
    vm->sp++; \
} while (0)
#define POP() (*--vm->sp)
#define PEEK(n) (*(vm->sp - 1 - (n)))
/* A program cannot go on without a loop or a call. */
#define POLL() do { \
    if (!(++poll_tick & 255u) && vm->poll_fn()) return r2_error(vm, "stopped"); \
} while (0)

    while (vm->frame_count > 0) {
        r2_frame *frame = &vm->frames[vm->frame_count - 1];
        r2_closure *fn = frame->closure;
        r2_opcode op = (r2_opcode)frame->ip->op;
        uint32_t arg = frame->ip++->arg;
        vm->settled = vm->objects;

        switch (op) {
            case OP_NIL:   PUSH(R2_VNIL()); break;
            case OP_TRUE:  PUSH(R2_VBOOL(1)); break;
            case OP_FALSE: PUSH(R2_VBOOL(0)); break;
            case OP_CONST: PUSH(fn->proto->consts[arg]); break;
            case OP_POP:
                NEED(1);
                vm->sp--;
                break;
            case OP_DUP2:
                NEED(2);
                PUSH(PEEK(1));
                PUSH(PEEK(1));
                break;
            case OP_GET_LOCAL:
                if (frame->slots + arg >= vm->sp) return r2_error(vm, "invalid local slot");
                PUSH(frame->slots[arg]);
                break;
            case OP_SET_LOCAL:
                if (frame->slots + arg >= vm->sp) return r2_error(vm, "invalid local slot");
                frame->slots[arg] = PEEK(0);
                break;
            case OP_GET_UPVAL: PUSH(*fn->upvals[arg]->location); break;
            case OP_SET_UPVAL:
                NEED(1);
                *fn->upvals[arg]->location = PEEK(0);
                break;
            case OP_CLOSE_UPVAL:
                NEED(1);
                close_upvalues(vm, vm->sp - 1);
                vm->sp--;
                break;
            case OP_GET_GLOBAL: PUSH(vm->globals[arg].val); break;
            case OP_SET_GLOBAL:
                NEED(1);
                if (arg < vm->builtin_count) return r2_error(vm, "cannot reassign builtin");
                vm->globals[arg].val = PEEK(0);
                break;
            case OP_LIST: {
                NEED(arg);
                r2_list *l = r2_list_new(vm, arg);
                if (!l) return false;
                vm->sp -= arg;
                if (arg) memcpy(l->items, vm->sp, arg * sizeof(r2_val));
                l->len = arg;
                PUSH(R2_VOBJ(R2_LIST, l));
                break;
            }
            case OP_MAP: {
                NEED(arg * 2);
                r2_val map = R2_VOBJ(R2_MAP, r2_map_new(vm));
                if (!map.obj) return false;
                r2_val *pairs = vm->sp - arg * 2;
                for (uint32_t i = 0; i < arg; i++) {
                    if (!set_index(vm, &map, &pairs[i * 2], &pairs[i * 2 + 1])) return false;
                }
                vm->sp = pairs;
                PUSH(map);
                break;
            }
            case OP_SET_INDEX:
                NEED(3);
                if (!set_index(vm, &PEEK(2), &PEEK(1), &PEEK(0))) return false;
                PEEK(2) = PEEK(0);
                vm->sp -= 2;
                break;
            case OP_GET_VEC: {
                NEED(1);
                uint32_t dim = (uint32_t)r2_vec_dim(PEEK(0).type);
                if (!dim) return r2_error(vm, "component access only allowed on vec2/vec3/vec4");
                if (arg >= dim) return r2_error(vm, "vector has no such component");
                PEEK(0) = R2_VFLT(PEEK(0).v[arg]);
                break;
            }
            case OP_NEG:
                NEED(1);
                if (!negate(vm, &PEEK(0))) return false;
                break;
            case OP_NOT:
                NEED(1);
                PEEK(0) = R2_VBOOL(!truthy(PEEK(0)));
                break;
            case OP_BITNOT:
                NEED(1);
                if (PEEK(0).type != R2_INT) return r2_error(vm, "'~' requires int");
                PEEK(0).i = ~PEEK(0).i;
                break;
            case OP_GET_INDEX:
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
            case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR:
            case OP_EQ: case OP_NEQ: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
                NEED(2);
                if (!binary(vm, op, &PEEK(1), &PEEK(0))) return false;
                vm->sp--;
                break;
            case OP_JUMP: frame->ip += arg; break;
            case OP_JUMP_FALSE:
                NEED(1);
                if (!truthy(POP())) frame->ip += arg;
                break;
            case OP_JUMP_FALSE_PEEK:
            case OP_JUMP_TRUE_PEEK: {
                bool want = op == OP_JUMP_TRUE_PEEK;
                NEED(1);
                if (truthy(PEEK(0)) != want) break;
                PEEK(0) = R2_VBOOL(want);
                frame->ip += arg;
                break;
            }
            case OP_LOOP:
                frame->ip -= arg;
                POLL();
                break;
            case OP_FOR_INIT:
                NEED(1);
                if (PEEK(0).type != R2_LIST) return r2_error(vm, "'for' requires a list");
                PUSH(R2_VINT(0));
                break;
            case OP_FOR_NEXT: {
                NEED(2);
                if (PEEK(1).type != R2_LIST || PEEK(0).type != R2_INT)
                    return r2_error(vm, "corrupt loop state");
                r2_list *l = (r2_list *)PEEK(1).obj;
                uint32_t i = (uint32_t)PEEK(0).i++;
                if (i < l->len) PUSH(l->items[i]);
                else frame->ip += arg;
                break;
            }
            case OP_CLOSURE: {
                r2_proto *sub = (r2_proto *)fn->proto->consts[arg].obj;
                r2_closure *cl = r2_closure_new(vm, sub);
                if (!cl) return false;
                for (uint8_t i = 0; i < sub->upval_count; i++) {
                    r2_val *local = frame->slots + sub->upvals[i].index;
                    if (!sub->upvals[i].is_local) cl->upvals[i] = fn->upvals[sub->upvals[i].index];
                    else if (local >= vm->sp) return r2_error(vm, "invalid upvalue local slot");
                    else cl->upvals[i] = capture_upvalue(vm, local);
                    if (!cl->upvals[i]) return false;
                }
                PUSH(R2_VOBJ(R2_FN, cl));
                break;
            }
            case OP_CALL:
                NEED(arg + 1);
                POLL();
                if (!call_value(vm, PEEK(arg), (int)arg)) return false;
                break;
            case OP_RETURN: {
                NEED(1);
                r2_val res = POP();
                close_upvalues(vm, frame->slots);
                vm->frame_count--;
                vm->sp = frame->slots;
                PUSH(res);
                break;
            }
        }
    }
    return true;

#undef NEED
#undef PUSH
#undef POP
#undef PEEK
#undef POLL
}

bool r2_vm_run(r2_vm *vm, r2_val fn) {
    *vm->sp++ = fn;
    bool ok = call_value(vm, fn, 0) && run_vm(vm);
    close_upvalues(vm, vm->stack);
    vm->frame_count = 0;
    vm->sp = vm->stack;
    return ok;
}

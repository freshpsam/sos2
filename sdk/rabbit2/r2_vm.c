/* Rabbit2 bytecode virtual machine, value objects, and mark-sweep GC. */
#include "r2_internal.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R2_GC_INITIAL (256u * 1024u)
#define R2_INT_MIN    (-2147483647 - 1)

/* ---- Memory & GC ---- */

void *r2_realloc(r2_vm *vm, void *ptr, size_t old_size, size_t new_size) {
    if (new_size > old_size) {
        vm->bytes_allocated += new_size - old_size;
    } else if (old_size > new_size) {
        size_t delta = old_size - new_size;
        vm->bytes_allocated = vm->bytes_allocated > delta ? vm->bytes_allocated - delta : 0;
    }
    if (new_size > old_size && !vm->gc_paused && vm->bytes_allocated > vm->next_gc) {
        r2_gc_collect(vm);
    }
    if (new_size == 0) {
        free(ptr);
        return NULL;
    }
    void *res = realloc(ptr, new_size);
    if (!res) {
        if (!vm->gc_paused) {
            r2_gc_collect(vm);
            res = realloc(ptr, new_size);
        }
        if (!res) {
            r2_error(vm, "out of memory");
        }
    }
    return res;
}

static r2_obj *alloc_obj(r2_vm *vm, size_t size, r2_obj_type type) {
    r2_obj *obj = (r2_obj *)r2_realloc(vm, NULL, 0, size);
    if (!obj) return NULL;
    memset(obj, 0, size);
    obj->type = (uint8_t)type;
    obj->marked = 0;
    obj->next = vm->objects;
    vm->objects = obj;
    return obj;
}

void r2_gc_push(r2_vm *vm, r2_val v) {
    if (vm->ntroot < R2_TROOTS_MAX) {
        vm->troots[vm->ntroot++] = v;
    } else {
        r2_error(vm, "gc root overflow");
    }
}

void r2_gc_pop(r2_vm *vm, int count) {
    if (count <= 0) return;
    vm->ntroot = count >= vm->ntroot ? 0 : vm->ntroot - count;
}

/* Explicit worklist mark to avoid C stack overflow on deep object graphs. */
typedef struct {
    r2_obj **items;
    size_t len;
    size_t cap;
    bool oom;
} mark_stack_t;

static void ms_push(mark_stack_t *ms, r2_obj *obj) {
    if (!obj || obj->marked || ms->oom) return;
    obj->marked = 1;
    if (ms->len == ms->cap) {
        size_t ncap = ms->cap ? ms->cap * 2 : 128;
        r2_obj **nitems = (r2_obj **)realloc(ms->items, ncap * sizeof(*nitems));
        if (!nitems) {
            ms->oom = true;
            return;
        }
        ms->items = nitems;
        ms->cap = ncap;
    }
    ms->items[ms->len++] = obj;
}

static void ms_push_val(mark_stack_t *ms, r2_val v) {
    if (v.type >= R2_STR && v.obj) {
        ms_push(ms, v.obj);
    }
}

static void free_obj(r2_vm *vm, r2_obj *obj) {
    switch ((r2_obj_type)obj->type) {
        case OBJ_STR: {
            r2_str *s = (r2_str *)obj;
            r2_realloc(vm, s, sizeof(r2_str) + s->len + 1, 0);
            break;
        }
        case OBJ_LIST: {
            r2_list *l = (r2_list *)obj;
            r2_realloc(vm, l->items, l->cap * sizeof(r2_val), 0);
            r2_realloc(vm, l, sizeof(r2_list), 0);
            break;
        }
        case OBJ_MAP: {
            r2_map *m = (r2_map *)obj;
            r2_realloc(vm, m->entries, m->cap * sizeof(r2_map_entry), 0);
            r2_realloc(vm, m, sizeof(r2_map), 0);
            break;
        }
        case OBJ_PROTO: {
            r2_proto *p = (r2_proto *)obj;
            r2_realloc(vm, p->code, p->code_cap * sizeof(uint8_t), 0);
            r2_realloc(vm, p->lines, p->code_cap * sizeof(uint32_t), 0);
            r2_realloc(vm, p->consts, p->const_cap * sizeof(r2_val), 0);
            r2_realloc(vm, p->upvals, (size_t)p->upval_count * sizeof(r2_upval_desc), 0);
            r2_realloc(vm, p, sizeof(r2_proto), 0);
            break;
        }
        case OBJ_CLOSURE: {
            r2_closure *c = (r2_closure *)obj;
            r2_realloc(vm, c->upvals, (size_t)c->upval_count * sizeof(r2_upvalue *), 0);
            r2_realloc(vm, c, sizeof(r2_closure), 0);
            break;
        }
        case OBJ_UPVALUE:
            r2_realloc(vm, obj, sizeof(r2_upvalue), 0);
            break;
        case OBJ_NATIVE:
            r2_realloc(vm, obj, sizeof(r2_native), 0);
            break;
    }
}

void r2_gc_collect(r2_vm *vm) {
    if (vm->gc_paused) return;
    vm->gc_paused++;

    mark_stack_t ms = {0};

    for (r2_val *slot = vm->stack; slot < vm->sp; slot++) {
        ms_push_val(&ms, *slot);
    }
    for (int i = 0; i < vm->frame_count; i++) {
        ms_push(&ms, (r2_obj *)vm->frames[i].closure);
    }
    for (r2_upvalue *uv = vm->open_upvals; uv; uv = uv->next_open) {
        ms_push(&ms, (r2_obj *)uv);
    }
    for (uint32_t i = 0; i < vm->global_count; i++) {
        ms_push_val(&ms, vm->globals[i]);
        ms_push(&ms, (r2_obj *)vm->global_names[i]);
    }
    for (int i = 0; i < vm->ntroot; i++) {
        ms_push_val(&ms, vm->troots[i]);
    }

    while (ms.len > 0 && !ms.oom) {
        r2_obj *obj = ms.items[--ms.len];
        switch ((r2_obj_type)obj->type) {
            case OBJ_STR:
            case OBJ_NATIVE:
                break;
            case OBJ_UPVALUE:
                ms_push_val(&ms, ((r2_upvalue *)obj)->closed);
                break;
            case OBJ_LIST: {
                r2_list *l = (r2_list *)obj;
                for (uint32_t i = 0; i < l->len; i++) {
                    ms_push_val(&ms, l->items[i]);
                }
                break;
            }
            case OBJ_MAP: {
                r2_map *m = (r2_map *)obj;
                for (uint32_t i = 0; i < m->cap; i++) {
                    r2_str *k = m->entries[i].key;
                    if (k && k != R2_MAP_TOMBSTONE) {
                        ms_push(&ms, (r2_obj *)k);
                        ms_push_val(&ms, m->entries[i].val);
                    }
                }
                break;
            }
            case OBJ_PROTO: {
                r2_proto *p = (r2_proto *)obj;
                ms_push(&ms, (r2_obj *)p->name);
                ms_push(&ms, (r2_obj *)p->file);
                for (uint32_t i = 0; i < p->const_len; i++) {
                    ms_push_val(&ms, p->consts[i]);
                }
                break;
            }
            case OBJ_CLOSURE: {
                r2_closure *c = (r2_closure *)obj;
                ms_push(&ms, (r2_obj *)c->proto);
                for (uint8_t i = 0; i < c->upval_count; i++) {
                    ms_push(&ms, (r2_obj *)c->upvals[i]);
                }
                break;
            }
        }
    }
    free(ms.items);

    /* Sweep unmarked objects, unless marking hit OOM (then keep everything alive). */
    if (ms.oom) {
        for (r2_obj *o = vm->objects; o; o = o->next) o->marked = 0;
    } else {
        r2_obj **cur = &vm->objects;
        while (*cur) {
            r2_obj *o = *cur;
            if (o->marked) {
                o->marked = 0;
                cur = &o->next;
            } else {
                *cur = o->next;
                free_obj(vm, o);
            }
        }
    }

    size_t next = vm->bytes_allocated * 2;
    vm->next_gc = next < R2_GC_INITIAL ? R2_GC_INITIAL : next;
    vm->gc_paused--;
}

/* ---- VM Lifecycle & Errors ---- */

void r2_vm_init(r2_vm *vm) {
    memset(vm, 0, sizeof(*vm));
    vm->sp = vm->stack;
    vm->next_gc = R2_GC_INITIAL;
    vm->rng_state = 0x853c49e6748fea9bull;
}

void r2_vm_free(r2_vm *vm) {
    vm->gc_paused = 1;
    r2_obj *o = vm->objects;
    while (o) {
        r2_obj *next = o->next;
        free_obj(vm, o);
        o = next;
    }
    vm->objects = NULL;
    free(vm->globals);
    free(vm->global_names);
    vm->globals = NULL;
    vm->global_names = NULL;
    vm->global_count = vm->global_cap = 0;
}

void r2_clear_error(r2_vm *vm) {
    vm->has_error = false;
    vm->error[0] = '\0';
    vm->trace[0] = '\0';
}

void r2_error(r2_vm *vm, const char *fmt, ...) {
    if (vm->has_error) return;
    vm->has_error = true;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(vm->error, sizeof(vm->error), fmt, ap);
    va_end(ap);

    size_t pos = 0;
    vm->trace[0] = '\0';
    for (int i = vm->frame_count - 1; i >= 0 && pos + 64 < sizeof(vm->trace); i--) {
        r2_frame *f = &vm->frames[i];
        r2_proto *p = f->closure->proto;
        uint32_t line = 0;
        if (p->code && p->lines && f->ip > p->code) {
            size_t off = (size_t)(f->ip - p->code) - 1;
            if (off < p->code_len) line = p->lines[off];
        }
        const char *file = p->file ? p->file->data : "<script>";
        const char *fn = p->name ? p->name->data : "<anon>";
        int n = snprintf(vm->trace + pos, sizeof(vm->trace) - pos,
                         "  at %s:%u in %s\n", file, (unsigned)line, fn);
        if (n < 0 || (size_t)n >= sizeof(vm->trace) - pos) break;
        pos += (size_t)n;
    }
}

/* ---- Strings ---- */

uint32_t r2_hash_bytes(const char *data, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; i++) {
        h ^= (uint8_t)data[i];
        h *= 16777619u;
    }
    return h;
}

r2_str *r2_str_new(r2_vm *vm, const char *data, uint32_t len) {
    r2_str *s = (r2_str *)alloc_obj(vm, sizeof(r2_str) + len + 1, OBJ_STR);
    if (!s) return NULL;
    s->len = len;
    s->hash = r2_hash_bytes(data, len);
    if (len && data) memcpy(s->data, data, len);
    s->data[len] = '\0';
    return s;
}

r2_str *r2_str_from_cstr(r2_vm *vm, const char *cstr) {
    return r2_str_new(vm, cstr ? cstr : "", cstr ? (uint32_t)strlen(cstr) : 0);
}

r2_str *r2_str_concat(r2_vm *vm, r2_str *a, r2_str *b) {
    if (a->len > UINT32_MAX - b->len - 1) {
        r2_error(vm, "string too long");
        return NULL;
    }
    r2_gc_push(vm, R2_VOBJ(R2_STR, a));
    r2_gc_push(vm, R2_VOBJ(R2_STR, b));
    uint32_t total = a->len + b->len;
    r2_str *s = (r2_str *)alloc_obj(vm, sizeof(r2_str) + total + 1, OBJ_STR);
    r2_gc_pop(vm, 2);
    if (!s) return NULL;
    if (a->len) memcpy(s->data, a->data, a->len);
    if (b->len) memcpy(s->data + a->len, b->data, b->len);
    s->data[total] = '\0';
    s->len = total;
    s->hash = r2_hash_bytes(s->data, total);
    return s;
}

bool r2_str_eq(const r2_str *a, const r2_str *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    return a->len == b->len && a->hash == b->hash &&
           (a->len == 0 || memcmp(a->data, b->data, a->len) == 0);
}

/* ---- Lists ---- */

r2_list *r2_list_new(r2_vm *vm, uint32_t cap) {
    r2_list *l = (r2_list *)alloc_obj(vm, sizeof(r2_list), OBJ_LIST);
    if (!l) return NULL;
    if (cap > 0) {
        r2_gc_push(vm, R2_VOBJ(R2_LIST, l));
        l->items = (r2_val *)r2_realloc(vm, NULL, 0, cap * sizeof(r2_val));
        r2_gc_pop(vm, 1);
        if (!l->items) return NULL;
        l->cap = cap;
    }
    return l;
}

void r2_list_push(r2_vm *vm, r2_list *list, r2_val v) {
    if (list->len == list->cap) {
        uint32_t ncap = list->cap ? list->cap * 2 : 8;
        r2_gc_push(vm, R2_VOBJ(R2_LIST, list));
        r2_gc_push(vm, v);
        r2_val *nitems = (r2_val *)r2_realloc(vm, list->items,
                                              list->cap * sizeof(r2_val),
                                              ncap * sizeof(r2_val));
        r2_gc_pop(vm, 2);
        if (!nitems) return;
        list->items = nitems;
        list->cap = ncap;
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
                   (len == 0 || memcmp(e->key->data, key, len) == 0)) {
            return e;
        }
        idx = (idx + 1) & mask;
    }
}

static void map_grow(r2_vm *vm, r2_map *map, uint32_t ncap) {
    r2_gc_push(vm, R2_VOBJ(R2_MAP, map));
    r2_map_entry *ne = (r2_map_entry *)r2_realloc(vm, NULL, 0, ncap * sizeof(r2_map_entry));
    r2_gc_pop(vm, 1);
    if (!ne) return;
    memset(ne, 0, ncap * sizeof(r2_map_entry));
    uint32_t count = 0;
    for (uint32_t i = 0; i < map->cap; i++) {
        r2_map_entry *e = &map->entries[i];
        if (e->key && e->key != R2_MAP_TOMBSTONE) {
            r2_map_entry *dst = map_find_slot(ne, ncap, e->key->data, e->key->len, e->key->hash);
            dst->key = e->key;
            dst->val = e->val;
            count++;
        }
    }
    r2_realloc(vm, map->entries, map->cap * sizeof(r2_map_entry), 0);
    map->entries = ne;
    map->cap = ncap;
    map->count = count;
    map->used = count;
}

bool r2_map_get(const r2_map *map, const r2_str *key, r2_val *out) {
    if (!map || map->count == 0 || !key) return false;
    r2_map_entry *e = map_find_slot(map->entries, map->cap, key->data, key->len, key->hash);
    if (!e->key || e->key == R2_MAP_TOMBSTONE) return false;
    if (out) *out = e->val;
    return true;
}

bool r2_map_get_cstr(const r2_map *map, const char *key, r2_val *out) {
    if (!map || map->count == 0 || !key) return false;
    uint32_t len = (uint32_t)strlen(key);
    uint32_t hash = r2_hash_bytes(key, len);
    r2_map_entry *e = map_find_slot(map->entries, map->cap, key, len, hash);
    if (!e->key || e->key == R2_MAP_TOMBSTONE) return false;
    if (out) *out = e->val;
    return true;
}

void r2_map_set(r2_vm *vm, r2_map *map, r2_str *key, r2_val val) {
    if ((map->used + 1) * 4 >= map->cap * 3) {
        uint32_t ncap = map->cap ? map->cap * 2 : 8;
        if (map->count * 4 < map->cap && map->cap >= 16) ncap = map->cap; /* reclaim tombstones */
        r2_gc_push(vm, R2_VOBJ(R2_STR, key));
        r2_gc_push(vm, val);
        map_grow(vm, map, ncap);
        r2_gc_pop(vm, 2);
        if (vm->has_error) return;
    }
    r2_map_entry *e = map_find_slot(map->entries, map->cap, key->data, key->len, key->hash);
    if (!e->key) {
        map->count++;
        map->used++;
    } else if (e->key == R2_MAP_TOMBSTONE) {
        map->count++;
    }
    e->key = key;
    e->val = val;
}

void r2_map_set_cstr(r2_vm *vm, r2_map *map, const char *key, r2_val val) {
    r2_gc_push(vm, R2_VOBJ(R2_MAP, map));
    r2_gc_push(vm, val);
    r2_str *k = r2_str_from_cstr(vm, key);
    r2_gc_pop(vm, 2);
    if (!k) return;
    r2_map_set(vm, map, k, val);
}

bool r2_map_del(r2_map *map, const r2_str *key) {
    if (!map || map->count == 0 || !key) return false;
    r2_map_entry *e = map_find_slot(map->entries, map->cap, key->data, key->len, key->hash);
    if (!e->key || e->key == R2_MAP_TOMBSTONE) return false;
    e->key = R2_MAP_TOMBSTONE;
    e->val = R2_VNIL();
    map->count--;
    return true;
}

/* ---- Protos, Closures, Upvalues, Natives ---- */

r2_proto *r2_proto_new(r2_vm *vm, r2_str *name, r2_str *file) {
    if (name) r2_gc_push(vm, R2_VOBJ(R2_STR, name));
    if (file) r2_gc_push(vm, R2_VOBJ(R2_STR, file));
    r2_proto *p = (r2_proto *)alloc_obj(vm, sizeof(r2_proto), OBJ_PROTO);
    if (file) r2_gc_pop(vm, 1);
    if (name) r2_gc_pop(vm, 1);
    if (!p) return NULL;
    p->name = name;
    p->file = file;
    return p;
}

r2_closure *r2_closure_new(r2_vm *vm, r2_proto *proto) {
    r2_gc_push(vm, R2_VOBJ(R2_STR, proto));
    r2_closure *c = (r2_closure *)alloc_obj(vm, sizeof(r2_closure), OBJ_CLOSURE);
    if (!c) {
        r2_gc_pop(vm, 1);
        return NULL;
    }
    c->proto = proto;
    c->upval_count = proto->upval_count;
    if (proto->upval_count > 0) {
        r2_gc_push(vm, R2_VOBJ(R2_FN, c));
        c->upvals = (r2_upvalue **)r2_realloc(vm, NULL, 0,
                                              (size_t)proto->upval_count * sizeof(r2_upvalue *));
        r2_gc_pop(vm, 1);
        if (!c->upvals) {
            r2_gc_pop(vm, 1);
            return NULL;
        }
        memset(c->upvals, 0, (size_t)proto->upval_count * sizeof(r2_upvalue *));
    }
    r2_gc_pop(vm, 1);
    return c;
}

r2_native *r2_native_new(r2_vm *vm, const char *name, r2_native_fn fn, int8_t arity) {
    r2_native *n = (r2_native *)alloc_obj(vm, sizeof(r2_native), OBJ_NATIVE);
    if (!n) return NULL;
    n->name = name;
    n->fn = fn;
    n->arity = arity;
    return n;
}

static r2_upvalue *capture_upvalue(r2_vm *vm, r2_val *local) {
    r2_upvalue *prev = NULL;
    r2_upvalue *cur = vm->open_upvals;
    while (cur && cur->location > local) {
        prev = cur;
        cur = cur->next_open;
    }
    if (cur && cur->location == local) return cur;
    r2_upvalue *uv = (r2_upvalue *)alloc_obj(vm, sizeof(r2_upvalue), OBJ_UPVALUE);
    if (!uv) return NULL;
    uv->location = local;
    uv->closed = R2_VNIL();
    uv->next_open = cur;
    if (prev) prev->next_open = uv;
    else vm->open_upvals = uv;
    return uv;
}

static void close_upvalues(r2_vm *vm, r2_val *last) {
    while (vm->open_upvals && vm->open_upvals->location >= last) {
        r2_upvalue *uv = vm->open_upvals;
        uv->closed = *uv->location;
        uv->location = &uv->closed;
        vm->open_upvals = uv->next_open;
        uv->next_open = NULL;
    }
}

/* ---- Globals ---- */

int32_t r2_find_global(const r2_vm *vm, const char *name, uint32_t len) {
    uint32_t h = r2_hash_bytes(name, len);
    for (uint32_t i = 0; i < vm->global_count; i++) {
        r2_str *s = vm->global_names[i];
        if (s && s->hash == h && s->len == len && (len == 0 || memcmp(s->data, name, len) == 0)) {
            return (int32_t)i;
        }
    }
    return -1;
}

int32_t r2_add_global(r2_vm *vm, r2_str *name, r2_val val) {
    int32_t existing = r2_find_global(vm, name->data, name->len);
    if (existing >= 0) {
        vm->globals[existing] = val;
        return existing;
    }
    if (vm->global_count >= 65535u) {
        r2_error(vm, "too many globals");
        return -1;
    }
    if (vm->global_count == vm->global_cap) {
        uint32_t ncap = vm->global_cap ? vm->global_cap * 2 : 128;
        r2_gc_push(vm, R2_VOBJ(R2_STR, name));
        r2_gc_push(vm, val);
        r2_val *ng = (r2_val *)realloc(vm->globals, ncap * sizeof(r2_val));
        r2_str **nn = (r2_str **)realloc(vm->global_names, ncap * sizeof(r2_str *));
        r2_gc_pop(vm, 2);
        if (!ng || !nn) {
            if (ng) vm->globals = ng;
            if (nn) vm->global_names = nn;
            r2_error(vm, "out of memory");
            return -1;
        }
        vm->globals = ng;
        vm->global_names = nn;
        vm->global_cap = ncap;
    }
    int32_t idx = (int32_t)vm->global_count++;
    vm->global_names[idx] = name;
    vm->globals[idx] = val;
    return idx;
}

/* ---- Value Operations & Formatting ---- */

bool r2_val_truthy(r2_val v) {
    return v.type != R2_NIL && (v.type != R2_BOOL || v.i != 0);
}

bool r2_val_eq(r2_val a, r2_val b) {
    if (a.type != b.type) return false;
    switch (a.type) {
        case R2_NIL:   return true;
        case R2_BOOL:
        case R2_INT:   return a.i == b.i;
        case R2_FLOAT: return a.f == b.f;
        case R2_VEC2:  return a.v[0] == b.v[0] && a.v[1] == b.v[1];
        case R2_VEC3:  return a.v[0] == b.v[0] && a.v[1] == b.v[1] && a.v[2] == b.v[2];
        case R2_VEC4:  return a.v[0] == b.v[0] && a.v[1] == b.v[1] &&
                              a.v[2] == b.v[2] && a.v[3] == b.v[3];
        case R2_STR:   return r2_str_eq((const r2_str *)a.obj, (const r2_str *)b.obj);
        default:       return a.obj == b.obj;
    }
}

static void fmt_float_str(float f, char *buf, size_t cap) {
    if (isnan(f)) {
        snprintf(buf, cap, "nan");
        return;
    }
    if (isinf(f)) {
        snprintf(buf, cap, f < 0 ? "-inf" : "inf");
        return;
    }
    snprintf(buf, cap, "%.7g", (double)f);
    if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) {
        size_t len = strlen(buf);
        if (len + 2 < cap) {
            buf[len] = '.';
            buf[len + 1] = '0';
            buf[len + 2] = '\0';
        }
    }
    size_t len = strlen(buf);
    if (len + 1 < cap) {
        buf[len] = 'f';
        buf[len + 1] = '\0';
    }
}

static r2_str *val_to_str_depth(r2_vm *vm, r2_val v, int depth) {
    char buf[160];
    switch (v.type) {
        case R2_NIL:   return r2_str_from_cstr(vm, "nil");
        case R2_BOOL:  return r2_str_from_cstr(vm, v.i ? "true" : "false");
        case R2_INT:
            snprintf(buf, sizeof(buf), "%d", (int)v.i);
            return r2_str_from_cstr(vm, buf);
        case R2_FLOAT:
            fmt_float_str(v.f, buf, sizeof(buf));
            return r2_str_from_cstr(vm, buf);
        case R2_VEC2: {
            char a[32], b[32];
            fmt_float_str(v.v[0], a, sizeof(a));
            fmt_float_str(v.v[1], b, sizeof(b));
            snprintf(buf, sizeof(buf), "vec2(%s, %s)", a, b);
            return r2_str_from_cstr(vm, buf);
        }
        case R2_VEC3: {
            char a[32], b[32], c[32];
            fmt_float_str(v.v[0], a, sizeof(a));
            fmt_float_str(v.v[1], b, sizeof(b));
            fmt_float_str(v.v[2], c, sizeof(c));
            snprintf(buf, sizeof(buf), "vec3(%s, %s, %s)", a, b, c);
            return r2_str_from_cstr(vm, buf);
        }
        case R2_VEC4: {
            char a[32], b[32], c[32], d[32];
            fmt_float_str(v.v[0], a, sizeof(a));
            fmt_float_str(v.v[1], b, sizeof(b));
            fmt_float_str(v.v[2], c, sizeof(c));
            fmt_float_str(v.v[3], d, sizeof(d));
            snprintf(buf, sizeof(buf), "vec4(%s, %s, %s, %s)", a, b, c, d);
            return r2_str_from_cstr(vm, buf);
        }
        case R2_STR:
            return (r2_str *)v.obj;
        case R2_FN:
            if (v.obj->type == OBJ_NATIVE) {
                snprintf(buf, sizeof(buf), "<builtin %s>", ((r2_native *)v.obj)->name);
            } else {
                r2_str *nm = ((r2_closure *)v.obj)->proto->name;
                snprintf(buf, sizeof(buf), "<func %s>", nm ? nm->data : "<anon>");
            }
            return r2_str_from_cstr(vm, buf);
        case R2_LIST: {
            if (depth >= 6) return r2_str_from_cstr(vm, "[...]");
            r2_list *l = (r2_list *)v.obj;
            r2_gc_push(vm, v);
            char out[512];
            size_t pos = 0;
            out[pos++] = '[';
            bool trunc = false;
            for (uint32_t i = 0; i < l->len; i++) {
                r2_str *es = val_to_str_depth(vm, l->items[i], depth + 1);
                if (!es) {
                    r2_gc_pop(vm, 1);
                    return NULL;
                }
                bool quote = l->items[i].type == R2_STR;
                size_t need = (i ? 2u : 0u) + (quote ? 2u : 0u) + es->len + 6u;
                if (pos + need >= sizeof(out)) {
                    trunc = true;
                    break;
                }
                if (i) {
                    out[pos++] = ',';
                    out[pos++] = ' ';
                }
                if (quote) out[pos++] = '"';
                memcpy(out + pos, es->data, es->len);
                pos += es->len;
                if (quote) out[pos++] = '"';
            }
            if (trunc) {
                if (pos > 1) {
                    out[pos++] = ',';
                    out[pos++] = ' ';
                }
                memcpy(out + pos, "...", 3);
                pos += 3;
            }
            out[pos++] = ']';
            r2_gc_pop(vm, 1);
            return r2_str_new(vm, out, (uint32_t)pos);
        }
        case R2_MAP: {
            if (depth >= 6) return r2_str_from_cstr(vm, "{...}");
            r2_map *m = (r2_map *)v.obj;
            r2_gc_push(vm, v);
            char out[512];
            size_t pos = 0;
            out[pos++] = '{';
            bool trunc = false;
            uint32_t shown = 0;
            for (uint32_t i = 0; i < m->cap; i++) {
                r2_str *k = m->entries[i].key;
                if (!k || k == R2_MAP_TOMBSTONE) continue;
                r2_str *vs = val_to_str_depth(vm, m->entries[i].val, depth + 1);
                if (!vs) {
                    r2_gc_pop(vm, 1);
                    return NULL;
                }
                bool qv = m->entries[i].val.type == R2_STR;
                size_t need = (shown ? 2u : 0u) + k->len + 4u + (qv ? 2u : 0u) + vs->len + 6u;
                if (pos + need >= sizeof(out)) {
                    trunc = true;
                    break;
                }
                if (shown) {
                    out[pos++] = ',';
                    out[pos++] = ' ';
                }
                out[pos++] = '"';
                memcpy(out + pos, k->data, k->len);
                pos += k->len;
                out[pos++] = '"';
                out[pos++] = ':';
                out[pos++] = ' ';
                if (qv) out[pos++] = '"';
                memcpy(out + pos, vs->data, vs->len);
                pos += vs->len;
                if (qv) out[pos++] = '"';
                shown++;
            }
            if (trunc) {
                if (pos > 1) {
                    out[pos++] = ',';
                    out[pos++] = ' ';
                }
                memcpy(out + pos, "...", 3);
                pos += 3;
            }
            out[pos++] = '}';
            r2_gc_pop(vm, 1);
            return r2_str_new(vm, out, (uint32_t)pos);
        }
    }
    return r2_str_from_cstr(vm, "nil");
}

r2_str *r2_val_to_str(r2_vm *vm, r2_val v) {
    return val_to_str_depth(vm, v, 0);
}

/* ---- Bytecode Execution ---- */

static inline int vec_dim(uint32_t type) {
    return type == R2_VEC2 ? 2 : type == R2_VEC3 ? 3 : type == R2_VEC4 ? 4 : 0;
}

static bool call_value(r2_vm *vm, r2_val callee, int argc) {
    if (callee.type != R2_FN || !callee.obj) {
        r2_error(vm, "cannot call non-function");
        return false;
    }
    if (callee.obj->type == OBJ_NATIVE) {
        r2_native *nat = (r2_native *)callee.obj;
        if (nat->arity >= 0 && argc != nat->arity) {
            r2_error(vm, "%s expects %d args, got %d", nat->name, (int)nat->arity, argc);
            return false;
        }
        r2_val *args = vm->sp - argc;
        r2_val res = nat->fn(vm, argc, args);
        if (vm->has_error) return false;
        vm->sp = args - 1;
        *vm->sp++ = res;
        return true;
    }
    r2_closure *cl = (r2_closure *)callee.obj;
    if (argc != cl->proto->arity) {
        const char *nm = cl->proto->name ? cl->proto->name->data : "<anon>";
        r2_error(vm, "%s expects %d args, got %d", nm, (int)cl->proto->arity, argc);
        return false;
    }
    if (vm->frame_count >= R2_FRAMES_MAX) {
        r2_error(vm, "stack overflow");
        return false;
    }
    r2_frame *f = &vm->frames[vm->frame_count++];
    f->closure = cl;
    f->ip = cl->proto->code;
    f->slots = vm->sp - argc - 1;
    return true;
}

static bool run_vm(r2_vm *vm, int target_frame) {
    uint32_t poll_tick = 0;

#define READ_U8()  (*frame->ip++)
#define READ_U16() (frame->ip += 2, (uint16_t)(((uint16_t)frame->ip[-2] << 8) | frame->ip[-1]))
#define NEED(n) do { \
    if ((size_t)(vm->sp - frame->slots) < (size_t)(n)) { r2_error(vm, "value stack underflow"); return false; } \
} while (0)
#define PUSH(v) do { \
    if (vm->sp >= vm->stack + R2_STACK_MAX) { r2_error(vm, "value stack overflow"); return false; } \
    *vm->sp++ = (v); \
} while (0)
#define POP() (*--vm->sp)
#define PEEK(n) (vm->sp[-1 - (n)])

    while (vm->frame_count > target_frame) {
        r2_frame *frame = &vm->frames[vm->frame_count - 1];
        r2_proto *proto = frame->closure->proto;
        uint8_t op = READ_U8();

        switch ((r2_opcode)op) {
            case OP_NIL:   PUSH(R2_VNIL()); break;
            case OP_TRUE:  PUSH(R2_VBOOL(1)); break;
            case OP_FALSE: PUSH(R2_VBOOL(0)); break;
            case OP_CONST: {
                uint16_t idx = READ_U16();
                PUSH(proto->consts[idx]);
                break;
            }
            case OP_POP:
                NEED(1);
                vm->sp--;
                break;
            case OP_DUP: {
                NEED(1);
                r2_val v = PEEK(0);
                PUSH(v);
                break;
            }
            case OP_DUP2: {
                NEED(2);
                r2_val a = PEEK(1);
                r2_val b = PEEK(0);
                PUSH(a);
                PUSH(b);
                break;
            }
            case OP_GET_LOCAL: {
                uint16_t slot = READ_U16();
                if (frame->slots + slot >= vm->sp) { r2_error(vm, "invalid local slot"); return false; }
                PUSH(frame->slots[slot]);
                break;
            }
            case OP_SET_LOCAL: {
                uint16_t slot = READ_U16();
                NEED(1);
                if (frame->slots + slot >= vm->sp) { r2_error(vm, "invalid local slot"); return false; }
                frame->slots[slot] = PEEK(0);
                break;
            }
            case OP_GET_UPVAL: {
                uint8_t idx = READ_U8();
                PUSH(*frame->closure->upvals[idx]->location);
                break;
            }
            case OP_SET_UPVAL: {
                uint8_t idx = READ_U8();
                NEED(1);
                *frame->closure->upvals[idx]->location = PEEK(0);
                break;
            }
            case OP_CLOSE_UPVAL:
                NEED(1);
                close_upvalues(vm, vm->sp - 1);
                vm->sp--;
                break;
            case OP_GET_GLOBAL: {
                uint16_t idx = READ_U16();
                PUSH(vm->globals[idx]);
                break;
            }
            case OP_SET_GLOBAL: {
                uint16_t idx = READ_U16();
                NEED(1);
                if (idx < vm->builtin_count) {
                    r2_error(vm, "cannot reassign builtin");
                    return false;
                }
                vm->globals[idx] = PEEK(0);
                break;
            }
            case OP_LIST: {
                uint16_t count = READ_U16();
                NEED(count);
                r2_list *l = r2_list_new(vm, count);
                if (!l) return false;
                r2_val *base = vm->sp - count;
                for (uint16_t i = 0; i < count; i++) {
                    l->items[i] = base[i];
                }
                l->len = count;
                vm->sp = base;
                PUSH(R2_VOBJ(R2_LIST, l));
                break;
            }
            case OP_MAP: {
                uint16_t pairs = READ_U16();
                NEED((size_t)pairs * 2);
                r2_map *m = r2_map_new(vm);
                if (!m) return false;
                r2_gc_push(vm, R2_VOBJ(R2_MAP, m));
                r2_val *base = vm->sp - (size_t)pairs * 2;
                for (uint16_t i = 0; i < pairs; i++) {
                    r2_val k = base[(size_t)i * 2];
                    r2_val v = base[(size_t)i * 2 + 1];
                    if (k.type != R2_STR) {
                        r2_gc_pop(vm, 1);
                        r2_error(vm, "map key must be string");
                        return false;
                    }
                    r2_map_set(vm, m, (r2_str *)k.obj, v);
                    if (vm->has_error) {
                        r2_gc_pop(vm, 1);
                        return false;
                    }
                }
                r2_gc_pop(vm, 1);
                vm->sp = base;
                PUSH(R2_VOBJ(R2_MAP, m));
                break;
            }
            case OP_GET_INDEX: {
                NEED(2);
                r2_val idx = POP();
                r2_val obj = POP();
                if (obj.type == R2_LIST) {
                    if (idx.type != R2_INT) { r2_error(vm, "list index must be int"); return false; }
                    r2_list *l = (r2_list *)obj.obj;
                    if (idx.i < 0 || (uint32_t)idx.i >= l->len) {
                        r2_error(vm, "list index out of bounds");
                        return false;
                    }
                    PUSH(l->items[idx.i]);
                } else if (obj.type == R2_MAP) {
                    if (idx.type != R2_STR) { r2_error(vm, "map key must be string"); return false; }
                    r2_val out = R2_VNIL();
                    r2_map_get((r2_map *)obj.obj, (r2_str *)idx.obj, &out);
                    PUSH(out);
                } else if (obj.type == R2_STR) {
                    if (idx.type != R2_INT) { r2_error(vm, "string index must be int"); return false; }
                    r2_str *s = (r2_str *)obj.obj;
                    if (idx.i < 0 || (uint32_t)idx.i >= s->len) {
                        r2_error(vm, "string index out of bounds");
                        return false;
                    }
                    PUSH(R2_VINT((unsigned char)s->data[idx.i]));
                } else {
                    r2_error(vm, "value is not indexable");
                    return false;
                }
                break;
            }
            case OP_SET_INDEX: {
                NEED(3);
                r2_val val = PEEK(0);
                r2_val idx = PEEK(1);
                r2_val obj = PEEK(2);
                if (obj.type == R2_LIST) {
                    if (idx.type != R2_INT) { r2_error(vm, "list index must be int"); return false; }
                    r2_list *l = (r2_list *)obj.obj;
                    if (idx.i < 0 || (uint32_t)idx.i >= l->len) {
                        r2_error(vm, "list index out of bounds");
                        return false;
                    }
                    l->items[idx.i] = val;
                    vm->sp -= 3;
                    PUSH(val);
                } else if (obj.type == R2_MAP) {
                    if (idx.type != R2_STR) { r2_error(vm, "map key must be string"); return false; }
                    r2_map_set(vm, (r2_map *)obj.obj, (r2_str *)idx.obj, val);
                    if (vm->has_error) return false;
                    val = PEEK(0);
                    vm->sp -= 3;
                    PUSH(val);
                } else if (obj.type == R2_STR) {
                    r2_error(vm, "string is immutable");
                    return false;
                } else {
                    r2_error(vm, "value is not indexable");
                    return false;
                }
                break;
            }
            case OP_GET_VEC: {
                uint8_t comp = READ_U8();
                NEED(1);
                r2_val v = POP();
                int dim = vec_dim(v.type);
                if (!dim) {
                    r2_error(vm, "component access only allowed on vec2/vec3/vec4");
                    return false;
                }
                if (comp >= dim) {
                    r2_error(vm, "vector has no such component");
                    return false;
                }
                PUSH(R2_VFLT(v.v[comp]));
                break;
            }
            case OP_NEG: {
                NEED(1);
                r2_val a = POP();
                if (a.type == R2_INT) {
                    PUSH(R2_VINT((int32_t)(0u - (uint32_t)a.i)));
                } else if (a.type == R2_FLOAT) {
                    PUSH(R2_VFLT(-a.f));
                } else if (vec_dim(a.type)) {
                    r2_val r = a;
                    for (int k = 0; k < 4; k++) r.v[k] = -r.v[k];
                    PUSH(r);
                } else {
                    r2_error(vm, "bad unary '-' operand");
                    return false;
                }
                break;
            }
            case OP_NOT: {
                NEED(1);
                r2_val a = POP();
                PUSH(R2_VBOOL(!r2_val_truthy(a)));
                break;
            }
            case OP_BITNOT: {
                NEED(1);
                r2_val a = POP();
                if (a.type != R2_INT) { r2_error(vm, "'~' requires int"); return false; }
                PUSH(R2_VINT((int32_t)~(uint32_t)a.i));
                break;
            }
            case OP_ADD: {
                NEED(2);
                r2_val b = PEEK(0), a = PEEK(1);
                if (a.type == R2_INT && b.type == R2_INT) {
                    vm->sp -= 2;
                    PUSH(R2_VINT((int32_t)((uint32_t)a.i + (uint32_t)b.i)));
                } else if (a.type == R2_FLOAT && b.type == R2_FLOAT) {
                    vm->sp -= 2;
                    PUSH(R2_VFLT(a.f + b.f));
                } else if (a.type == b.type && vec_dim(a.type)) {
                    vm->sp -= 2;
                    r2_val r = a;
                    int d = vec_dim(a.type);
                    for (int k = 0; k < d; k++) r.v[k] = a.v[k] + b.v[k];
                    PUSH(r);
                } else if (a.type == R2_STR && b.type == R2_STR) {
                    r2_str *s = r2_str_concat(vm, (r2_str *)a.obj, (r2_str *)b.obj);
                    if (!s) return false;
                    vm->sp -= 2;
                    PUSH(R2_VOBJ(R2_STR, s));
                } else if (a.type == R2_LIST && b.type == R2_LIST) {
                    r2_list *la = (r2_list *)a.obj, *lb = (r2_list *)b.obj;
                    if ((uint64_t)la->len + (uint64_t)lb->len > 0x0FFFFFFFu) {
                        r2_error(vm, "list too large");
                        return false;
                    }
                    r2_list *res = r2_list_new(vm, la->len + lb->len);
                    if (!res) return false;
                    la = (r2_list *)PEEK(1).obj;
                    lb = (r2_list *)PEEK(0).obj;
                    if (la->len) memcpy(res->items, la->items, la->len * sizeof(r2_val));
                    if (lb->len) memcpy(res->items + la->len, lb->items, lb->len * sizeof(r2_val));
                    res->len = la->len + lb->len;
                    vm->sp -= 2;
                    PUSH(R2_VOBJ(R2_LIST, res));
                } else {
                    r2_error(vm, "type mismatch in '+'");
                    return false;
                }
                break;
            }
            case OP_SUB: {
                NEED(2);
                r2_val b = POP(), a = POP();
                if (a.type == R2_INT && b.type == R2_INT) {
                    PUSH(R2_VINT((int32_t)((uint32_t)a.i - (uint32_t)b.i)));
                } else if (a.type == R2_FLOAT && b.type == R2_FLOAT) {
                    PUSH(R2_VFLT(a.f - b.f));
                } else if (a.type == b.type && vec_dim(a.type)) {
                    r2_val r = a;
                    int d = vec_dim(a.type);
                    for (int k = 0; k < d; k++) r.v[k] = a.v[k] - b.v[k];
                    PUSH(r);
                } else {
                    r2_error(vm, "type mismatch in '-'");
                    return false;
                }
                break;
            }
            case OP_MUL: {
                NEED(2);
                r2_val b = POP(), a = POP();
                if (a.type == R2_INT && b.type == R2_INT) {
                    PUSH(R2_VINT((int32_t)((uint32_t)a.i * (uint32_t)b.i)));
                } else if (a.type == R2_FLOAT && b.type == R2_FLOAT) {
                    PUSH(R2_VFLT(a.f * b.f));
                } else if (a.type == b.type && vec_dim(a.type)) {
                    r2_val r = a;
                    int d = vec_dim(a.type);
                    for (int k = 0; k < d; k++) r.v[k] = a.v[k] * b.v[k];
                    PUSH(r);
                } else if (vec_dim(a.type) && b.type == R2_FLOAT) {
                    r2_val r = a;
                    int d = vec_dim(a.type);
                    for (int k = 0; k < d; k++) r.v[k] = a.v[k] * b.f;
                    PUSH(r);
                } else if (a.type == R2_FLOAT && vec_dim(b.type)) {
                    r2_val r = b;
                    int d = vec_dim(b.type);
                    for (int k = 0; k < d; k++) r.v[k] = a.f * b.v[k];
                    PUSH(r);
                } else {
                    r2_error(vm, "type mismatch in '*'");
                    return false;
                }
                break;
            }
            case OP_DIV: {
                NEED(2);
                r2_val b = POP(), a = POP();
                if (a.type == R2_INT && b.type == R2_INT) {
                    if (b.i == 0) { r2_error(vm, "division by zero"); return false; }
                    PUSH(R2_VINT(a.i == R2_INT_MIN && b.i == -1 ? R2_INT_MIN : a.i / b.i));
                } else if (a.type == R2_FLOAT && b.type == R2_FLOAT) {
                    if (b.f == 0.0f) { r2_error(vm, "division by zero"); return false; }
                    PUSH(R2_VFLT(a.f / b.f));
                } else if (vec_dim(a.type) && b.type == R2_FLOAT) {
                    if (b.f == 0.0f) { r2_error(vm, "division by zero"); return false; }
                    r2_val r = a;
                    int d = vec_dim(a.type);
                    for (int k = 0; k < d; k++) r.v[k] = a.v[k] / b.f;
                    PUSH(r);
                } else {
                    r2_error(vm, "type mismatch in '/'");
                    return false;
                }
                break;
            }
            case OP_MOD: {
                NEED(2);
                r2_val b = POP(), a = POP();
                if (a.type != R2_INT || b.type != R2_INT) {
                    r2_error(vm, "'%' requires int");
                    return false;
                }
                if (b.i == 0) { r2_error(vm, "modulo by zero"); return false; }
                PUSH(R2_VINT(a.i == R2_INT_MIN && b.i == -1 ? 0 : a.i % b.i));
                break;
            }
            case OP_BITAND:
            case OP_BITOR:
            case OP_BITXOR:
            case OP_SHL:
            case OP_SHR: {
                NEED(2);
                r2_val b = POP(), a = POP();
                if (a.type != R2_INT || b.type != R2_INT) {
                    r2_error(vm, "bitwise op requires int");
                    return false;
                }
                uint32_t ua = (uint32_t)a.i, ub = (uint32_t)b.i;
                int32_t res = 0;
                if (op == OP_BITAND) res = (int32_t)(ua & ub);
                else if (op == OP_BITOR) res = (int32_t)(ua | ub);
                else if (op == OP_BITXOR) res = (int32_t)(ua ^ ub);
                else if (op == OP_SHL) res = ub >= 32u ? 0 : (int32_t)(ua << ub);
                else res = ub >= 32u ? (a.i < 0 ? -1 : 0) : (a.i >> ub);
                PUSH(R2_VINT(res));
                break;
            }
            case OP_EQ: {
                NEED(2);
                r2_val b = POP(), a = POP();
                PUSH(R2_VBOOL(r2_val_eq(a, b)));
                break;
            }
            case OP_NEQ: {
                NEED(2);
                r2_val b = POP(), a = POP();
                PUSH(R2_VBOOL(!r2_val_eq(a, b)));
                break;
            }
            case OP_LT:
            case OP_LE:
            case OP_GT:
            case OP_GE: {
                NEED(2);
                r2_val b = POP(), a = POP();
                if (a.type != b.type) { r2_error(vm, "type mismatch in comparison"); return false; }
                bool res = false;
                if (a.type == R2_INT) {
                    res = op == OP_LT ? a.i < b.i : op == OP_LE ? a.i <= b.i :
                          op == OP_GT ? a.i > b.i : a.i >= b.i;
                } else if (a.type == R2_FLOAT) {
                    res = op == OP_LT ? a.f < b.f : op == OP_LE ? a.f <= b.f :
                          op == OP_GT ? a.f > b.f : a.f >= b.f;
                } else if (a.type == R2_STR) {
                    r2_str *sa = (r2_str *)a.obj, *sb = (r2_str *)b.obj;
                    uint32_t m = sa->len < sb->len ? sa->len : sb->len;
                    int cmp = m ? memcmp(sa->data, sb->data, m) : 0;
                    if (cmp == 0) cmp = sa->len < sb->len ? -1 : (sa->len > sb->len ? 1 : 0);
                    res = op == OP_LT ? cmp < 0 : op == OP_LE ? cmp <= 0 :
                          op == OP_GT ? cmp > 0 : cmp >= 0;
                } else {
                    r2_error(vm, "values are not orderable");
                    return false;
                }
                PUSH(R2_VBOOL(res));
                break;
            }
            case OP_JUMP: {
                uint16_t off = READ_U16();
                frame->ip += off;
                break;
            }
            case OP_JUMP_FALSE: {
                uint16_t off = READ_U16();
                NEED(1);
                if (!r2_val_truthy(POP())) frame->ip += off;
                break;
            }
            case OP_JUMP_FALSE_PEEK: {
                uint16_t off = READ_U16();
                NEED(1);
                if (!r2_val_truthy(PEEK(0))) {
                    PEEK(0) = R2_VBOOL(0);
                    frame->ip += off;
                }
                break;
            }
            case OP_JUMP_TRUE_PEEK: {
                uint16_t off = READ_U16();
                NEED(1);
                if (r2_val_truthy(PEEK(0))) {
                    PEEK(0) = R2_VBOOL(1);
                    frame->ip += off;
                }
                break;
            }
            case OP_LOOP: {
                uint16_t off = READ_U16();
                frame->ip -= off;
                if (vm->poll_fn && !(++poll_tick & 255u) && vm->poll_fn(vm->io_ctx)) {
                    r2_error(vm, "stopped");
                    return false;
                }
                break;
            }
            case OP_FOR_INIT: {
                uint16_t slot = READ_U16();
                if (frame->slots + slot + 1 >= vm->sp) {
                    r2_error(vm, "invalid loop slot");
                    return false;
                }
                if (frame->slots[slot].type != R2_LIST) {
                    r2_error(vm, "'for' requires a list");
                    return false;
                }
                frame->slots[slot + 1] = R2_VINT(0);
                break;
            }
            case OP_FOR_NEXT: {
                uint16_t slot = READ_U16();
                uint16_t jump_end = READ_U16();
                if (frame->slots + slot + 1 >= vm->sp ||
                    frame->slots[slot].type != R2_LIST ||
                    frame->slots[slot + 1].type != R2_INT) {
                    r2_error(vm, "corrupt loop state");
                    return false;
                }
                r2_list *l = (r2_list *)frame->slots[slot].obj;
                int32_t idx = frame->slots[slot + 1].i;
                if (idx < 0 || (uint32_t)idx >= l->len) {
                    frame->ip += jump_end;
                } else {
                    PUSH(l->items[idx]);
                    frame->slots[slot + 1].i = idx + 1;
                }
                break;
            }
            case OP_CLOSURE: {
                uint16_t idx = READ_U16();
                r2_proto *sub = (r2_proto *)proto->consts[idx].obj;
                r2_closure *cl = r2_closure_new(vm, sub);
                if (!cl) return false;
                PUSH(R2_VOBJ(R2_FN, cl));
                for (uint8_t i = 0; i < sub->upval_count; i++) {
                    if (sub->upvals[i].is_local) {
                        if (frame->slots + sub->upvals[i].index >= vm->sp - 1) {
                            r2_error(vm, "invalid upvalue local slot");
                            return false;
                        }
                        cl->upvals[i] = capture_upvalue(vm, frame->slots + sub->upvals[i].index);
                    } else {
                        cl->upvals[i] = frame->closure->upvals[sub->upvals[i].index];
                    }
                    if (!cl->upvals[i]) return false;
                }
                break;
            }
            case OP_CALL: {
                uint8_t argc = READ_U8();
                NEED((size_t)argc + 1);
                if (vm->poll_fn && !(++poll_tick & 255u) && vm->poll_fn(vm->io_ctx)) {
                    r2_error(vm, "stopped");
                    return false;
                }
                r2_val callee = PEEK(argc);
                if (!call_value(vm, callee, argc)) return false;
                break;
            }
            case OP_RETURN: {
                NEED(1);
                r2_val res = POP();
                close_upvalues(vm, frame->slots);
                vm->frame_count--;
                vm->sp = frame->slots;
                if (vm->frame_count == target_frame) {
                    PUSH(res);
                    return true;
                }
                PUSH(res);
                break;
            }
        }
    }
    return true;

#undef NEED
#undef READ_U8
#undef READ_U16
#undef PUSH
#undef POP
#undef PEEK
}

bool r2_vm_call(r2_vm *vm, r2_val callee, int argc, r2_val *argv, r2_val *out) {
    int base_frame = vm->frame_count;
    r2_val *saved_sp = vm->sp;
    if (vm->sp + argc + 1 >= vm->stack + R2_STACK_MAX) {
        r2_error(vm, "value stack overflow");
        return false;
    }
    *vm->sp++ = callee;
    for (int i = 0; i < argc; i++) *vm->sp++ = argv[i];
    if (!call_value(vm, callee, argc)) {
        close_upvalues(vm, saved_sp);
        vm->sp = saved_sp;
        return false;
    }
    if (vm->frame_count > base_frame) {
        if (!run_vm(vm, base_frame)) {
            close_upvalues(vm, saved_sp);
            vm->frame_count = base_frame;
            vm->sp = saved_sp;
            return false;
        }
    }
    r2_val res = *--vm->sp;
    if (out) *out = res;
    return true;
}

bool r2_vm_run_closure(r2_vm *vm, r2_closure *cl, r2_val *out) {
    return r2_vm_call(vm, R2_VOBJ(R2_FN, cl), 0, NULL, out);
}

/* Reads an app's image, which pack.c wrote, and checks it before it runs. */
#include "internal.h"
#include <string.h>

typedef struct {
    r2_vm *vm;
    const uint8_t *at, *end;
    int depth;
    bool bad;
} reader_t;

/* The next n bytes, or NULL if there are fewer. */
static const uint8_t *take(reader_t *in, size_t n) {
    const uint8_t *at = in->at;
    if (n > (size_t)(in->end - at)) in->bad = true;
    if (in->bad) return NULL;
    in->at += n;
    return at;
}

static uint32_t take_u32(reader_t *in) {
    uint32_t v = 0;
    const uint8_t *at = take(in, sizeof(v));
    if (at) memcpy(&v, at, sizeof(v));
    return v;
}

static r2_str *take_str(reader_t *in) {
    uint32_t len = take_u32(in);
    const uint8_t *at = take(in, len);
    r2_str *s = at ? r2_str_new(in->vm, (const char *)at, len) : NULL;
    if (!s) in->bad = true;
    return s;
}

/* An array of a function, copied out of the image. */
static void *take_array(reader_t *in, uint32_t count, size_t size) {
    const uint8_t *at = count > (size_t)(in->end - in->at) / size ? NULL : take(in, count * size);
    void *array = at && count ? r2_realloc(in->vm, NULL, 0, count * size) : NULL;
    if (array) memcpy(array, at, count * size);
    else if (count) in->bad = true;
    return array;
}

/* Whether each instruction stays within its function and the globals. What is
 * on the stack is checked as it runs. */
static bool code_fits(const r2_proto *p, uint32_t globals) {
    for (uint32_t i = 0; i < p->code_len; i++) {
        uint32_t arg = p->code[i].arg, next = i + 1;
        switch (p->code[i].op) {
            case OP_GET_UPVAL: case OP_SET_UPVAL:
                if (arg >= p->upval_count) return false;
                break;
            case OP_GET_GLOBAL: case OP_SET_GLOBAL:
                if (arg >= globals) return false;
                break;
            case OP_CONST:
                if (arg >= p->const_len || p->consts[arg].type == R2_PROTO) return false;
                break;
            case OP_CLOSURE: {
                if (arg >= p->const_len || p->consts[arg].type != R2_PROTO) return false;
                const r2_proto *sub = (const r2_proto *)p->consts[arg].obj;
                for (uint32_t u = 0; u < sub->upval_count; u++) {
                    const r2_upval_desc *from = &sub->upvals[u];
                    if (!from->is_local && from->index >= p->upval_count) return false;
                }
                break;
            }
            case OP_JUMP: case OP_JUMP_FALSE: case OP_JUMP_FALSE_PEEK: case OP_JUMP_TRUE_PEEK:
            case OP_FOR_NEXT:
                if (arg > p->code_len - next) return false;
                break;
            case OP_LOOP:
                if (arg > next) return false;
                break;
            default:
                if (p->code[i].op > OP_RETURN) return false;
        }
    }
    return p->code_len && p->code[p->code_len - 1].op == OP_RETURN;
}

static r2_proto *take_function(reader_t *in) {
    r2_str *name = take_str(in), *file = take_str(in);
    r2_proto *p = in->bad || ++in->depth > R2_MAX_NESTING ? NULL : r2_proto_new(in->vm, name, file);
    if (!p) {
        in->bad = true;
        return NULL;
    }
    uint32_t arity = take_u32(in), upvals = take_u32(in);
    uint32_t code = take_u32(in), consts = take_u32(in);
    if (arity > UINT8_MAX || upvals > UINT8_MAX) in->bad = true;
    if (in->bad) return NULL;
    p->arity = (uint8_t)arity;
    p->upvals = (r2_upval_desc *)take_array(in, upvals, sizeof(*p->upvals));
    if (p->upvals) p->upval_count = (uint8_t)upvals;
    p->code = (r2_ins *)take_array(in, code, sizeof(*p->code));
    if (p->code) p->code_len = p->code_cap = code;
    for (uint32_t i = 0; i < consts && !in->bad; i++) {
        r2_val v = {.type = take_u32(in)};
        if (v.type == R2_STR) v.obj = (r2_obj *)take_str(in);
        else if (v.type == R2_PROTO) v.obj = (r2_obj *)take_function(in);
        else if (v.type == R2_INT || v.type == R2_FLOAT) v.i = (int32_t)take_u32(in);
        else in->bad = true;
        if (p->const_len == p->const_cap) {
            r2_val *more = (r2_val *)r2_grow(in->vm, p->consts, &p->const_cap, sizeof(*more));
            if (!more) in->bad = true;
            else p->consts = more;
        }
        if (!in->bad) p->consts[p->const_len++] = v;
    }
    if (!in->bad && !code_fits(p, in->vm->global_count)) in->bad = true;
    in->depth--;
    return p;
}

r2_closure *r2_bundle_load(r2_vm *vm, const uint8_t *image, size_t max_size) {
    r2_bundle_header head = {0};
    if (max_size >= sizeof(head)) memcpy(&head, image, sizeof(head));
    max_size -= sizeof(head);
    if (head.magic != R2_BUNDLE_MAGIC || head.builtin_count != vm->builtin_count ||
        head.code_size > max_size || head.assets_size > max_size - head.code_size) {
        r2_error(vm, "invalid or incompatible Rabbit2 image");
        return NULL;
    }
    image += sizeof(head);
    reader_t code = {.vm = vm, .at = image, .end = image + head.code_size};
    reader_t assets = {.vm = vm, .at = code.end, .end = code.end + head.assets_size};
    vm->assets = assets.at;
    vm->assets_size = head.assets_size;
    while (assets.at < assets.end && !assets.bad) {
        uint32_t name = take_u32(&assets), size = take_u32(&assets);
        take(&assets, name);
        take(&assets, size);
    }
    if (assets.bad) {
        r2_error(vm, "corrupt asset entry");
        return NULL;
    }
    for (uint32_t i = head.builtin_count; i < head.global_count && !code.bad; i++) {
        r2_str *name = take_str(&code);
        if (name) r2_add_global(vm, name, R2_VNIL());
    }
    r2_proto *script = code.bad ? NULL : take_function(&code);
    if (code.bad || script->arity || script->upval_count) {
        r2_error(vm, "corrupt Rabbit2 bytecode");
        return NULL;
    }
    return r2_closure_new(vm, script);
}

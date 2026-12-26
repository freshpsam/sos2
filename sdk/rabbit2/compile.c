/* Rabbit2 lexer and single-pass bytecode compiler. No instruction runs here, so
 * the collector leaves alone what is made for the program (r2_realloc). */
#include "internal.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R2_MAX_LOCALS  512
#define R2_MAX_UPVALS  255
#define R2_MAX_PARAMS  64
#define R2_MAX_BREAKS  128
#define R2_MAX_IMPORTS 128

/* ---- Tokens ---- */

typedef enum {
    TK_EOF = 0, TK_INT, TK_FLOAT, TK_STR, TK_ID,
    TK_FUNC, TK_VAR, TK_IF, TK_ELSE, TK_WHILE, TK_FOR, TK_IN,
    TK_BREAK, TK_CONTINUE, TK_RETURN, TK_IMPORT, TK_TRUE, TK_FALSE, TK_NIL,
    TK_ASGN, TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ, TK_SLASHEQ,
    TK_OR, TK_AND, TK_PIPE, TK_CARET, TK_AMP, TK_EQ, TK_NEQ, TK_LT, TK_LE, TK_GT, TK_GE,
    TK_SHL, TK_SHR, TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_MOD, TK_BANG, TK_TILDE,
    TK_LP, TK_RP, TK_LB, TK_RB, TK_LSQ, TK_RSQ, TK_COMMA, TK_COLON, TK_SEMI, TK_DOT,
    TK_COUNT
} tok_type;

/* How a token is written; what it emits; and an operator's precedence. */
static const struct {
    char text[9];
    uint8_t op, prec;
} tokens[TK_COUNT] = {
    [TK_FUNC] = {"func", 0, 0}, [TK_VAR] = {"var", 0, 0}, [TK_IF] = {"if", 0, 0},
    [TK_ELSE] = {"else", 0, 0}, [TK_WHILE] = {"while", 0, 0}, [TK_FOR] = {"for", 0, 0},
    [TK_IN] = {"in", 0, 0}, [TK_BREAK] = {"break", 0, 0}, [TK_CONTINUE] = {"continue", 0, 0},
    [TK_RETURN] = {"return", 0, 0}, [TK_IMPORT] = {"import", 0, 0}, [TK_NIL] = {"nil", OP_NIL, 0},
    [TK_TRUE] = {"true", OP_TRUE, 0}, [TK_FALSE] = {"false", OP_FALSE, 0},
    [TK_ASGN] = {"=", 0, 0}, [TK_PLUSEQ] = {"+=", OP_ADD, 0}, [TK_MINUSEQ] = {"-=", OP_SUB, 0},
    [TK_STAREQ] = {"*=", OP_MUL, 0}, [TK_SLASHEQ] = {"/=", OP_DIV, 0},
    [TK_OR] = {"||", OP_JUMP_TRUE_PEEK, 1}, [TK_AND] = {"&&", OP_JUMP_FALSE_PEEK, 2},
    [TK_PIPE] = {"|", OP_BITOR, 3}, [TK_CARET] = {"^", OP_BITXOR, 4},
    [TK_AMP] = {"&", OP_BITAND, 5}, [TK_EQ] = {"==", OP_EQ, 6}, [TK_NEQ] = {"!=", OP_NEQ, 6},
    [TK_LT] = {"<", OP_LT, 7}, [TK_LE] = {"<=", OP_LE, 7},
    [TK_GT] = {">", OP_GT, 7}, [TK_GE] = {">=", OP_GE, 7},
    [TK_SHL] = {"<<", OP_SHL, 8}, [TK_SHR] = {">>", OP_SHR, 8}, [TK_PLUS] = {"+", OP_ADD, 9},
    [TK_MINUS] = {"-", OP_SUB, 9}, [TK_STAR] = {"*", OP_MUL, 10}, [TK_SLASH] = {"/", OP_DIV, 10},
    [TK_MOD] = {"%", OP_MOD, 10}, [TK_BANG] = {"!", 0, 0}, [TK_TILDE] = {"~", 0, 0},
    [TK_LP] = {"(", 0, 0}, [TK_RP] = {")", 0, 0}, [TK_LB] = {"{", 0, 0}, [TK_RB] = {"}", 0, 0},
    [TK_LSQ] = {"[", 0, 0}, [TK_RSQ] = {"]", 0, 0}, [TK_COMMA] = {",", 0, 0},
    [TK_COLON] = {":", 0, 0}, [TK_SEMI] = {";", 0, 0}, [TK_DOT] = {".", 0, 0},
};

typedef struct {
    tok_type type;
    uint32_t line;
    const char *start; /* a name's */
    uint32_t len;
    int64_t i;         /* 2147483648 is only good after a minus */
    float f;
    r2_str *str;
} token_t;

/* The file being compiled, and where. */
typedef struct {
    const char *at, *end;
    uint32_t line;
    r2_str *name;
    char dir[USER_PATH_MAX + 1]; /* its imports' */
    bool import;
    token_t cur, prev;
} source_t;

typedef struct {
    const char *name; /* in the source, which outlives its scope */
    uint32_t len;
    bool captured;
} local_t;

typedef struct loop {
    struct loop *outer;
    uint32_t start; /* where continue goes */
    uint32_t ends;  /* the jumps out of it (emit_jump) */
    int locals;     /* how many break and continue leave */
    int breaks;
} loop_t;

typedef struct function {
    struct function *outer;
    r2_proto *proto;
    local_t locals[R2_MAX_LOCALS]; /* the first is the function itself */
    int local_count;
    int scope; /* its first local, or 0 at the top level */
    r2_upval_desc upvals[R2_MAX_UPVALS];
    int upval_count;
    loop_t *loop;
} function_t;

/* What an expression was, for an assignment to it: how it is set (0 if it
 * cannot be), its slot, and its last instruction, which got it. */
typedef struct {
    uint8_t set;
    uint32_t slot;
    uint32_t at;
} target_t;

typedef struct {
    r2_vm *vm;
    source_t in;
    function_t *fn;
    int nesting;
    bool prompt;
    struct {
        r2_str *path;
        bool open;
    } imports[R2_MAX_IMPORTS];
    int import_count;
} compiler_t;

/* The first error stays. Like r2_error, it returns false. */
static bool error_at(compiler_t *c, uint32_t line, const char *fmt, ...) {
    char text[R2_ERR_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    return r2_error(c->vm, "%s:%u: %s", c->in.name->data, (unsigned)line, text);
}

/* ---- Lexer ---- */

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

static bool is_name(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || is_digit(c);
}

static bool skip_digits(source_t *in) {
    const char *start = in->at;
    while (is_digit(*in->at)) in->at++;
    return in->at > start;
}

/* An int in decimal or hexadecimal, or a float, which ends in f. */
static const char *read_number(source_t *in, token_t *t) {
    const char *start = in->at;
    t->type = TK_INT;
    if (start[0] == '0' && (start[1] == 'x' || start[1] == 'X')) {
        uint32_t v = 0;
        for (in->at += 2; r2_hex_digit(*in->at) >= 0; in->at++) {
            if (in->at - start == 10) return "hex literal too large";
            v = v << 4 | (uint32_t)r2_hex_digit(*in->at);
        }
        t->i = (int32_t)v;
        return in->at - start == 2 ? "invalid hex literal" : NULL;
    }
    bool fraction = false;
    skip_digits(in);
    if (*in->at == '.') {
        in->at++;
        if (!skip_digits(in)) return "expected digits after '.'";
        fraction = true;
    }
    if (*in->at == 'e' || *in->at == 'E') {
        in->at++;
        if (*in->at == '+' || *in->at == '-') in->at++;
        if (!skip_digits(in)) return "invalid float exponent";
        fraction = true;
    }
    if (*in->at == 'f') {
        if (is_name(in->at[1])) return "invalid float suffix";
        if (in->at++ - start >= 128) return "float literal too long";
        t->type = TK_FLOAT;
        t->f = strtof(start, NULL);
        return NULL;
    }
    if (fraction) return "float literal requires 'f' suffix";
    if (is_name(*in->at)) return "invalid number suffix";
    unsigned long long v = strtoull(start, NULL, 10);
    t->i = (int64_t)v;
    return v > 2147483648u ? "integer literal too large" : NULL;
}

/* A source byte for a message, in hexadecimal unless it is printable ASCII. */
static const char *byte_text(char c, char out[5]) {
    snprintf(out, 5, c >= ' ' && c <= '~' ? "%c" : "\\x%02x", (unsigned char)c);
    return out;
}

/* A string after its quote. Any byte can be in it, written as \xHH or itself. */
static void read_string(compiler_t *c, token_t *t) {
    static const char names[] = "nrt\"\\0", values[] = "\n\r\t\"\\";
    source_t *in = &c->in;
    r2_buf text = {0};
    const char *error = NULL;
    while (!error && in->at < in->end && *in->at != '"') {
        char ch = *in->at++;
        if (ch == '\n') in->line++;
        if (ch == '\\') {
            char escape = *in->at++;
            const char *name = memchr(names, escape, sizeof(names) - 1);
            if (in->at > in->end) {
                error = "unterminated string escape";
            } else if (name) {
                ch = values[name - names];
            } else if (escape == 'x') {
                int high = r2_hex_digit(*in->at), low = high < 0 ? -1 : r2_hex_digit(in->at[1]);
                if (low < 0) error = "invalid \\x escape";
                ch = (char)(high << 4 | low);
                in->at += 2;
            } else {
                error_at(c, t->line, "unknown escape '\\%s'", byte_text(escape, (char[5]){0}));
                error = "";
            }
        }
        r2_buf_put(&text, &ch, 1);
    }
    if (!error && in->at >= in->end) error = "unterminated string";
    if (text.failed) error = "out of memory";
    in->at++;
    t->type = TK_STR;
    t->str = error ? NULL : r2_str_new(c->vm, text.data, (uint32_t)text.len);
    free(text.data);
    if (error) error_at(c, t->line, "%s", error);
}

/* The keyword or operator written so, or TK_ID. */
static tok_type spelled(const char *text, uint32_t len) {
    for (int t = TK_FUNC; t < TK_COUNT; t++) {
        const char *known = tokens[t].text;
        if (*known == *text && strlen(known) == len && memcmp(known, text, len) == 0)
            return (tok_type)t;
    }
    return TK_ID;
}

/* The next token, TK_EOF after an error. */
static token_t read_token(compiler_t *c) {
    source_t *in = &c->in;
    for (; in->at < in->end; in->at++) {
        if (*in->at == '#') while (in->at < in->end && *in->at != '\n') in->at++;
        if (*in->at == '\n') in->line++;
        else if (*in->at != ' ' && *in->at != '\t' && *in->at != '\r') break;
    }
    token_t t = {.line = in->line, .start = in->at};
    if (in->at >= in->end) return t;
    if (is_digit(*in->at)) {
        const char *error = read_number(in, &t);
        if (error) error_at(c, t.line, "%s", error);
    } else if (*in->at == '"') {
        in->at++;
        read_string(c, &t);
    } else if (is_name(*in->at)) {
        while (is_name(*in->at)) in->at++;
        t.len = (uint32_t)(in->at - t.start);
        t.type = spelled(t.start, t.len);
    } else {
        t.len = 2;
        if ((t.type = spelled(t.start, 2)) == TK_ID) t.type = spelled(t.start, t.len = 1);
        if (t.type == TK_ID)
            error_at(c, t.line, "unexpected character '%s'", byte_text(*in->at, (char[5]){0}));
        in->at += t.len;
    }
    if (c->vm->has_error) t.type = TK_EOF;
    return t;
}

/* ---- Parser ---- */

static void advance(compiler_t *c) {
    c->in.prev = c->in.cur;
    c->in.cur = read_token(c);
}

static bool check(compiler_t *c, tok_type t) {
    return c->in.cur.type == t;
}

static bool match(compiler_t *c, tok_type t) {
    if (!check(c, t)) return false;
    advance(c);
    return true;
}

/* Past this token; false if it is another one or an error came up. */
static bool expect(compiler_t *c, tok_type t, const char *error) {
    if (!match(c, t)) error_at(c, c->in.cur.line, "%s", error);
    return !c->vm->has_error;
}

/* One level further in. The caller takes it back, whatever this returns. */
static bool nest(compiler_t *c) {
    return ++c->nesting <= R2_MAX_NESTING || error_at(c, c->in.cur.line, "nested too deeply");
}

/* ---- Instructions ---- */

/* Returns where it is. */
static uint32_t emit(compiler_t *c, r2_opcode op, uint32_t arg, uint32_t line) {
    r2_proto *p = c->fn->proto;
    if (c->vm->has_error) return 0;
    if (p->code_len == p->code_cap) {
        r2_ins *code = (r2_ins *)r2_grow(c->vm, p->code, &p->code_cap, sizeof(*code));
        if (!code) return 0;
        p->code = code;
    }
    p->code[p->code_len] = (r2_ins){(uint16_t)op, (uint16_t)arg, line};
    return p->code_len++;
}

static uint32_t add_const(compiler_t *c, r2_val v, uint32_t line) {
    r2_proto *p = c->fn->proto;
    for (uint32_t i = 0; i < p->const_len; i++) {
        if (r2_val_eq(p->consts[i], v)) return i;
    }
    if (p->const_len >= 65535u) return error_at(c, line, "too many constants in function");
    if (p->const_len == p->const_cap) {
        r2_val *consts = (r2_val *)r2_grow(c->vm, p->consts, &p->const_cap, sizeof(*consts));
        if (!consts) return 0;
        p->consts = consts;
    }
    p->consts[p->const_len] = v;
    return p->const_len++;
}

static void emit_const(compiler_t *c, r2_val v, uint32_t line) {
    emit(c, OP_CONST, add_const(c, v, line), line);
}

/* A jump to a place not known yet. Those to one place are a list, without
 * end: until then each one's arg is the way back to the one before, or 0. */
static uint32_t emit_jump(compiler_t *c, r2_opcode op, uint32_t before, uint32_t line) {
    uint32_t at = emit(c, op, 0, line), back = before ? at - before : 0;
    if (back > 65535u) error_at(c, line, "jump target too far");
    if (c->vm->has_error) return 0;
    c->fn->proto->code[at].arg = (uint16_t)back;
    return at;
}

/* The place of a list of jumps is here. */
static void land(compiler_t *c, uint32_t jumps) {
    while (jumps && !c->vm->has_error) {
        r2_ins *jump = &c->fn->proto->code[jumps];
        uint32_t back = jump->arg, far = c->fn->proto->code_len - jumps - 1;
        if (far > 65535u) error_at(c, c->in.cur.line, "jump target too far");
        jump->arg = (uint16_t)far;
        jumps = back ? jumps - back : 0;
    }
}

static void emit_loop(compiler_t *c, uint32_t start, uint32_t line) {
    uint32_t back = c->fn->proto->code_len + 1 - start;
    if (back > 65535u) error_at(c, line, "loop body too large");
    emit(c, OP_LOOP, back, line);
}

/* ---- Variables ---- */

/* A function inside the current one; without a proto if there is no memory. */
static function_t new_function(compiler_t *c, const char *name, uint32_t len) {
    r2_str *s = r2_str_new(c->vm, name, len);
    return (function_t){
        .outer = c->fn, .proto = r2_proto_new(c->vm, s, c->in.name), .local_count = 1,
    };
}

static void end_function(compiler_t *c, function_t *fn, uint32_t line) {
    size_t size = (size_t)fn->upval_count * sizeof(r2_upval_desc);
    emit(c, OP_NIL, 0, line);
    emit(c, OP_RETURN, 0, line);
    c->fn = fn->outer;
    if (!size || c->vm->has_error) return;
    fn->proto->upvals = (r2_upval_desc *)r2_realloc(c->vm, NULL, 0, size);
    if (!fn->proto->upvals) return;
    memcpy(fn->proto->upvals, fn->upvals, size);
    fn->proto->upval_count = (uint8_t)fn->upval_count;
}

/* Returns the scope around it, for end_scope. */
static int begin_scope(compiler_t *c) {
    int outer = c->fn->scope;
    c->fn->scope = c->fn->local_count;
    return outer;
}

/* Take the locals from this one on off the stack. */
static void drop_locals(compiler_t *c, int first, uint32_t line) {
    for (int i = c->fn->local_count - 1; i >= first; i--) {
        emit(c, c->fn->locals[i].captured ? OP_CLOSE_UPVAL : OP_POP, 0, line);
    }
}

static void end_scope(compiler_t *c, int outer) {
    drop_locals(c, c->fn->scope, c->in.prev.line);
    c->fn->local_count = c->fn->scope;
    c->fn->scope = outer;
}

static int find_local(const function_t *fn, const char *name, uint32_t len, int first) {
    for (int i = fn->local_count - 1; i >= first; i--) {
        if (fn->locals[i].len == len && memcmp(fn->locals[i].name, name, len) == 0) return i;
    }
    return -1;
}

/* What is on top of the stack becomes a local variable, without a name if len is 0. */
static uint32_t add_local(compiler_t *c, const char *name, uint32_t len, uint32_t line) {
    function_t *fn = c->fn;
    if (fn->local_count >= R2_MAX_LOCALS) return error_at(c, line, "too many local variables");
    if (len && find_local(fn, name, len, fn->scope) >= 0)
        return error_at(c, line, "duplicate local '%.*s'", (int)len, name);
    fn->locals[fn->local_count] = (local_t){name, len, false};
    return (uint32_t)fn->local_count++;
}

/* The number of a variable of the functions around this one, or -1. */
static int find_upval(compiler_t *c, function_t *fn, const char *name, uint32_t len,
                      uint32_t line) {
    if (!fn->outer) return -1;
    int from = find_local(fn->outer, name, len, 1);
    bool local = from >= 0;
    if (local) fn->outer->locals[from].captured = true;
    else from = find_upval(c, fn->outer, name, len, line);
    if (from < 0) return -1;
    if (from > 255) error_at(c, line, "captured local slot exceeds 255");
    for (int i = 0; i < fn->upval_count; i++) {
        if (fn->upvals[i].index == from && fn->upvals[i].is_local == local) return i;
    }
    if (fn->upval_count >= R2_MAX_UPVALS)
        error_at(c, line, "too many captured variables in closure");
    if (c->vm->has_error) return -1;
    fn->upvals[fn->upval_count] = (r2_upval_desc){(uint8_t)from, local};
    return fn->upval_count++;
}

/* A global's number, whether it is defined here or used, maybe before that. */
static uint32_t global_slot(compiler_t *c, const char *name, uint32_t len, bool define,
                            uint32_t line) {
    r2_vm *vm = c->vm;
    int32_t i = r2_find_global(vm, name, len);
    if (i < 0) {
        r2_str *s = r2_str_new(vm, name, len);
        i = s ? r2_add_global(vm, s, R2_VNIL()) : -1;
        if (i < 0) return 0;
        vm->globals[i].file = c->in.name;
        vm->globals[i].line = line;
    } else if (define && (uint32_t)i < vm->builtin_count) {
        return error_at(c, line, "cannot redefine builtin '%.*s'", (int)len, name);
    } else if (define && !vm->globals[i].line && !c->prompt) {
        return error_at(c, line, "duplicate top-level '%.*s'", (int)len, name);
    }
    if (define) vm->globals[i].line = 0;
    return (uint32_t)i;
}

/* ---- Expressions ---- */

static target_t parse_expr(compiler_t *c);
static void parse_stmt(compiler_t *c);
static void parse_function(compiler_t *c, const char *name, uint32_t len, uint32_t line);

static target_t parse_variable(compiler_t *c, const token_t *t) {
    r2_opcode get = OP_GET_LOCAL;
    int slot = find_local(c->fn, t->start, t->len, 1);
    if (slot < 0) {
        get = OP_GET_UPVAL;
        slot = find_upval(c, c->fn, t->start, t->len, t->line);
    }
    if (slot < 0) {
        get = OP_GET_GLOBAL;
        slot = (int)global_slot(c, t->start, t->len, false, t->line);
    }
    return (target_t){(uint8_t)(get + 1), (uint32_t)slot, emit(c, get, (uint32_t)slot, t->line)};
}

/* The items of a list or map after its bracket; a comma can follow the last. */
static void parse_items(compiler_t *c, tok_type close, uint32_t line) {
    bool map = close == TK_RB;
    uint32_t count = 0;
    while (!check(c, close)) {
        parse_expr(c);
        if (map) {
            expect(c, TK_COLON, "expected ':' after map key");
            parse_expr(c);
        }
        if (++count > 65535u) error_at(c, line, "%s literal too large", map ? "map" : "list");
        if (!match(c, TK_COMMA) || c->vm->has_error) break;
    }
    expect(c, close, map ? "expected '}'" : "expected ']'");
    emit(c, map ? OP_MAP : OP_LIST, count, line);
}

static target_t parse_primary(compiler_t *c) {
    token_t t = c->in.cur;
    if (match(c, TK_NIL) || match(c, TK_TRUE) || match(c, TK_FALSE)) {
        emit(c, (r2_opcode)tokens[t.type].op, 0, t.line);
    } else if (match(c, TK_INT)) {
        if (t.i > INT32_MAX) error_at(c, t.line, "integer literal too large");
        emit_const(c, R2_VINT(t.i), t.line);
    } else if (match(c, TK_FLOAT)) {
        emit_const(c, R2_VFLT(t.f), t.line);
    } else if (match(c, TK_STR)) {
        emit_const(c, r2_str_val(t.str), t.line);
    } else if (match(c, TK_ID)) {
        return parse_variable(c, &t);
    } else if (match(c, TK_LP)) {
        parse_expr(c);
        expect(c, TK_RP, "expected ')'");
    } else if (match(c, TK_LSQ)) {
        parse_items(c, TK_RSQ, t.line);
    } else if (match(c, TK_LB)) {
        parse_items(c, TK_RB, t.line);
    } else if (match(c, TK_FUNC)) {
        parse_function(c, "<anon>", 6, t.line);
    } else {
        error_at(c, t.line, "expected expression");
    }
    return (target_t){0};
}

static void parse_call(compiler_t *c, uint32_t line) {
    uint32_t argc = 0;
    if (!check(c, TK_RP)) {
        do {
            parse_expr(c);
            if (++argc > 255) error_at(c, line, "too many call arguments");
        } while (match(c, TK_COMMA) && !c->vm->has_error);
    }
    expect(c, TK_RP, "expected ')' after arguments");
    emit(c, OP_CALL, argc, line);
}

static void parse_component(compiler_t *c, uint32_t line) {
    static const char names[] = "xyzw";
    if (!expect(c, TK_ID, "expected vector component (.x, .y, .z, or .w)")) return;
    token_t t = c->in.prev;
    const char *name = t.len == 1 ? strchr(names, *t.start) : NULL;
    if (name) emit(c, OP_GET_VEC, (uint32_t)(name - names), line);
    else error_at(c, line, "only .x, .y, .z, .w vector components are supported. "
                  "For a map use [\"%.*s\"] instead of dot access", (int)t.len, t.start);
}

static target_t parse_postfix(compiler_t *c) {
    target_t to = parse_primary(c);
    while (!c->vm->has_error) {
        uint32_t line = c->in.cur.line;
        if (match(c, TK_LP)) {
            parse_call(c, line);
            to.set = 0;
        } else if (match(c, TK_LSQ)) {
            parse_expr(c);
            expect(c, TK_RSQ, "expected ']' after index");
            to = (target_t){OP_SET_INDEX, 0, emit(c, OP_GET_INDEX, 0, line)};
        } else if (match(c, TK_DOT)) {
            parse_component(c, line);
            to.set = 0;
        } else {
            break;
        }
    }
    return to;
}

static target_t parse_unary(compiler_t *c) {
    uint32_t line = c->in.cur.line;
    tok_type t = c->in.cur.type;
    if (t != TK_MINUS && t != TK_PLUS && t != TK_BANG && t != TK_TILDE) return parse_postfix(c);
    advance(c);
    if (t == TK_MINUS && check(c, TK_INT) && c->in.cur.i > INT32_MAX) {
        advance(c);
        emit_const(c, R2_VINT(INT32_MIN), line);
        return (target_t){0};
    }
    if (nest(c)) parse_unary(c);
    c->nesting--;
    if (t != TK_PLUS) emit(c, t == TK_MINUS ? OP_NEG : t == TK_BANG ? OP_NOT : OP_BITNOT, 0, line);
    return (target_t){0};
}

static target_t parse_binary(compiler_t *c, int min_prec) {
    target_t to = parse_unary(c);
    for (;;) {
        token_t t = c->in.cur;
        r2_opcode op = (r2_opcode)tokens[t.type].op;
        if (tokens[t.type].prec < min_prec || c->vm->has_error) return to;
        advance(c);
        to.set = 0;
        bool jumps = t.type == TK_AND || t.type == TK_OR; /* over the right side */
        uint32_t end = jumps ? emit_jump(c, op, 0, t.line) : 0;
        if (jumps) emit(c, OP_POP, 0, t.line);
        parse_binary(c, tokens[t.type].prec + 1);
        emit(c, jumps ? OP_NOT : op, 0, t.line);
        if (jumps) emit(c, OP_NOT, 0, t.line);
        land(c, end);
    }
}

static target_t parse_expr(compiler_t *c) {
    target_t to = {0};
    if (nest(c)) to = parse_binary(c, 1);
    c->nesting--;
    return to;
}

/* ---- Statements ---- */

/* Statements in braces. */
static void parse_body(compiler_t *c, const char *open, const char *close) {
    expect(c, TK_LB, open);
    while (!check(c, TK_RB) && !check(c, TK_EOF) && !c->vm->has_error) parse_stmt(c);
    expect(c, TK_RB, close);
}

static void parse_block(compiler_t *c) {
    int outer = begin_scope(c);
    parse_body(c, "expected '{'", "expected '}'");
    end_scope(c, outer);
}

static void parse_function(compiler_t *c, const char *name, uint32_t len, uint32_t line) {
    function_t fn = new_function(c, name, len);
    if (!fn.proto) return;
    c->fn = &fn;
    nest(c);
    begin_scope(c);
    expect(c, TK_LP, "expected '(' after func");
    if (!check(c, TK_RP)) {
        do {
            if (!expect(c, TK_ID, "expected parameter name")) break;
            token_t t = c->in.prev;
            if (fn.proto->arity == R2_MAX_PARAMS) error_at(c, t.line, "too many parameters");
            add_local(c, t.start, t.len, t.line);
            fn.proto->arity++;
        } while (match(c, TK_COMMA) && !c->vm->has_error);
    }
    expect(c, TK_RP, "expected ')' after parameters");
    parse_body(c, "expected '{' before function body", "expected '}' after function body");
    c->nesting--;
    end_function(c, &fn, line);
    if (c->vm->has_error) return;
    emit(c, OP_CLOSURE, add_const(c, R2_VOBJ(R2_PROTO, fn.proto), line), line);
}

/* A chain of else-ifs is no nesting, however long. */
static void parse_if(compiler_t *c, uint32_t line) {
    uint32_t ends = 0;
    for (;;) {
        parse_expr(c);
        uint32_t otherwise = emit_jump(c, OP_JUMP_FALSE, 0, line);
        parse_block(c);
        bool more = match(c, TK_ELSE);
        line = c->in.prev.line;
        if (more) ends = emit_jump(c, OP_JUMP, ends, line);
        land(c, otherwise);
        if (!more) break;
        if (!match(c, TK_IF)) {
            parse_block(c);
            break;
        }
        line = c->in.prev.line;
    }
    land(c, ends);
}

static loop_t begin_loop(compiler_t *c) {
    return (loop_t){.outer = c->fn->loop, .start = c->fn->proto->code_len,
                    .locals = c->fn->local_count};
}

static void end_loop(compiler_t *c, const loop_t *loop) {
    emit_loop(c, loop->start, c->in.cur.line);
    land(c, loop->ends);
    c->fn->loop = loop->outer;
}

static void parse_while(compiler_t *c, uint32_t line) {
    loop_t loop = begin_loop(c);
    c->fn->loop = &loop;
    parse_expr(c);
    loop.ends = emit_jump(c, OP_JUMP_FALSE, 0, line);
    parse_block(c);
    end_loop(c, &loop);
}

static void parse_for(compiler_t *c, uint32_t line) {
    if (!expect(c, TK_ID, "expected loop variable name after 'for'")) return;
    token_t name = c->in.prev;
    expect(c, TK_IN, "expected 'in' after loop variable");
    int outer = begin_scope(c);
    parse_expr(c);
    add_local(c, "", 0, line); /* the list, and the index */
    add_local(c, "", 0, line);
    emit(c, OP_FOR_INIT, 0, line);
    loop_t loop = begin_loop(c);
    c->fn->loop = &loop;
    loop.ends = emit_jump(c, OP_FOR_NEXT, 0, line);
    int scope = begin_scope(c); /* of each item, for closures that capture it */
    add_local(c, name.start, name.len, line);
    parse_body(c, "expected '{' before for body", "expected '}' after for body");
    end_scope(c, scope);
    end_loop(c, &loop);
    end_scope(c, outer);
}

static void parse_break(compiler_t *c, uint32_t line, bool stop) {
    loop_t *loop = c->fn->loop;
    const char *word = stop ? "break" : "continue";
    if (!loop) error_at(c, line, "'%s' outside loop", word);
    if (!check(c, TK_SEMI)) error_at(c, c->in.cur.line, "expected ';' after '%s'", word);
    if (!match(c, TK_SEMI) || !loop) return;
    drop_locals(c, loop->locals, line);
    if (!stop) emit_loop(c, loop->start, line);
    else if (++loop->breaks > R2_MAX_BREAKS) error_at(c, line, "too many breaks in loop");
    else loop->ends = emit_jump(c, OP_JUMP, loop->ends, line);
}

static void parse_var(compiler_t *c, uint32_t line) {
    if (!expect(c, TK_ID, "expected variable name")) return;
    token_t t = c->in.prev;
    expect(c, TK_ASGN, "expected '=' in var declaration");
    parse_expr(c);
    if (!expect(c, TK_SEMI, "expected ';' after var declaration")) return;
    if (c->fn->scope) {
        add_local(c, t.start, t.len, line);
    } else {
        emit(c, OP_SET_GLOBAL, global_slot(c, t.start, t.len, true, line), line);
        emit(c, OP_POP, 0, line);
    }
}

/* A function with a name. The main() of an imported file is left out. */
static void parse_named_function(compiler_t *c, uint32_t line) {
    advance(c);
    token_t t = c->in.prev;
    bool local = c->fn->scope != 0;
    bool drop = c->in.import && !local && t.len == 4 && memcmp(t.start, "main", 4) == 0;
    uint32_t slot = 0;
    if (local) { /* there before its body, which can call it */
        emit(c, OP_NIL, 0, line);
        slot = add_local(c, t.start, t.len, line);
    } else if (!drop) {
        slot = global_slot(c, t.start, t.len, true, line);
    }
    if (c->vm->has_error) return;
    parse_function(c, t.start, t.len, line);
    if (!drop) emit(c, local ? OP_SET_LOCAL : OP_SET_GLOBAL, slot, line);
    emit(c, OP_POP, 0, line);
}

static void parse_file(compiler_t *c) {
    advance(c);
    while (!check(c, TK_EOF) && !c->vm->has_error) {
        bool good = c->prompt || check(c, TK_SEMI) || check(c, TK_VAR) || check(c, TK_FUNC) ||
                    check(c, TK_IMPORT);
        if (good) parse_stmt(c);
        else error_at(c, c->in.cur.line, "expected top-level var, func, or import");
    }
}

/* Compile another file into this one's top level, once. */
static void parse_import(compiler_t *c, uint32_t line) {
    if (c->fn->scope) error_at(c, line, "'import' is only allowed at top level");
    if (!expect(c, TK_STR, "expected module path string after 'import'")) return;
    const r2_str *name = c->in.prev.str;
    if (!name->len || name->len >= 248 || strlen(name->data) != name->len)
        error_at(c, line, "invalid import path");
    if (!expect(c, TK_SEMI, "expected ';' after import")) return;

    bool full = name->len >= 4 && strcmp(name->data + name->len - 4, ".ra2") == 0;
    char wanted[USER_PATH_MAX + 256], path[USER_PATH_MAX + 1];
    snprintf(wanted, sizeof(wanted), "%s/%s%s", name->data[0] == '/' ? "" : c->in.dir, name->data,
             full ? "" : ".ra2");
    if (!r2_resolve_path(c->vm, wanted, path)) {
        error_at(c, line, "import outside allowed directory: %s", name->data);
        return;
    }
    for (int i = 0; i < c->import_count; i++) {
        if (strcmp(c->imports[i].path->data, path) != 0) continue;
        if (c->imports[i].open) error_at(c, line, "circular import: %s", name->data);
        return;
    }
    if (c->import_count == R2_MAX_IMPORTS) {
        error_at(c, line, "too many imports");
        return;
    }
    size_t len;
    char *text = (char *)r2_read_file(path, R2_SOURCE_MAX, &len);
    if (!text) {
        error_at(c, line, "cannot read import '%s'", path);
        return;
    }
    source_t outer = c->in;
    c->in = (source_t){.at = text, .end = text + len, .line = 1, .import = true};
    memcpy(c->in.dir, path, (size_t)(strrchr(path, '/') - path));
    int at = c->import_count++;
    c->imports[at].path = c->in.name = r2_str_from_cstr(c->vm, path);
    c->imports[at].open = true;
    if (c->in.name) parse_file(c);
    c->imports[at].open = false;
    c->in = outer;
    free(text);
}

static void parse_assignment(compiler_t *c, target_t to) {
    token_t t = c->in.cur;
    r2_opcode op = (r2_opcode)tokens[t.type].op; /* 0 for = */
    bool index = to.set == OP_SET_INDEX;
    advance(c);
    if (!to.set) error_at(c, t.line, "invalid assignment target");
    if (c->vm->has_error) return;
    /* The value is only wanted for +=, that of an item with the list and
     * index still below it. */
    if (!op || index) c->fn->proto->code_len = to.at;
    if (op && index) {
        emit(c, OP_DUP2, 0, t.line);
        emit(c, OP_GET_INDEX, 0, t.line);
    }
    parse_expr(c);
    if (op) emit(c, op, 0, t.line);
    emit(c, (r2_opcode)to.set, to.slot, t.line);
    emit(c, OP_POP, 0, t.line);
    expect(c, TK_SEMI, "expected ';' after assignment");
}

static void parse_statement(compiler_t *c) {
    uint32_t line = c->in.cur.line;
    if (match(c, TK_SEMI)) return;
    if (check(c, TK_LB)) {
        parse_block(c);
    } else if (match(c, TK_VAR)) {
        parse_var(c, line);
    } else if (match(c, TK_IMPORT)) {
        parse_import(c, line);
    } else if (match(c, TK_IF)) {
        parse_if(c, line);
    } else if (match(c, TK_WHILE)) {
        parse_while(c, line);
    } else if (match(c, TK_FOR)) {
        parse_for(c, line);
    } else if (match(c, TK_BREAK)) {
        parse_break(c, line, true);
    } else if (match(c, TK_CONTINUE)) {
        parse_break(c, line, false);
    } else if (match(c, TK_RETURN)) {
        if (match(c, TK_SEMI)) {
            emit(c, OP_NIL, 0, line);
        } else {
            parse_expr(c);
            expect(c, TK_SEMI, "expected ';' after return value");
        }
        emit(c, OP_RETURN, 0, line);
    } else {
        if (match(c, TK_FUNC)) {
            if (check(c, TK_ID)) {
                parse_named_function(c, line);
                return;
            }
            parse_function(c, "<anon>", 6, line);
        } else {
            target_t to = parse_expr(c);
            if (c->in.cur.type >= TK_ASGN && c->in.cur.type <= TK_SLASHEQ) {
                parse_assignment(c, to);
                return;
            }
        }
        expect(c, TK_SEMI, "expected ';'");
        emit(c, OP_POP, 0, line);
    }
}

static void parse_stmt(compiler_t *c) {
    if (nest(c)) parse_statement(c);
    c->nesting--;
}

r2_closure *r2_compile_source(r2_vm *vm, const char *src, size_t len, const char *file,
                              bool prompt) {
    uint32_t globals = vm->global_count;
    compiler_t c = {.vm = vm, .prompt = prompt};
    c.in = (source_t){.at = src, .end = src + len, .line = 1, .name = r2_str_from_cstr(vm, file)};
    snprintf(c.in.dir, sizeof(c.in.dir), "%s", vm->file_root);
    function_t top = new_function(&c, "<script>", 8);
    if (top.proto && c.in.name) {
        c.fn = &top;
        parse_file(&c);
        end_function(&c, &top, c.in.cur.line);
    }
    for (uint32_t i = globals; i < vm->global_count && !vm->has_error; i++) {
        const r2_global *g = &vm->globals[i];
        if (g->line) r2_error(vm, "%s:%u: undefined identifier '%s'", g->file->data,
                              (unsigned)g->line, g->name->data);
    }
    r2_closure *script = vm->has_error ? NULL : r2_closure_new(vm, top.proto);
    if (!script) vm->global_count = globals;
    return script;
}

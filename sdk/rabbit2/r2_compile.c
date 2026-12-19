/* Rabbit2 lexer, single-pass bytecode compiler, flat import resolver, and R2BG bundler. */
#include "r2_internal.h"
#include "rabbit2.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define R2_MAX_LOCALS  512
#define R2_MAX_UPVALS  255
#define R2_MAX_PARAMS  64
#define R2_MAX_BREAKS  128
#define R2_MAX_IMPORTS 128

/* ---- Tokens & Lexer ---- */

typedef enum {
    TK_EOF = 0,
    TK_INT, TK_FLOAT, TK_STR, TK_ID,
    TK_FUNC, TK_VAR, TK_IF, TK_ELSE, TK_WHILE, TK_FOR, TK_IN,
    TK_BREAK, TK_CONTINUE, TK_RETURN, TK_IMPORT,
    TK_TRUE, TK_FALSE, TK_NIL,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_MOD,
    TK_BANG, TK_TILDE, TK_AMP, TK_PIPE, TK_CARET,
    TK_SHL, TK_SHR,
    TK_ASGN, TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ, TK_SLASHEQ,
    TK_EQ, TK_NEQ, TK_LT, TK_LE, TK_GT, TK_GE,
    TK_AND, TK_OR,
    TK_LP, TK_RP, TK_LB, TK_RB, TK_LSQ, TK_RSQ,
    TK_COMMA, TK_COLON, TK_SEMI, TK_DOT,
    TK_ERR
} tok_type;

typedef struct {
    tok_type type;
    uint32_t line;
    const char *start;
    uint32_t len;
    int32_t iv;
    float fv;
    bool int_min_mag; /* true only for literal 2147483648 */
    char *str_buf;    /* malloc'd unescaped string for TK_STR */
    uint32_t str_len;
} token_t;

typedef struct {
    const char *src;
    size_t len;
    size_t pos;
    uint32_t line;
    const char *filename;
    char *err;
    size_t err_cap;
    bool has_err;
} lexer_t;

static void lex_error(lexer_t *lx, uint32_t line, const char *fmt, ...) {
    if (lx->has_err) return;
    lx->has_err = true;
    int off = snprintf(lx->err, lx->err_cap, "%s:%u: ", lx->filename ? lx->filename : "<script>",
                       (unsigned)line);
    if (off < 0 || (size_t)off >= lx->err_cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(lx->err + off, lx->err_cap - (size_t)off, fmt, ap);
    va_end(ap);
}

static void tok_free(token_t *t) {
    free(t->str_buf);
    t->str_buf = NULL;
    t->str_len = 0;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool is_id_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_id_cont(char c) {
    return is_id_start(c) || (c >= '0' && c <= '9');
}

static tok_type check_keyword(const char *s, uint32_t len) {
    static const struct { const char *kw; tok_type tk; } kws[] = {
        {"func", TK_FUNC}, {"var", TK_VAR}, {"if", TK_IF}, {"else", TK_ELSE},
        {"while", TK_WHILE}, {"for", TK_FOR}, {"in", TK_IN},
        {"break", TK_BREAK}, {"continue", TK_CONTINUE}, {"return", TK_RETURN},
        {"import", TK_IMPORT}, {"true", TK_TRUE}, {"false", TK_FALSE}, {"nil", TK_NIL},
    };
    for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++) {
        if (strlen(kws[i].kw) == len && memcmp(s, kws[i].kw, len) == 0) {
            return kws[i].tk;
        }
    }
    return TK_ID;
}

static token_t lex_next(lexer_t *lx) {
    token_t t;
    memset(&t, 0, sizeof(t));
    while (lx->pos < lx->len) {
        char c = lx->src[lx->pos];
        if (c == ' ' || c == '\t' || c == '\r') {
            lx->pos++;
        } else if (c == '\n') {
            lx->line++;
            lx->pos++;
        } else if (c == '#') {
            while (lx->pos < lx->len && lx->src[lx->pos] != '\n') lx->pos++;
        } else {
            break;
        }
    }
    t.line = lx->line;
    if (lx->pos >= lx->len) {
        t.type = TK_EOF;
        return t;
    }

    size_t start = lx->pos;
    char c = lx->src[lx->pos];

    /* Numbers: hex int, decimal int, or float with mandatory 'f' suffix. */
    if (c >= '0' && c <= '9') {
        if (c == '0' && lx->pos + 1 < lx->len &&
            (lx->src[lx->pos + 1] == 'x' || lx->src[lx->pos + 1] == 'X')) {
            lx->pos += 2;
            size_t hstart = lx->pos;
            uint32_t v = 0;
            while (lx->pos < lx->len && hex_val(lx->src[lx->pos]) >= 0) {
                if (lx->pos - hstart >= 8) {
                    lex_error(lx, t.line, "hex literal too large");
                    t.type = TK_ERR;
                    return t;
                }
                v = (v << 4) | (uint32_t)hex_val(lx->src[lx->pos++]);
            }
            if (lx->pos == hstart) {
                lex_error(lx, t.line, "invalid hex literal");
                t.type = TK_ERR;
                return t;
            }
            t.type = TK_INT;
            t.iv = (int32_t)v;
            t.start = lx->src + start;
            t.len = (uint32_t)(lx->pos - start);
            return t;
        }

        while (lx->pos < lx->len && lx->src[lx->pos] >= '0' && lx->src[lx->pos] <= '9') {
            lx->pos++;
        }
        bool has_dot = false;
        if (lx->pos < lx->len && lx->src[lx->pos] == '.') {
            has_dot = true;
            lx->pos++;
            size_t frac_start = lx->pos;
            while (lx->pos < lx->len && lx->src[lx->pos] >= '0' && lx->src[lx->pos] <= '9') {
                lx->pos++;
            }
            if (lx->pos == frac_start) {
                lex_error(lx, t.line, "expected digits after '.'");
                t.type = TK_ERR;
                return t;
            }
        }
        if (lx->pos < lx->len && (lx->src[lx->pos] == 'e' || lx->src[lx->pos] == 'E')) {
            has_dot = true;
            lx->pos++;
            if (lx->pos < lx->len && (lx->src[lx->pos] == '+' || lx->src[lx->pos] == '-')) {
                lx->pos++;
            }
            size_t exp_start = lx->pos;
            while (lx->pos < lx->len && lx->src[lx->pos] >= '0' && lx->src[lx->pos] <= '9') {
                lx->pos++;
            }
            if (lx->pos == exp_start) {
                lex_error(lx, t.line, "invalid float exponent");
                t.type = TK_ERR;
                return t;
            }
        }
        bool has_f = lx->pos < lx->len && lx->src[lx->pos] == 'f';
        if (has_dot && !has_f) {
            lex_error(lx, t.line, "float literal requires 'f' suffix");
            t.type = TK_ERR;
            return t;
        }
        if (has_f) {
            size_t num_len = lx->pos - start;
            lx->pos++;
            if (lx->pos < lx->len && is_id_cont(lx->src[lx->pos])) {
                lex_error(lx, t.line, "invalid float suffix");
                t.type = TK_ERR;
                return t;
            }
            char tmp[128];
            if (num_len >= sizeof(tmp)) {
                lex_error(lx, t.line, "float literal too long");
                t.type = TK_ERR;
                return t;
            }
            memcpy(tmp, lx->src + start, num_len);
            tmp[num_len] = '\0';
            t.type = TK_FLOAT;
            t.fv = strtof(tmp, NULL);
            t.start = lx->src + start;
            t.len = (uint32_t)(lx->pos - start);
            return t;
        }

        if (lx->pos < lx->len && is_id_start(lx->src[lx->pos])) {
            lex_error(lx, t.line, "invalid number suffix");
            t.type = TK_ERR;
            return t;
        }
        uint32_t val = 0;
        uint32_t lim = 2147483648u;
        for (size_t i = start; i < lx->pos; i++) {
            uint32_t d = (uint32_t)(lx->src[i] - '0');
            if (val > (lim - d) / 10u) {
                lex_error(lx, t.line, "integer literal too large");
                t.type = TK_ERR;
                return t;
            }
            val = val * 10u + d;
        }
        t.type = TK_INT;
        if (val == lim) {
            t.iv = (-2147483647 - 1);
            t.int_min_mag = true;
        } else {
            t.iv = (int32_t)val;
        }
        t.start = lx->src + start;
        t.len = (uint32_t)(lx->pos - start);
        return t;
    }

    /* String literals (binary-safe with \xHH and \0). */
    if (c == '"') {
        lx->pos++;
        size_t cap = 64, len = 0;
        char *buf = (char *)malloc(cap);
        if (!buf) { lex_error(lx, t.line, "out of memory"); t.type = TK_ERR; return t; }
        while (lx->pos < lx->len && lx->src[lx->pos] != '"') {
            char ch = lx->src[lx->pos++];
            if (ch == '\\') {
                if (lx->pos >= lx->len) {
                    free(buf);
                    lex_error(lx, t.line, "unterminated string escape");
                    t.type = TK_ERR;
                    return t;
                }
                char esc = lx->src[lx->pos++];
                if (esc == 'n') ch = '\n';
                else if (esc == 'r') ch = '\r';
                else if (esc == 't') ch = '\t';
                else if (esc == '"') ch = '"';
                else if (esc == '\\') ch = '\\';
                else if (esc == '0') ch = '\0';
                else if (esc == 'x') {
                    if (lx->pos + 2 > lx->len) {
                        free(buf);
                        lex_error(lx, t.line, "invalid \\x escape");
                        t.type = TK_ERR;
                        return t;
                    }
                    int hi = hex_val(lx->src[lx->pos++]);
                    int lo = hex_val(lx->src[lx->pos++]);
                    if (hi < 0 || lo < 0) {
                        free(buf);
                        lex_error(lx, t.line, "invalid \\x escape");
                        t.type = TK_ERR;
                        return t;
                    }
                    ch = (char)((hi << 4) | lo);
                } else {
                    free(buf);
                    lex_error(lx, t.line, "unknown escape '\\%c'", esc);
                    t.type = TK_ERR;
                    return t;
                }
            } else if (ch == '\n') {
                lx->line++;
            }
            if (len + 1 >= cap) {
                cap *= 2;
                char *nb = (char *)realloc(buf, cap);
                if (!nb) {
                    free(buf);
                    lex_error(lx, t.line, "out of memory");
                    t.type = TK_ERR;
                    return t;
                }
                buf = nb;
            }
            buf[len++] = ch;
        }
        if (lx->pos >= lx->len) {
            free(buf);
            lex_error(lx, t.line, "unterminated string");
            t.type = TK_ERR;
            return t;
        }
        lx->pos++;
        buf[len] = '\0';
        t.type = TK_STR;
        t.str_buf = buf;
        t.str_len = (uint32_t)len;
        return t;
    }

    /* Identifiers & keywords. */
    if (is_id_start(c)) {
        while (lx->pos < lx->len && is_id_cont(lx->src[lx->pos])) lx->pos++;
        t.start = lx->src + start;
        t.len = (uint32_t)(lx->pos - start);
        t.type = check_keyword(t.start, t.len);
        return t;
    }

    /* Operators & punctuation (two-char first). */
    static const struct { const char *s; tok_type tk; } ops[] = {
        {"==", TK_EQ}, {"!=", TK_NEQ}, {"<=", TK_LE}, {">=", TK_GE},
        {"&&", TK_AND}, {"||", TK_OR}, {"<<", TK_SHL}, {">>", TK_SHR},
        {"+=", TK_PLUSEQ}, {"-=", TK_MINUSEQ}, {"*=", TK_STAREQ}, {"/=", TK_SLASHEQ},
        {"+", TK_PLUS}, {"-", TK_MINUS}, {"*", TK_STAR}, {"/", TK_SLASH}, {"%", TK_MOD},
        {"!", TK_BANG}, {"~", TK_TILDE}, {"&", TK_AMP}, {"|", TK_PIPE}, {"^", TK_CARET},
        {"=", TK_ASGN}, {"<", TK_LT}, {">", TK_GT},
        {"(", TK_LP}, {")", TK_RP}, {"{", TK_LB}, {"}", TK_RB},
        {"[", TK_LSQ}, {"]", TK_RSQ}, {",", TK_COMMA}, {":", TK_COLON},
        {";", TK_SEMI}, {".", TK_DOT},
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        const char *os = ops[i].s;
        if (c == os[0] && (!os[1] || (lx->pos + 1 < lx->len && lx->src[lx->pos + 1] == os[1]))) {
            lx->pos += os[1] ? 2 : 1;
            t.type = ops[i].tk;
            t.start = lx->src + start;
            t.len = os[1] ? 2 : 1;
            return t;
        }
    }

    lex_error(lx, t.line, "unexpected character '%c'", c);
    lx->pos++;
    t.type = TK_ERR;
    return t;
}

/* ---- Single-Pass Bytecode Compiler ---- */

typedef struct {
    char *name;
    uint32_t len;
    int depth;
    bool captured;
} local_t;

typedef struct loop_ctx {
    struct loop_ctx *parent;
    uint32_t cont_offset;
    int scope_depth;
    int local_base;
    uint32_t breaks[R2_MAX_BREAKS];
    int break_count;
} loop_ctx_t;

typedef struct fn_compiler {
    struct fn_compiler *enclosing;
    r2_proto *proto;
    local_t locals[R2_MAX_LOCALS];
    int local_count;
    int scope_depth;
    r2_upval_desc upvals[R2_MAX_UPVALS];
    int upval_count;
    loop_ctx_t *loop;
} fn_compiler_t;

typedef enum {
    LV_NONE = 0,
    LV_LOCAL,
    LV_UPVAL,
    LV_GLOBAL,
    LV_INDEX,
} lval_kind;

typedef struct {
    lval_kind kind;
    uint16_t slot;
    uint32_t code_pos; /* byte offset of the last GET op to patch/rewind */
} lval_t;

typedef struct {
    bool defined;
    uint32_t ref_line;
    char *ref_file;
} global_meta_t;

typedef struct {
    r2_vm *vm;
    lexer_t lx;
    token_t cur;
    token_t prev;
    fn_compiler_t *fn;
    bool repl_mode;
    bool is_import;
    char base_dir[512];

    global_meta_t *gmeta;
    uint32_t gmeta_cap;

    char *imported[R2_MAX_IMPORTS];
    int nimported;
    char *importing[R2_MAX_IMPORTS];
    int nimporting;

    char err[R2_ERR_MAX];
    bool has_err;
} compiler_t;

static void comp_error_at(compiler_t *c, uint32_t line, const char *fmt, ...) {
    if (c->has_err) return;
    c->has_err = true;
    int off = snprintf(c->err, sizeof(c->err), "%s:%u: ",
                       c->lx.filename ? c->lx.filename : "<script>", (unsigned)line);
    if (off < 0 || (size_t)off >= sizeof(c->err)) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->err + off, sizeof(c->err) - (size_t)off, fmt, ap);
    va_end(ap);
}

static void comp_advance(compiler_t *c) {
    tok_free(&c->prev);
    c->prev = c->cur;
    c->cur = lex_next(&c->lx);
    if (c->lx.has_err && !c->has_err) {
        c->has_err = true;
        if (c->lx.err != c->err) {
            snprintf(c->err, sizeof(c->err), "%s", c->lx.err);
        }
    }
}

static bool comp_check(compiler_t *c, tok_type t) {
    return c->cur.type == t;
}

static bool comp_match(compiler_t *c, tok_type t) {
    if (c->cur.type != t) return false;
    comp_advance(c);
    return true;
}

static void comp_expect(compiler_t *c, tok_type t, const char *msg) {
    if (c->cur.type == t) {
        comp_advance(c);
        return;
    }
    comp_error_at(c, c->cur.line, "%s", msg);
}

static void ensure_gmeta(compiler_t *c, uint32_t count) {
    if (count <= c->gmeta_cap) return;
    uint32_t ncap = c->gmeta_cap ? c->gmeta_cap * 2 : 128;
    while (ncap < count) ncap *= 2;
    global_meta_t *nm = (global_meta_t *)realloc(c->gmeta, ncap * sizeof(global_meta_t));
    if (!nm) {
        comp_error_at(c, c->cur.line, "out of memory");
        return;
    }
    memset(nm + c->gmeta_cap, 0, (ncap - c->gmeta_cap) * sizeof(global_meta_t));
    c->gmeta = nm;
    c->gmeta_cap = ncap;
}

static int32_t ensure_global_slot(compiler_t *c, const char *name, uint32_t len,
                                  bool defining, uint32_t line) {
    int32_t idx = r2_find_global(c->vm, name, len);
    if (idx >= 0) {
        ensure_gmeta(c, (uint32_t)idx + 1);
        if (c->has_err) return -1;
        if (defining) {
            if ((uint32_t)idx < c->vm->builtin_count) {
                comp_error_at(c, line, "cannot redefine builtin '%.*s'", (int)len, name);
                return -1;
            }
            if (c->gmeta[idx].defined && !c->repl_mode) {
                comp_error_at(c, line, "duplicate top-level '%.*s'", (int)len, name);
                return -1;
            }
            c->gmeta[idx].defined = true;
        }
        return idx;
    }
    r2_str *s = r2_str_new(c->vm, name, len);
    if (!s) { comp_error_at(c, line, "out of memory"); return -1; }
    idx = r2_add_global(c->vm, s, R2_VNIL());
    if (idx < 0) { comp_error_at(c, line, "too many globals"); return -1; }
    ensure_gmeta(c, (uint32_t)idx + 1);
    if (c->has_err) return -1;
    c->gmeta[idx].defined = defining;
    if (!defining) {
        c->gmeta[idx].ref_line = line;
        free(c->gmeta[idx].ref_file);
        c->gmeta[idx].ref_file = strdup(c->lx.filename ? c->lx.filename : "<script>");
    }
    return idx;
}

/* ---- Bytecode Emission ---- */

static void emit_byte(compiler_t *c, uint8_t b, uint32_t line) {
    r2_proto *p = c->fn->proto;
    if (p->code_len >= p->code_cap) {
        uint32_t ncap = p->code_cap ? p->code_cap * 2 : 64;
        uint8_t *nc = (uint8_t *)r2_realloc(c->vm, p->code, p->code_cap, ncap);
        uint32_t *nl = (uint32_t *)r2_realloc(c->vm, p->lines,
                                              p->code_cap * sizeof(uint32_t),
                                              ncap * sizeof(uint32_t));
        if (!nc || !nl) {
            if (nc) p->code = nc;
            if (nl) p->lines = nl;
            comp_error_at(c, line, "out of memory");
            return;
        }
        p->code = nc;
        p->lines = nl;
        p->code_cap = ncap;
    }
    p->code[p->code_len] = b;
    p->lines[p->code_len] = line;
    p->code_len++;
}

static void emit_u16(compiler_t *c, uint16_t v, uint32_t line) {
    emit_byte(c, (uint8_t)(v >> 8), line);
    emit_byte(c, (uint8_t)(v & 0xFFu), line);
}

static uint16_t add_const(compiler_t *c, r2_val v, uint32_t line) {
    r2_proto *p = c->fn->proto;
    /* Reuse identical primitive/string constants. */
    if (v.type == R2_INT || v.type == R2_FLOAT || v.type == R2_STR) {
        for (uint32_t i = 0; i < p->const_len; i++) {
            if (r2_val_eq(p->consts[i], v)) return (uint16_t)i;
        }
    }
    if (p->const_len >= 65535u) {
        comp_error_at(c, line, "too many constants in function");
        return 0;
    }
    if (p->const_len >= p->const_cap) {
        uint32_t ncap = p->const_cap ? p->const_cap * 2 : 16;
        r2_val *nc = (r2_val *)r2_realloc(c->vm, p->consts,
                                          p->const_cap * sizeof(r2_val),
                                          ncap * sizeof(r2_val));
        if (!nc) { comp_error_at(c, line, "out of memory"); return 0; }
        p->consts = nc;
        p->const_cap = ncap;
    }
    p->consts[p->const_len] = v;
    return (uint16_t)(p->const_len++);
}

static void emit_const(compiler_t *c, r2_val v, uint32_t line) {
    uint16_t idx = add_const(c, v, line);
    emit_byte(c, OP_CONST, line);
    emit_u16(c, idx, line);
}

static uint32_t emit_jump(compiler_t *c, uint8_t op, uint32_t line) {
    emit_byte(c, op, line);
    uint32_t pos = c->fn->proto->code_len;
    emit_u16(c, 0xFFFFu, line);
    return pos;
}

static void patch_jump(compiler_t *c, uint32_t pos, uint32_t line) {
    r2_proto *p = c->fn->proto;
    uint32_t jump = p->code_len - (pos + 2);
    if (jump > 65535u) {
        comp_error_at(c, line, "jump target too far");
        return;
    }
    p->code[pos] = (uint8_t)(jump >> 8);
    p->code[pos + 1] = (uint8_t)(jump & 0xFFu);
}

static void emit_loop(compiler_t *c, uint32_t target, uint32_t line) {
    emit_byte(c, OP_LOOP, line);
    uint32_t dist = c->fn->proto->code_len + 2 - target;
    if (dist > 65535u) {
        comp_error_at(c, line, "loop body too large");
        return;
    }
    emit_u16(c, (uint16_t)dist, line);
}

/* ---- Locals & Upvalues ---- */

static void fn_init(compiler_t *c, fn_compiler_t *fc, const char *name, uint32_t name_len) {
    memset(fc, 0, sizeof(*fc));
    fc->enclosing = c->fn;
    r2_str *nm = r2_str_new(c->vm, name, name_len);
    r2_str *fl = r2_str_from_cstr(c->vm, c->lx.filename ? c->lx.filename : "<script>");
    fc->proto = r2_proto_new(c->vm, nm, fl);
    /* Slot 0 is reserved for the closure itself on the VM call frame. */
    fc->locals[0].name = strdup("");
    fc->locals[0].len = 0;
    fc->locals[0].depth = 0;
    fc->local_count = 1;
    c->fn = fc;
}

static r2_proto *fn_end(compiler_t *c, uint32_t line) {
    emit_byte(c, OP_NIL, line);
    emit_byte(c, OP_RETURN, line);
    fn_compiler_t *fc = c->fn;
    r2_proto *p = fc->proto;
    if (fc->upval_count > 0) {
        p->upval_count = (uint8_t)fc->upval_count;
        p->upvals = (r2_upval_desc *)r2_realloc(c->vm, NULL, 0,
                                                (size_t)fc->upval_count * sizeof(r2_upval_desc));
        if (p->upvals) {
            memcpy(p->upvals, fc->upvals, (size_t)fc->upval_count * sizeof(r2_upval_desc));
        }
    }
    for (int i = 0; i < fc->local_count; i++) {
        free(fc->locals[i].name);
    }
    c->fn = fc->enclosing;
    return p;
}

static int add_local(compiler_t *c, const char *name, uint32_t len, uint32_t line) {
    fn_compiler_t *fc = c->fn;
    if (fc->local_count >= R2_MAX_LOCALS) {
        comp_error_at(c, line, "too many local variables");
        return -1;
    }
    if (len > 0) {
        for (int i = fc->local_count - 1; i >= 1; i--) {
            if (fc->locals[i].depth < fc->scope_depth) break;
            if (fc->locals[i].len == len && memcmp(fc->locals[i].name, name, len) == 0) {
                comp_error_at(c, line, "duplicate local '%.*s'", (int)len, name);
                return -1;
            }
        }
    }
    int slot = fc->local_count++;
    fc->locals[slot].name = (char *)malloc(len + 1);
    if (len) memcpy(fc->locals[slot].name, name, len);
    fc->locals[slot].name[len] = '\0';
    fc->locals[slot].len = len;
    fc->locals[slot].depth = fc->scope_depth;
    fc->locals[slot].captured = false;
    return slot;
}

static void begin_scope(compiler_t *c) {
    c->fn->scope_depth++;
}

static void pop_locals_to(compiler_t *c, int target_count, uint32_t line, bool emit_only) {
    fn_compiler_t *fc = c->fn;
    for (int i = fc->local_count - 1; i >= target_count; i--) {
        emit_byte(c, fc->locals[i].captured ? OP_CLOSE_UPVAL : OP_POP, line);
        if (!emit_only) {
            free(fc->locals[i].name);
            fc->locals[i].name = NULL;
        }
    }
    if (!emit_only) fc->local_count = target_count;
}

static void end_scope(compiler_t *c, uint32_t line) {
    fn_compiler_t *fc = c->fn;
    fc->scope_depth--;
    while (fc->local_count > 1 && fc->locals[fc->local_count - 1].depth > fc->scope_depth) {
        int i = --fc->local_count;
        emit_byte(c, fc->locals[i].captured ? OP_CLOSE_UPVAL : OP_POP, line);
        free(fc->locals[i].name);
        fc->locals[i].name = NULL;
    }
}

static int resolve_local(fn_compiler_t *fc, const char *name, uint32_t len) {
    for (int i = fc->local_count - 1; i >= 1; i--) {
        if (fc->locals[i].len == len && memcmp(fc->locals[i].name, name, len) == 0) {
            return i;
        }
    }
    return -1;
}

static int add_upval(compiler_t *c, fn_compiler_t *fc, uint8_t idx, bool is_local, uint32_t line) {
    for (int i = 0; i < fc->upval_count; i++) {
        if (fc->upvals[i].index == idx && fc->upvals[i].is_local == (uint8_t)is_local) {
            return i;
        }
    }
    if (fc->upval_count >= R2_MAX_UPVALS) {
        comp_error_at(c, line, "too many captured variables in closure");
        return -1;
    }
    int slot = fc->upval_count++;
    fc->upvals[slot].index = idx;
    fc->upvals[slot].is_local = (uint8_t)is_local;
    return slot;
}

static int resolve_upval(compiler_t *c, fn_compiler_t *fc, const char *name, uint32_t len,
                         uint32_t line) {
    if (!fc->enclosing) return -1;
    int loc = resolve_local(fc->enclosing, name, len);
    if (loc >= 0) {
        if (loc > 255) {
            comp_error_at(c, line, "captured local slot exceeds 255");
            return -1;
        }
        fc->enclosing->locals[loc].captured = true;
        return add_upval(c, fc, (uint8_t)loc, true, line);
    }
    int uv = resolve_upval(c, fc->enclosing, name, len, line);
    if (uv >= 0) {
        return add_upval(c, fc, (uint8_t)uv, false, line);
    }
    return -1;
}

/* ---- Expressions & Statements ---- */

static lval_t parse_expr(compiler_t *c);
static void parse_block(compiler_t *c);
static void parse_stmt(compiler_t *c);
static void parse_func_body(compiler_t *c, const char *name, uint32_t name_len, uint32_t line);

static lval_t parse_primary(compiler_t *c) {
    lval_t lv = {LV_NONE, 0, 0};
    uint32_t line = c->cur.line;
    if (comp_match(c, TK_NIL)) {
        emit_byte(c, OP_NIL, line);
        return lv;
    }
    if (comp_match(c, TK_TRUE)) {
        emit_byte(c, OP_TRUE, line);
        return lv;
    }
    if (comp_match(c, TK_FALSE)) {
        emit_byte(c, OP_FALSE, line);
        return lv;
    }
    if (comp_match(c, TK_INT)) {
        if (c->prev.int_min_mag) {
            comp_error_at(c, line, "integer literal too large");
            return lv;
        }
        emit_const(c, R2_VINT(c->prev.iv), line);
        return lv;
    }
    if (comp_match(c, TK_FLOAT)) {
        emit_const(c, R2_VFLT(c->prev.fv), line);
        return lv;
    }
    if (comp_match(c, TK_STR)) {
        r2_str *s = r2_str_new(c->vm, c->prev.str_buf, c->prev.str_len);
        if (!s) { comp_error_at(c, line, "out of memory"); return lv; }
        emit_const(c, R2_VOBJ(R2_STR, s), line);
        return lv;
    }
    if (comp_match(c, TK_ID)) {
        const char *name = c->prev.start;
        uint32_t len = c->prev.len;
        int loc = resolve_local(c->fn, name, len);
        if (loc >= 0) {
            lv.kind = LV_LOCAL;
            lv.slot = (uint16_t)loc;
            lv.code_pos = c->fn->proto->code_len;
            emit_byte(c, OP_GET_LOCAL, line);
            emit_u16(c, (uint16_t)loc, line);
            return lv;
        }
        int uv = resolve_upval(c, c->fn, name, len, line);
        if (uv >= 0) {
            lv.kind = LV_UPVAL;
            lv.slot = (uint16_t)uv;
            lv.code_pos = c->fn->proto->code_len;
            emit_byte(c, OP_GET_UPVAL, line);
            emit_byte(c, (uint8_t)uv, line);
            return lv;
        }
        int32_t g = ensure_global_slot(c, name, len, false, line);
        if (g < 0) return lv;
        lv.kind = LV_GLOBAL;
        lv.slot = (uint16_t)g;
        lv.code_pos = c->fn->proto->code_len;
        emit_byte(c, OP_GET_GLOBAL, line);
        emit_u16(c, (uint16_t)g, line);
        return lv;
    }
    if (comp_match(c, TK_LP)) {
        parse_expr(c);
        comp_expect(c, TK_RP, "expected ')'");
        return lv;
    }
    if (comp_match(c, TK_LSQ)) {
        uint32_t count = 0;
        if (!comp_check(c, TK_RSQ)) {
            do {
                if (comp_check(c, TK_RSQ)) break; /* allow trailing comma */
                parse_expr(c);
                count++;
                if (count > 65535u) {
                    comp_error_at(c, line, "list literal too large");
                    return lv;
                }
            } while (comp_match(c, TK_COMMA) && !c->has_err);
        }
        comp_expect(c, TK_RSQ, "expected ']'");
        emit_byte(c, OP_LIST, line);
        emit_u16(c, (uint16_t)count, line);
        return lv;
    }
    if (comp_match(c, TK_LB)) {
        uint32_t pairs = 0;
        if (!comp_check(c, TK_RB)) {
            do {
                if (comp_check(c, TK_RB)) break; /* allow trailing comma */
                parse_expr(c);
                comp_expect(c, TK_COLON, "expected ':' after map key");
                parse_expr(c);
                pairs++;
                if (pairs > 65535u) {
                    comp_error_at(c, line, "map literal too large");
                    return lv;
                }
            } while (comp_match(c, TK_COMMA) && !c->has_err);
        }
        comp_expect(c, TK_RB, "expected '}'");
        emit_byte(c, OP_MAP, line);
        emit_u16(c, (uint16_t)pairs, line);
        return lv;
    }
    if (comp_match(c, TK_FUNC)) {
        parse_func_body(c, "<anon>", 6, line);
        return lv;
    }
    comp_error_at(c, line, "expected expression");
    return lv;
}

static lval_t parse_postfix(compiler_t *c) {
    lval_t lv = parse_primary(c);
    while (!c->has_err) {
        uint32_t line = c->cur.line;
        if (comp_match(c, TK_LP)) {
            int argc = 0;
            if (!comp_check(c, TK_RP)) {
                do {
                    parse_expr(c);
                    argc++;
                    if (argc > 255) {
                        comp_error_at(c, line, "too many call arguments");
                        return lv;
                    }
                } while (comp_match(c, TK_COMMA) && !c->has_err);
            }
            comp_expect(c, TK_RP, "expected ')' after arguments");
            emit_byte(c, OP_CALL, line);
            emit_byte(c, (uint8_t)argc, line);
            lv.kind = LV_NONE;
        } else if (comp_match(c, TK_LSQ)) {
            parse_expr(c);
            comp_expect(c, TK_RSQ, "expected ']' after index");
            lv.kind = LV_INDEX;
            lv.code_pos = c->fn->proto->code_len;
            emit_byte(c, OP_GET_INDEX, line);
        } else if (comp_match(c, TK_DOT)) {
            comp_expect(c, TK_ID, "expected vector component (.x, .y, .z, or .w)");
            if (c->has_err) return lv;
            uint8_t comp = 255;
            if (c->prev.len == 1) {
                char ch = c->prev.start[0];
                if (ch == 'x') comp = 0;
                else if (ch == 'y') comp = 1;
                else if (ch == 'z') comp = 2;
                else if (ch == 'w') comp = 3;
            }
            if (comp > 3) {
                comp_error_at(c, line, "only .x, .y, .z, .w vector components are supported. "
                              "For a map use [\"%.*s\"] instead of dot access",
                              (int)c->prev.len, c->prev.start);
                return lv;
            }
            emit_byte(c, OP_GET_VEC, line);
            emit_byte(c, comp, line);
            lv.kind = LV_NONE;
        } else {
            break;
        }
    }
    return lv;
}

static lval_t parse_unary(compiler_t *c) {
    uint32_t line = c->cur.line;
    if (comp_match(c, TK_MINUS)) {
        if (c->cur.type == TK_INT && c->cur.int_min_mag) {
            comp_advance(c);
            emit_const(c, R2_VINT(-2147483647 - 1), line);
            return (lval_t){LV_NONE, 0, 0};
        }
        parse_unary(c);
        emit_byte(c, OP_NEG, line);
        return (lval_t){LV_NONE, 0, 0};
    }
    if (comp_match(c, TK_PLUS)) {
        parse_unary(c);
        return (lval_t){LV_NONE, 0, 0};
    }
    if (comp_match(c, TK_BANG)) {
        parse_unary(c);
        emit_byte(c, OP_NOT, line);
        return (lval_t){LV_NONE, 0, 0};
    }
    if (comp_match(c, TK_TILDE)) {
        parse_unary(c);
        emit_byte(c, OP_BITNOT, line);
        return (lval_t){LV_NONE, 0, 0};
    }
    return parse_postfix(c);
}

static int binop_prec(tok_type t) {
    switch (t) {
        case TK_OR:                         return 1;
        case TK_AND:                        return 2;
        case TK_PIPE:                       return 3;
        case TK_CARET:                      return 4;
        case TK_AMP:                        return 5;
        case TK_EQ: case TK_NEQ:            return 6;
        case TK_LT: case TK_LE:
        case TK_GT: case TK_GE:             return 7;
        case TK_SHL: case TK_SHR:           return 8;
        case TK_PLUS: case TK_MINUS:        return 9;
        case TK_STAR: case TK_SLASH:
        case TK_MOD:                        return 10;
        default:                            return 0;
    }
}

static lval_t parse_binop(compiler_t *c, int min_prec) {
    lval_t lv = parse_unary(c);
    while (!c->has_err) {
        int prec = binop_prec(c->cur.type);
        if (prec < min_prec) break;
        tok_type op = c->cur.type;
        uint32_t line = c->cur.line;
        comp_advance(c);
        lv.kind = LV_NONE;

        if (op == TK_AND) {
            uint32_t end_j = emit_jump(c, OP_JUMP_FALSE_PEEK, line);
            emit_byte(c, OP_POP, line);
            parse_binop(c, prec + 1);
            emit_byte(c, OP_NOT, line);
            emit_byte(c, OP_NOT, line);
            patch_jump(c, end_j, line);
            continue;
        }
        if (op == TK_OR) {
            uint32_t end_j = emit_jump(c, OP_JUMP_TRUE_PEEK, line);
            emit_byte(c, OP_POP, line);
            parse_binop(c, prec + 1);
            emit_byte(c, OP_NOT, line);
            emit_byte(c, OP_NOT, line);
            patch_jump(c, end_j, line);
            continue;
        }

        parse_binop(c, prec + 1);
        switch (op) {
            case TK_PLUS:  emit_byte(c, OP_ADD, line); break;
            case TK_MINUS: emit_byte(c, OP_SUB, line); break;
            case TK_STAR:  emit_byte(c, OP_MUL, line); break;
            case TK_SLASH: emit_byte(c, OP_DIV, line); break;
            case TK_MOD:   emit_byte(c, OP_MOD, line); break;
            case TK_SHL:   emit_byte(c, OP_SHL, line); break;
            case TK_SHR:   emit_byte(c, OP_SHR, line); break;
            case TK_AMP:   emit_byte(c, OP_BITAND, line); break;
            case TK_CARET: emit_byte(c, OP_BITXOR, line); break;
            case TK_PIPE:  emit_byte(c, OP_BITOR, line); break;
            case TK_EQ:    emit_byte(c, OP_EQ, line); break;
            case TK_NEQ:   emit_byte(c, OP_NEQ, line); break;
            case TK_LT:    emit_byte(c, OP_LT, line); break;
            case TK_LE:    emit_byte(c, OP_LE, line); break;
            case TK_GT:    emit_byte(c, OP_GT, line); break;
            case TK_GE:    emit_byte(c, OP_GE, line); break;
            default: break;
        }
    }
    return lv;
}

static lval_t parse_expr(compiler_t *c) {
    return parse_binop(c, 1);
}

static void parse_func_body(compiler_t *c, const char *name, uint32_t name_len, uint32_t line) {
    fn_compiler_t fc;
    fn_init(c, &fc, name, name_len);
    begin_scope(c);

    comp_expect(c, TK_LP, "expected '(' after func");
    int arity = 0;
    if (!comp_check(c, TK_RP)) {
        do {
            comp_expect(c, TK_ID, "expected parameter name");
            if (c->has_err) break;
            if (arity >= R2_MAX_PARAMS) {
                comp_error_at(c, c->prev.line, "too many parameters");
                break;
            }
            add_local(c, c->prev.start, c->prev.len, c->prev.line);
            arity++;
        } while (comp_match(c, TK_COMMA) && !c->has_err);
    }
    comp_expect(c, TK_RP, "expected ')' after parameters");
    fc.proto->arity = (uint8_t)arity;

    comp_expect(c, TK_LB, "expected '{' before function body");
    while (!comp_check(c, TK_RB) && !comp_check(c, TK_EOF) && !c->has_err) {
        parse_stmt(c);
    }
    comp_expect(c, TK_RB, "expected '}' after function body");

    r2_proto *proto = fn_end(c, line);
    if (c->has_err) return;
    uint16_t idx = add_const(c, R2_VOBJ(R2_PROTO, proto), line);
    emit_byte(c, OP_CLOSURE, line);
    emit_u16(c, idx, line);
}

static void parse_block(compiler_t *c) {
    comp_expect(c, TK_LB, "expected '{'");
    begin_scope(c);
    while (!comp_check(c, TK_RB) && !comp_check(c, TK_EOF) && !c->has_err) {
        parse_stmt(c);
    }
    end_scope(c, c->cur.line);
    comp_expect(c, TK_RB, "expected '}'");
}

static void parse_if(compiler_t *c, uint32_t line) {
    parse_expr(c);
    uint32_t then_j = emit_jump(c, OP_JUMP_FALSE, line);
    parse_block(c);
    if (comp_match(c, TK_ELSE)) {
        uint32_t else_j = emit_jump(c, OP_JUMP, c->prev.line);
        patch_jump(c, then_j, c->prev.line);
        if (comp_match(c, TK_IF)) {
            parse_if(c, c->prev.line);
        } else {
            parse_block(c);
        }
        patch_jump(c, else_j, c->cur.line);
    } else {
        patch_jump(c, then_j, c->cur.line);
    }
}

static void parse_while(compiler_t *c, uint32_t line) {
    loop_ctx_t lp;
    memset(&lp, 0, sizeof(lp));
    lp.parent = c->fn->loop;
    lp.cont_offset = c->fn->proto->code_len;
    lp.scope_depth = c->fn->scope_depth;
    lp.local_base = c->fn->local_count;
    c->fn->loop = &lp;

    parse_expr(c);
    uint32_t exit_j = emit_jump(c, OP_JUMP_FALSE, line);
    parse_block(c);
    emit_loop(c, lp.cont_offset, c->cur.line);
    patch_jump(c, exit_j, c->cur.line);
    for (int i = 0; i < lp.break_count; i++) {
        patch_jump(c, lp.breaks[i], c->cur.line);
    }
    c->fn->loop = lp.parent;
}

static void parse_for(compiler_t *c, uint32_t line) {
    comp_expect(c, TK_ID, "expected loop variable name after 'for'");
    if (c->has_err) return;
    char *vname = (char *)malloc(c->prev.len + 1);
    uint32_t vlen = c->prev.len;
    memcpy(vname, c->prev.start, vlen);
    vname[vlen] = '\0';

    comp_expect(c, TK_IN, "expected 'in' after loop variable");
    begin_scope(c);

    /* Hidden $list and $idx slots. */
    parse_expr(c);
    int list_slot = add_local(c, "", 0, line);
    emit_byte(c, OP_NIL, line);
    add_local(c, "", 0, line);
    if (c->has_err || list_slot < 0) {
        free(vname);
        return;
    }
    emit_byte(c, OP_FOR_INIT, line);
    emit_u16(c, (uint16_t)list_slot, line);

    loop_ctx_t lp;
    memset(&lp, 0, sizeof(lp));
    lp.parent = c->fn->loop;
    lp.cont_offset = c->fn->proto->code_len;
    lp.scope_depth = c->fn->scope_depth;
    lp.local_base = c->fn->local_count; /* continue/break pop down to after $idx */
    c->fn->loop = &lp;

    emit_byte(c, OP_FOR_NEXT, line);
    emit_u16(c, (uint16_t)list_slot, line);
    uint32_t exit_j = c->fn->proto->code_len;
    emit_u16(c, 0xFFFFu, line);

    /* Loop variable lives in its own per-iteration scope so closures capture each iteration! */
    begin_scope(c);
    add_local(c, vname, vlen, line);
    free(vname);

    comp_expect(c, TK_LB, "expected '{' before for body");
    while (!comp_check(c, TK_RB) && !comp_check(c, TK_EOF) && !c->has_err) {
        parse_stmt(c);
    }
    comp_expect(c, TK_RB, "expected '}' after for body");

    end_scope(c, c->cur.line); /* pops/closes loop variable */
    emit_loop(c, lp.cont_offset, c->cur.line);
    patch_jump(c, exit_j, c->cur.line);
    for (int i = 0; i < lp.break_count; i++) {
        patch_jump(c, lp.breaks[i], c->cur.line);
    }
    c->fn->loop = lp.parent;
    end_scope(c, c->cur.line); /* pops $idx and $list */
}

static void parse_var_decl(compiler_t *c, uint32_t line) {
    comp_expect(c, TK_ID, "expected variable name");
    if (c->has_err) return;
    char *name = (char *)malloc(c->prev.len + 1);
    uint32_t len = c->prev.len;
    memcpy(name, c->prev.start, len);
    name[len] = '\0';

    comp_expect(c, TK_ASGN, "expected '=' in var declaration");
    parse_expr(c);
    comp_expect(c, TK_SEMI, "expected ';' after var declaration");
    if (c->has_err) { free(name); return; }

    if (c->fn->scope_depth == 0) {
        int32_t g = ensure_global_slot(c, name, len, true, line);
        free(name);
        if (g < 0) return;
        emit_byte(c, OP_SET_GLOBAL, line);
        emit_u16(c, (uint16_t)g, line);
        emit_byte(c, OP_POP, line);
    } else {
        add_local(c, name, len, line);
        free(name);
    }
}

static void parse_func_decl(compiler_t *c, uint32_t line) {
    comp_expect(c, TK_ID, "expected function name");
    if (c->has_err) return;
    char *name = (char *)malloc(c->prev.len + 1);
    uint32_t len = c->prev.len;
    memcpy(name, c->prev.start, len);
    name[len] = '\0';

    bool ignore_main = c->is_import && c->fn->scope_depth == 0 &&
                       len == 4 && memcmp(name, "main", 4) == 0;

    int32_t g = -1;
    int loc = -1;
    if (!ignore_main) {
        if (c->fn->scope_depth == 0) {
            g = ensure_global_slot(c, name, len, true, line);
        } else {
            /* Reserve local slot before compiling body so local recursive calls work. */
            emit_byte(c, OP_NIL, line);
            loc = add_local(c, name, len, line);
        }
    }
    if (c->has_err) { free(name); return; }

    parse_func_body(c, name, len, line);
    free(name);
    if (c->has_err) return;

    if (ignore_main) {
        emit_byte(c, OP_POP, line);
    } else if (c->fn->scope_depth == 0) {
        emit_byte(c, OP_SET_GLOBAL, line);
        emit_u16(c, (uint16_t)g, line);
        emit_byte(c, OP_POP, line);
    } else {
        emit_byte(c, OP_SET_LOCAL, line);
        emit_u16(c, (uint16_t)loc, line);
        emit_byte(c, OP_POP, line);
    }
}

static void parse_file_contents(compiler_t *c);

static char *read_text_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || sz > 4 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
    bool err = ferror(f) != 0;
    fclose(f);
    if (err || n != (size_t)sz) { free(buf); return NULL; }
    buf[n] = '\0';
    *out_len = n;
    return buf;
}

static void dir_of_path(const char *path, char *out, size_t cap) {
    const char *slash = strrchr(path, '/');
    if (!slash) {
        snprintf(out, cap, ".");
    } else if (slash == path) {
        snprintf(out, cap, "/");
    } else {
        size_t n = (size_t)(slash - path);
        if (n >= cap) n = cap - 1;
        memcpy(out, path, n);
        out[n] = '\0';
    }
}

static void parse_import_decl(compiler_t *c, uint32_t line) {
    if (c->fn->scope_depth != 0 || c->fn->enclosing != NULL) {
        comp_error_at(c, line, "'import' is only allowed at top level");
        return;
    }
    comp_expect(c, TK_STR, "expected module path string after 'import'");
    if (c->has_err) return;
    char mod[256];
    if (c->prev.str_len == 0 || c->prev.str_len >= sizeof(mod) - 8 ||
        memchr(c->prev.str_buf, '\0', c->prev.str_len) != NULL) {
        comp_error_at(c, line, "invalid import path");
        return;
    }
    memcpy(mod, c->prev.str_buf, c->prev.str_len);
    mod[c->prev.str_len] = '\0';
    comp_expect(c, TK_SEMI, "expected ';' after import");
    if (c->has_err) return;

    char full[600];
    bool has_ext = c->prev.str_len >= 4 && strcmp(mod + c->prev.str_len - 4, ".ra2") == 0;
    int pn;
    if (mod[0] == '/') {
        pn = snprintf(full, sizeof(full), "%s%s", mod, has_ext ? "" : ".ra2");
    } else if (c->base_dir[0] && strcmp(c->base_dir, ".") != 0) {
        if (strcmp(c->base_dir, "/") == 0) {
            pn = snprintf(full, sizeof(full), "/%s%s", mod, has_ext ? "" : ".ra2");
        } else {
            pn = snprintf(full, sizeof(full), "%s/%s%s", c->base_dir, mod, has_ext ? "" : ".ra2");
        }
    } else {
        pn = snprintf(full, sizeof(full), "%s%s", mod, has_ext ? "" : ".ra2");
    }
    if (pn < 0 || (size_t)pn >= sizeof(full)) {
        comp_error_at(c, line, "import path too long");
        return;
    }

    char resolved[600];
    if (!r2_resolve_path(c->vm, full, resolved, sizeof(resolved))) {
        comp_error_at(c, line, "import outside allowed directory: %s", mod);
        return;
    }
    for (int i = 0; i < c->nimported; i++) {
        if (strcmp(c->imported[i], resolved) == 0) return;
    }
    for (int i = 0; i < c->nimporting; i++) {
        if (strcmp(c->importing[i], resolved) == 0) {
            comp_error_at(c, line, "circular import: %s", mod);
            return;
        }
    }
    if (c->nimporting >= R2_MAX_IMPORTS || c->nimported >= R2_MAX_IMPORTS) {
        comp_error_at(c, line, "too many imports");
        return;
    }

    size_t flen = 0;
    char *fsrc = read_text_file(resolved, &flen);
    if (!fsrc) {
        comp_error_at(c, line, "cannot read import '%s'", resolved);
        return;
    }

    /* Save lexer & parser state and compile the imported file into the same init chunk. */
    lexer_t saved_lx = c->lx;
    token_t saved_cur = c->cur;
    token_t saved_prev = c->prev;
    bool saved_imp = c->is_import;
    char saved_dir[512];
    memcpy(saved_dir, c->base_dir, sizeof(saved_dir));

    memset(&c->cur, 0, sizeof(c->cur));
    memset(&c->prev, 0, sizeof(c->prev));
    memset(&c->lx, 0, sizeof(c->lx));
    c->lx.src = fsrc;
    c->lx.len = flen;
    c->lx.line = 1;
    c->lx.filename = resolved;
    c->lx.err = c->err;
    c->lx.err_cap = sizeof(c->err);
    c->is_import = true;
    dir_of_path(resolved, c->base_dir, sizeof(c->base_dir));

    char *imp_copy = strdup(resolved);
    if (!imp_copy) {
        free(fsrc);
        c->lx = saved_lx;
        c->cur = saved_cur;
        c->prev = saved_prev;
        c->is_import = saved_imp;
        memcpy(c->base_dir, saved_dir, sizeof(saved_dir));
        comp_error_at(c, line, "out of memory");
        return;
    }
    c->importing[c->nimporting++] = imp_copy;
    comp_advance(c);
    parse_file_contents(c);
    tok_free(&c->cur);
    tok_free(&c->prev);

    free(c->importing[--c->nimporting]);
    if (!c->has_err) {
        char *done_copy = strdup(resolved);
        if (done_copy) c->imported[c->nimported++] = done_copy;
        else comp_error_at(c, line, "out of memory");
    }

    free(fsrc);
    c->lx = saved_lx;
    c->cur = saved_cur;
    c->prev = saved_prev;
    c->is_import = saved_imp;
    memcpy(c->base_dir, saved_dir, sizeof(c->base_dir));
}

static void parse_stmt(compiler_t *c) {
    uint32_t line = c->cur.line;
    if (comp_match(c, TK_SEMI)) return;
    if (comp_match(c, TK_VAR)) { parse_var_decl(c, line); return; }
    if (comp_match(c, TK_FUNC)) {
        if (comp_check(c, TK_ID)) {
            parse_func_decl(c, line);
            return;
        }
        /* Anonymous func used as expression statement (rare). */
        parse_func_body(c, "<anon>", 6, line);
        comp_expect(c, TK_SEMI, "expected ';'");
        emit_byte(c, OP_POP, line);
        return;
    }
    if (comp_match(c, TK_IMPORT)) { parse_import_decl(c, line); return; }
    if (comp_match(c, TK_IF)) { parse_if(c, line); return; }
    if (comp_match(c, TK_WHILE)) { parse_while(c, line); return; }
    if (comp_match(c, TK_FOR)) { parse_for(c, line); return; }
    if (comp_match(c, TK_LB)) {
        begin_scope(c);
        while (!comp_check(c, TK_RB) && !comp_check(c, TK_EOF) && !c->has_err) {
            parse_stmt(c);
        }
        end_scope(c, c->cur.line);
        comp_expect(c, TK_RB, "expected '}'");
        return;
    }
    if (comp_match(c, TK_BREAK)) {
        if (!c->fn->loop) {
            comp_error_at(c, line, "'break' outside loop");
            return;
        }
        comp_expect(c, TK_SEMI, "expected ';' after 'break'");
        pop_locals_to(c, c->fn->loop->local_base, line, true);
        if (c->fn->loop->break_count >= R2_MAX_BREAKS) {
            comp_error_at(c, line, "too many breaks in loop");
            return;
        }
        c->fn->loop->breaks[c->fn->loop->break_count++] = emit_jump(c, OP_JUMP, line);
        return;
    }
    if (comp_match(c, TK_CONTINUE)) {
        if (!c->fn->loop) {
            comp_error_at(c, line, "'continue' outside loop");
            return;
        }
        comp_expect(c, TK_SEMI, "expected ';' after 'continue'");
        pop_locals_to(c, c->fn->loop->local_base, line, true);
        emit_loop(c, c->fn->loop->cont_offset, line);
        return;
    }
    if (comp_match(c, TK_RETURN)) {
        if (comp_match(c, TK_SEMI)) {
            emit_byte(c, OP_NIL, line);
        } else {
            parse_expr(c);
            comp_expect(c, TK_SEMI, "expected ';' after return value");
        }
        emit_byte(c, OP_RETURN, line);
        return;
    }

    lval_t lv = parse_expr(c);
    if (c->has_err) return;

    tok_type asgn = c->cur.type;
    if (asgn == TK_ASGN || asgn == TK_PLUSEQ || asgn == TK_MINUSEQ ||
        asgn == TK_STAREQ || asgn == TK_SLASHEQ) {
        uint32_t aline = c->cur.line;
        comp_advance(c);
        if (lv.kind == LV_NONE) {
            comp_error_at(c, aline, "invalid assignment target");
            return;
        }
        uint8_t compound_op = 0;
        if (asgn == TK_PLUSEQ) compound_op = OP_ADD;
        else if (asgn == TK_MINUSEQ) compound_op = OP_SUB;
        else if (asgn == TK_STAREQ) compound_op = OP_MUL;
        else if (asgn == TK_SLASHEQ) compound_op = OP_DIV;

        if (lv.kind == LV_INDEX) {
            /* Rewind the trailing 1-byte OP_GET_INDEX (leaves obj, idx on stack). */
            c->fn->proto->code_len = lv.code_pos;
            if (compound_op) {
                emit_byte(c, OP_DUP2, aline);
                emit_byte(c, OP_GET_INDEX, aline);
                parse_expr(c);
                emit_byte(c, compound_op, aline);
            } else {
                parse_expr(c);
            }
            emit_byte(c, OP_SET_INDEX, aline);
            emit_byte(c, OP_POP, aline);
        } else {
            if (!compound_op) {
                /* Rewind the trailing OP_GET_{LOCAL,UPVAL,GLOBAL}. */
                c->fn->proto->code_len = lv.code_pos;
                parse_expr(c);
            } else {
                /* Keep OP_GET_* value on stack, evaluate RHS, apply op. */
                parse_expr(c);
                emit_byte(c, compound_op, aline);
            }
            if (lv.kind == LV_LOCAL) {
                emit_byte(c, OP_SET_LOCAL, aline);
                emit_u16(c, lv.slot, aline);
            } else if (lv.kind == LV_UPVAL) {
                emit_byte(c, OP_SET_UPVAL, aline);
                emit_byte(c, (uint8_t)lv.slot, aline);
            } else {
                emit_byte(c, OP_SET_GLOBAL, aline);
                emit_u16(c, lv.slot, aline);
            }
            emit_byte(c, OP_POP, aline);
        }
        comp_expect(c, TK_SEMI, "expected ';' after assignment");
        return;
    }

    comp_expect(c, TK_SEMI, "expected ';'");
    emit_byte(c, OP_POP, line);
}

static void parse_file_contents(compiler_t *c) {
    while (!comp_check(c, TK_EOF) && !c->has_err) {
        if (c->fn->scope_depth == 0 && !c->repl_mode) {
            /* Top-level in files allows var, func, import, and ';'. */
            if (comp_check(c, TK_SEMI) || comp_check(c, TK_VAR) ||
                comp_check(c, TK_FUNC) || comp_check(c, TK_IMPORT)) {
                parse_stmt(c);
            } else {
                comp_error_at(c, c->cur.line, "expected top-level var, func, or import");
                return;
            }
        } else {
            parse_stmt(c);
        }
    }
}

static void compiler_cleanup(compiler_t *c) {
    tok_free(&c->cur);
    tok_free(&c->prev);
    for (uint32_t i = 0; i < c->gmeta_cap; i++) free(c->gmeta[i].ref_file);
    free(c->gmeta);
    for (int i = 0; i < c->nimported; i++) free(c->imported[i]);
    for (int i = 0; i < c->nimporting; i++) free(c->importing[i]);
}

r2_closure *r2_compile_source(r2_vm *vm, const char *src, size_t len, const char *filename,
                              const char *base_dir, bool repl_mode) {
    vm->gc_paused++;
    compiler_t c;
    memset(&c, 0, sizeof(c));
    c.vm = vm;
    c.repl_mode = repl_mode;
    c.lx.src = src;
    c.lx.len = len;
    c.lx.line = 1;
    c.lx.filename = filename ? filename : "<script>";
    c.lx.err = c.err;
    c.lx.err_cap = sizeof(c.err);
    if (base_dir) snprintf(c.base_dir, sizeof(c.base_dir), "%s", base_dir);

    /* Snapshot existing globals so REPL rollback & already-defined globals work. */
    uint32_t saved_globals = vm->global_count;
    ensure_gmeta(&c, vm->global_count);
    for (uint32_t i = 0; i < vm->global_count; i++) {
        c.gmeta[i].defined = true;
    }

    fn_compiler_t top;
    fn_init(&c, &top, "<script>", 8);
    comp_advance(&c);
    parse_file_contents(&c);
    r2_proto *proto = fn_end(&c, c.cur.line);

    /* Verify every referenced global was actually defined. */
    if (!c.has_err) {
        for (uint32_t i = vm->builtin_count; i < vm->global_count; i++) {
            if (!c.gmeta[i].defined) {
                snprintf(c.err, sizeof(c.err), "%s:%u: undefined identifier '%s'",
                         c.gmeta[i].ref_file ? c.gmeta[i].ref_file : "<script>",
                         (unsigned)c.gmeta[i].ref_line,
                         vm->global_names[i]->data);
                c.has_err = true;
                break;
            }
        }
    }

    r2_closure *cl = NULL;
    if (c.has_err) {
        vm->global_count = saved_globals;
        r2_error(vm, "%s", c.err);
    } else {
        cl = r2_closure_new(vm, proto);
    }
    compiler_cleanup(&c);
    vm->gc_paused--;
    return cl;
}

/* ---- R2BG Binary Bundle Serializer, Asset Packer & Loader ---- */

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool oom;
} bytebuf_t;

static void bb_write(bytebuf_t *b, const void *src, size_t n) {
    if (b->oom || n == 0) return;
    if (b->len + n > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 1024;
        while (ncap < b->len + n) ncap *= 2;
        uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
        if (!nd) { b->oom = true; return; }
        b->data = nd;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void bb_u8(bytebuf_t *b, uint8_t v)   { bb_write(b, &v, 1); }
static void bb_u32(bytebuf_t *b, uint32_t v) { bb_write(b, &v, 4); }
static void bb_i32(bytebuf_t *b, int32_t v)  { bb_write(b, &v, 4); }
static void bb_f32(bytebuf_t *b, float v)    { bb_write(b, &v, 4); }
static void bb_str(bytebuf_t *b, const r2_str *s) {
    uint32_t len = s ? s->len : 0;
    bb_u32(b, len);
    if (len) bb_write(b, s->data, len);
}

typedef struct {
    r2_proto **items;
    uint32_t len;
    uint32_t cap;
} proto_vec_t;

static int32_t collect_protos(proto_vec_t *pv, r2_proto *p) {
    for (uint32_t i = 0; i < pv->len; i++) {
        if (pv->items[i] == p) return (int32_t)i;
    }
    if (pv->len == pv->cap) {
        uint32_t ncap = pv->cap ? pv->cap * 2 : 32;
        r2_proto **ni = (r2_proto **)realloc(pv->items, ncap * sizeof(*ni));
        if (!ni) return -1;
        pv->items = ni;
        pv->cap = ncap;
    }
    int32_t id = (int32_t)pv->len++;
    pv->items[id] = p;
    for (uint32_t i = 0; i < p->const_len; i++) {
        if (p->consts[i].type == R2_PROTO && p->consts[i].obj &&
            p->consts[i].obj->type == OBJ_PROTO) {
            if (collect_protos(pv, (r2_proto *)p->consts[i].obj) < 0) return -1;
        }
    }
    return id;
}

static int32_t find_proto_id(const proto_vec_t *pv, const r2_proto *p) {
    for (uint32_t i = 0; i < pv->len; i++) {
        if (pv->items[i] == p) return (int32_t)i;
    }
    return -1;
}

typedef struct {
    char *rel_path;
    uint8_t *bytes;
    uint32_t size;
} packed_asset_t;

typedef struct {
    packed_asset_t *items;
    uint32_t len;
    uint32_t cap;
    bool err;
    char msg[128];
} asset_vec_t;

static void scan_assets_dir(asset_vec_t *av, const char *root_dir, const char *rel_prefix) {
    char dir_path[512];
    int dn = rel_prefix[0] ? snprintf(dir_path, sizeof(dir_path), "%s/%s", root_dir, rel_prefix)
                           : snprintf(dir_path, sizeof(dir_path), "%s", root_dir);
    if (dn < 0 || (size_t)dn >= sizeof(dir_path)) return;

    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && !av->err) {
        if (ent->d_name[0] == '.') continue;
        char full[1024], rel[512];
        int fn = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        int rn = rel_prefix[0] ? snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, ent->d_name)
                               : snprintf(rel, sizeof(rel), "%s", ent->d_name);
        if (fn < 0 || (size_t)fn >= sizeof(full) || rn < 0 || (size_t)rn >= sizeof(rel)) {
            av->err = true;
            snprintf(av->msg, sizeof(av->msg), "asset path too long");
            break;
        }

        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_assets_dir(av, root_dir, rel);
        } else if (S_ISREG(st.st_mode)) {
            if (st.st_size < 0 || (uint64_t)st.st_size > 64u * 1024u * 1024u) {
                av->err = true;
                snprintf(av->msg, sizeof(av->msg), "asset too large: %.80s", rel);
                break;
            }
            FILE *f = fopen(full, "rb");
            if (!f) {
                av->err = true;
                snprintf(av->msg, sizeof(av->msg), "cannot read asset: %.80s", rel);
                break;
            }
            uint32_t sz = (uint32_t)st.st_size;
            uint8_t *data = sz ? (uint8_t *)malloc(sz) : NULL;
            if (sz && (!data || fread(data, 1, sz, f) != sz)) {
                free(data);
                fclose(f);
                av->err = true;
                snprintf(av->msg, sizeof(av->msg), "failed reading asset: %.80s", rel);
                break;
            }
            fclose(f);
            if (av->len == av->cap) {
                uint32_t ncap = av->cap ? av->cap * 2 : 16;
                packed_asset_t *ni = (packed_asset_t *)realloc(av->items, ncap * sizeof(*ni));
                if (!ni) { free(data); av->err = true; snprintf(av->msg, sizeof(av->msg), "out of memory"); break; }
                av->items = ni;
                av->cap = ncap;
            }
            av->items[av->len].rel_path = strdup(rel);
            av->items[av->len].bytes = data;
            av->items[av->len].size = sz;
            av->len++;
        }
    }
    closedir(d);
}

static void free_asset_vec(asset_vec_t *av) {
    for (uint32_t i = 0; i < av->len; i++) {
        free(av->items[i].rel_path);
        free(av->items[i].bytes);
    }
    free(av->items);
}

enum {
    C_TAG_NIL = 0,
    C_TAG_INT = 1,
    C_TAG_FLOAT = 2,
    C_TAG_STR = 3,
    C_TAG_PROTO = 4,
};

void *rabbit2_build(const char *main_path, const char *assets_dir, size_t *out_size,
                    char *err_buf, size_t err_cap) {
    size_t src_len = 0;
    char *src = read_text_file(main_path, &src_len);
    if (!src) {
        if (err_buf) snprintf(err_buf, err_cap, "cannot read %s", main_path);
        return NULL;
    }
    char base_dir[512];
    dir_of_path(main_path, base_dir, sizeof(base_dir));

    r2_vm vm;
    r2_vm_init(&vm);
    r2_register_builtins(&vm, false);
    vm.file_root = base_dir;

    const char *base_name = strrchr(main_path, '/');
    base_name = base_name ? base_name + 1 : main_path;

    r2_closure *init_cl = r2_compile_source(&vm, src, src_len, base_name, base_dir, false);
    free(src);
    if (!init_cl || vm.has_error) {
        if (err_buf) snprintf(err_buf, err_cap, "%s", vm.error[0] ? vm.error : "compile error");
        r2_vm_free(&vm);
        return NULL;
    }

    int32_t main_g = r2_find_global(&vm, "main", 4);
    if (main_g >= 0 && (uint32_t)main_g < vm.builtin_count) main_g = -1;

    proto_vec_t pv = {0};
    if (collect_protos(&pv, init_cl->proto) < 0) {
        if (err_buf) snprintf(err_buf, err_cap, "out of memory");
        free(pv.items);
        r2_vm_free(&vm);
        return NULL;
    }

    /* Serialize code section. */
    bytebuf_t code_buf = {0};
    uint32_t user_globals = vm.global_count - vm.builtin_count;
    for (uint32_t i = 0; i < user_globals; i++) {
        bb_str(&code_buf, vm.global_names[vm.builtin_count + i]);
    }
    for (uint32_t i = 0; i < pv.len; i++) {
        r2_proto *p = pv.items[i];
        bb_str(&code_buf, p->name);
        bb_str(&code_buf, p->file);
        bb_u8(&code_buf, p->arity);
        bb_u8(&code_buf, p->upval_count);
        for (uint8_t u = 0; u < p->upval_count; u++) {
            bb_u8(&code_buf, p->upvals[u].index);
            bb_u8(&code_buf, p->upvals[u].is_local);
        }
        bb_u32(&code_buf, p->code_len);
        bb_write(&code_buf, p->code, p->code_len);
        for (uint32_t k = 0; k < p->code_len; k++) bb_u32(&code_buf, p->lines[k]);
        bb_u32(&code_buf, p->const_len);
        for (uint32_t k = 0; k < p->const_len; k++) {
            r2_val cv = p->consts[k];
            if (cv.type == R2_INT) {
                bb_u8(&code_buf, C_TAG_INT);
                bb_i32(&code_buf, cv.i);
            } else if (cv.type == R2_FLOAT) {
                bb_u8(&code_buf, C_TAG_FLOAT);
                bb_f32(&code_buf, cv.f);
            } else if (cv.type == R2_PROTO && cv.obj && cv.obj->type == OBJ_PROTO) {
                bb_u8(&code_buf, C_TAG_PROTO);
                bb_u32(&code_buf, (uint32_t)find_proto_id(&pv, (r2_proto *)cv.obj));
            } else if (cv.type == R2_STR) {
                bb_u8(&code_buf, C_TAG_STR);
                bb_str(&code_buf, (r2_str *)cv.obj);
            } else {
                bb_u8(&code_buf, C_TAG_NIL);
            }
        }
    }

    /* Pack optional src/assets/ directory. */
    asset_vec_t av = {0};
    if (assets_dir && assets_dir[0]) {
        scan_assets_dir(&av, assets_dir, "");
    }
    if (av.err || code_buf.oom) {
        if (err_buf) snprintf(err_buf, err_cap, "%s", av.err ? av.msg : "out of memory");
        free_asset_vec(&av);
        free(code_buf.data);
        free(pv.items);
        r2_vm_free(&vm);
        return NULL;
    }

    /* Serialize assets section: TOC entries, then names, then raw asset bytes. */
    bytebuf_t asset_buf = {0};
    if (av.len > 0) {
        uint32_t toc_bytes = av.len * (uint32_t)sizeof(r2_asset_toc_entry);
        uint32_t names_start = toc_bytes;
        uint32_t names_cur = names_start;
        for (uint32_t i = 0; i < av.len; i++) {
            names_cur += (uint32_t)strlen(av.items[i].rel_path) + 1;
        }
        uint32_t data_cur = (names_cur + 7u) & ~7u;
        uint32_t npos = names_start, dpos = data_cur;
        for (uint32_t i = 0; i < av.len; i++) {
            uint32_t nlen = (uint32_t)strlen(av.items[i].rel_path);
            r2_asset_toc_entry e = {npos, nlen, dpos, av.items[i].size};
            bb_write(&asset_buf, &e, sizeof(e));
            npos += nlen + 1;
            dpos = (dpos + av.items[i].size + 7u) & ~7u;
        }
        for (uint32_t i = 0; i < av.len; i++) {
            bb_write(&asset_buf, av.items[i].rel_path, strlen(av.items[i].rel_path) + 1);
        }
        while (asset_buf.len < data_cur) bb_u8(&asset_buf, 0);
        for (uint32_t i = 0; i < av.len; i++) {
            if (av.items[i].size) bb_write(&asset_buf, av.items[i].bytes, av.items[i].size);
            while (asset_buf.len & 7u) bb_u8(&asset_buf, 0);
        }
    }

    uint64_t code_off64 = ((uint64_t)sizeof(r2_bundle_header) + 7ull) & ~7ull;
    uint64_t assets_off64 = (code_off64 + code_buf.len + 7ull) & ~7ull;
    uint64_t total64 = assets_off64 + asset_buf.len;
    if (total64 > 0x7FFFFFFFull) {
        if (err_buf) snprintf(err_buf, err_cap, "bundle too large");
        free_asset_vec(&av);
        free(asset_buf.data);
        free(code_buf.data);
        free(pv.items);
        r2_vm_free(&vm);
        return NULL;
    }
    uint32_t code_off = (uint32_t)code_off64;
    uint32_t assets_off = (uint32_t)assets_off64;
    uint32_t total = (uint32_t)total64;

    r2_bundle_header hdr = {
        .magic = R2_BUNDLE_MAGIC,
        .version = R2_BUNDLE_VERSION,
        .builtin_count = vm.builtin_count,
        .global_count = vm.global_count,
        .proto_count = pv.len,
        .main_global = main_g,
        .asset_count = av.len,
        .code_offset = code_off,
        .code_size = (uint32_t)code_buf.len,
        .assets_offset = assets_off,
        .assets_size = (uint32_t)asset_buf.len,
        .total_size = total,
    };

    uint8_t *image = asset_buf.oom ? NULL : (uint8_t *)calloc(1, total);
    if (!image) {
        if (err_buf) snprintf(err_buf, err_cap, "out of memory");
    } else {
        memcpy(image, &hdr, sizeof(hdr));
        if (code_buf.len) memcpy(image + code_off, code_buf.data, code_buf.len);
        if (asset_buf.len) memcpy(image + assets_off, asset_buf.data, asset_buf.len);
        *out_size = total;
    }

    free_asset_vec(&av);
    free(asset_buf.data);
    free(code_buf.data);
    free(pv.items);
    r2_vm_free(&vm);
    return image;
}

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t pos;
    bool err;
} reader_t;

static bool rd_bytes(reader_t *r, void *dst, size_t n) {
    if (r->err || n > r->len - r->pos) { r->err = true; return false; }
    if (n && dst) memcpy(dst, r->p + r->pos, n);
    r->pos += n;
    return true;
}

static uint8_t rd_u8(reader_t *r)   { uint8_t v = 0;  rd_bytes(r, &v, 1); return v; }
static uint32_t rd_u32(reader_t *r) { uint32_t v = 0; rd_bytes(r, &v, 4); return v; }
static int32_t rd_i32(reader_t *r)  { int32_t v = 0;  rd_bytes(r, &v, 4); return v; }
static float rd_f32(reader_t *r)    { float v = 0;    rd_bytes(r, &v, 4); return v; }

static r2_str *rd_str(reader_t *r, r2_vm *vm) {
    uint32_t len = rd_u32(r);
    if (r->err || len > r->len - r->pos) { r->err = true; return NULL; }
    r2_str *s = r2_str_new(vm, (const char *)(r->p + r->pos), len);
    r->pos += len;
    if (!s) r->err = true;
    return s;
}

static bool verify_proto_bytecode(const r2_proto *p, uint32_t global_count) {
    if (!p->code || p->code_len == 0) return false;
    uint32_t i = 0;
    while (i < p->code_len) {
        uint8_t op = p->code[i++];
        switch ((r2_opcode)op) {
            case OP_NIL: case OP_TRUE: case OP_FALSE:
            case OP_POP: case OP_DUP: case OP_DUP2: case OP_CLOSE_UPVAL:
            case OP_GET_INDEX: case OP_SET_INDEX:
            case OP_NEG: case OP_NOT: case OP_BITNOT:
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
            case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR:
            case OP_EQ: case OP_NEQ: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
            case OP_RETURN:
                break;
            case OP_GET_UPVAL:
            case OP_SET_UPVAL:
                if (i >= p->code_len || p->code[i] >= p->upval_count) return false;
                i++;
                break;
            case OP_GET_VEC:
                if (i >= p->code_len || p->code[i] > 3) return false;
                i++;
                break;
            case OP_CALL:
                if (i >= p->code_len) return false;
                i++;
                break;
            case OP_CONST:
            case OP_CLOSURE: {
                if (i + 2 > p->code_len) return false;
                uint16_t idx = (uint16_t)(((uint16_t)p->code[i] << 8) | p->code[i + 1]);
                i += 2;
                if (idx >= p->const_len) return false;
                if (op == OP_CONST) {
                    if (p->consts[idx].type == R2_PROTO) return false;
                } else {
                    if (p->consts[idx].type != R2_PROTO || !p->consts[idx].obj ||
                        p->consts[idx].obj->type != OBJ_PROTO) {
                        return false;
                    }
                    const r2_proto *sub = (const r2_proto *)p->consts[idx].obj;
                    for (uint8_t u = 0; u < sub->upval_count; u++) {
                        if (!sub->upvals[u].is_local && sub->upvals[u].index >= p->upval_count) {
                            return false;
                        }
                    }
                }
                break;
            }
            case OP_GET_GLOBAL:
            case OP_SET_GLOBAL: {
                if (i + 2 > p->code_len) return false;
                uint16_t idx = (uint16_t)(((uint16_t)p->code[i] << 8) | p->code[i + 1]);
                i += 2;
                if (idx >= global_count) return false;
                break;
            }
            case OP_GET_LOCAL:
            case OP_SET_LOCAL: {
                if (i + 2 > p->code_len) return false;
                uint16_t slot = (uint16_t)(((uint16_t)p->code[i] << 8) | p->code[i + 1]);
                i += 2;
                if (slot >= R2_STACK_MAX) return false;
                break;
            }
            case OP_LIST:
            case OP_MAP:
                if (i + 2 > p->code_len) return false;
                i += 2;
                break;
            case OP_FOR_INIT: {
                if (i + 2 > p->code_len) return false;
                uint16_t slot = (uint16_t)(((uint16_t)p->code[i] << 8) | p->code[i + 1]);
                i += 2;
                if ((uint32_t)slot + 1u >= R2_STACK_MAX) return false;
                break;
            }
            case OP_JUMP:
            case OP_JUMP_FALSE:
            case OP_JUMP_FALSE_PEEK:
            case OP_JUMP_TRUE_PEEK: {
                if (i + 2 > p->code_len) return false;
                uint16_t off = (uint16_t)(((uint16_t)p->code[i] << 8) | p->code[i + 1]);
                i += 2;
                if (i + off > p->code_len) return false;
                break;
            }
            case OP_LOOP: {
                if (i + 2 > p->code_len) return false;
                uint16_t off = (uint16_t)(((uint16_t)p->code[i] << 8) | p->code[i + 1]);
                i += 2;
                if (off > i) return false;
                break;
            }
            case OP_FOR_NEXT: {
                if (i + 4 > p->code_len) return false;
                uint16_t slot = (uint16_t)(((uint16_t)p->code[i] << 8) | p->code[i + 1]);
                uint16_t off = (uint16_t)(((uint16_t)p->code[i + 2] << 8) | p->code[i + 3]);
                i += 4;
                if ((uint32_t)slot + 1u >= R2_STACK_MAX || i + off > p->code_len) return false;
                break;
            }
            default:
                return false;
        }
    }
    return p->code[p->code_len - 1] == OP_RETURN;
}

bool r2_bundle_load(r2_vm *vm, const void *data, size_t max_size,
                    r2_closure **out_init, int32_t *out_main_global) {
    if (!data || max_size < sizeof(r2_bundle_header)) {
        r2_error(vm, "invalid Rabbit2 image");
        return false;
    }
    r2_bundle_header hdr;
    memcpy(&hdr, data, sizeof(hdr));
    if (hdr.magic != R2_BUNDLE_MAGIC || hdr.version != R2_BUNDLE_VERSION ||
        hdr.builtin_count != vm->builtin_count ||
        hdr.global_count < hdr.builtin_count || hdr.global_count > 65535u ||
        hdr.proto_count == 0 || hdr.proto_count > 65535u ||
        hdr.total_size < sizeof(r2_bundle_header) || hdr.total_size > max_size ||
        hdr.code_offset > hdr.total_size || hdr.code_size > hdr.total_size - hdr.code_offset ||
        hdr.assets_offset > hdr.total_size || hdr.assets_size > hdr.total_size - hdr.assets_offset ||
        (hdr.main_global >= 0 && (uint32_t)hdr.main_global >= hdr.global_count)) {
        r2_error(vm, "invalid or incompatible Rabbit2 image");
        return false;
    }

    const uint8_t *base = (const uint8_t *)data;
    /* Validate asset TOC bounds before exposing bundle. */
    if (hdr.asset_count > 0) {
        if ((hdr.assets_offset & 3u) != 0 ||
            (uint64_t)hdr.asset_count * sizeof(r2_asset_toc_entry) > hdr.assets_size) {
            r2_error(vm, "corrupt asset table");
            return false;
        }
        const uint8_t *abase = base + hdr.assets_offset;
        for (uint32_t i = 0; i < hdr.asset_count; i++) {
            r2_asset_toc_entry ent;
            memcpy(&ent, abase + (size_t)i * sizeof(ent), sizeof(ent));
            if (ent.name_offset > hdr.assets_size ||
                ent.name_len >= hdr.assets_size - ent.name_offset ||
                abase[ent.name_offset + ent.name_len] != '\0' ||
                ent.data_offset > hdr.assets_size ||
                ent.data_size > hdr.assets_size - ent.data_offset) {
                r2_error(vm, "corrupt asset entry");
                return false;
            }
        }
    }

    vm->gc_paused++;
    reader_t r = {base + hdr.code_offset, hdr.code_size, 0, false};

    uint32_t user_globals = hdr.global_count - hdr.builtin_count;
    for (uint32_t i = 0; i < user_globals && !r.err; i++) {
        r2_str *nm = rd_str(&r, vm);
        if (!nm || r2_add_global(vm, nm, R2_VNIL()) < 0) { r.err = true; break; }
    }

    r2_proto **protos = (r2_proto **)calloc(hdr.proto_count, sizeof(r2_proto *));
    if (!protos) r.err = true;
    for (uint32_t i = 0; i < hdr.proto_count && !r.err; i++) {
        protos[i] = r2_proto_new(vm, NULL, NULL);
        if (!protos[i]) r.err = true;
    }

    for (uint32_t i = 0; i < hdr.proto_count && !r.err; i++) {
        r2_proto *p = protos[i];
        p->name = rd_str(&r, vm);
        p->file = rd_str(&r, vm);
        p->arity = rd_u8(&r);
        p->upval_count = rd_u8(&r);
        if (p->upval_count > 0 && !r.err) {
            p->upvals = (r2_upval_desc *)r2_realloc(vm, NULL, 0,
                                                    (size_t)p->upval_count * sizeof(r2_upval_desc));
            if (!p->upvals) { r.err = true; break; }
            for (uint8_t u = 0; u < p->upval_count; u++) {
                p->upvals[u].index = rd_u8(&r);
                p->upvals[u].is_local = rd_u8(&r);
            }
        }
        uint32_t clen = rd_u32(&r);
        if (r.err || clen == 0 || clen > hdr.code_size) { r.err = true; break; }
        p->code = (uint8_t *)r2_realloc(vm, NULL, 0, clen);
        p->lines = (uint32_t *)r2_realloc(vm, NULL, 0, clen * sizeof(uint32_t));
        if (!p->code || !p->lines) { r.err = true; break; }
        p->code_len = p->code_cap = clen;
        rd_bytes(&r, p->code, clen);
        for (uint32_t k = 0; k < clen && !r.err; k++) p->lines[k] = rd_u32(&r);

        uint32_t klen = rd_u32(&r);
        if (r.err || klen > 65535u) { r.err = true; break; }
        if (klen > 0) {
            p->consts = (r2_val *)r2_realloc(vm, NULL, 0, klen * sizeof(r2_val));
            if (!p->consts) { r.err = true; break; }
            memset(p->consts, 0, klen * sizeof(r2_val));
            p->const_len = p->const_cap = klen;
            for (uint32_t k = 0; k < klen && !r.err; k++) {
                uint8_t tag = rd_u8(&r);
                if (tag == C_TAG_INT) {
                    p->consts[k] = R2_VINT(rd_i32(&r));
                } else if (tag == C_TAG_FLOAT) {
                    p->consts[k] = R2_VFLT(rd_f32(&r));
                } else if (tag == C_TAG_STR) {
                    r2_str *s = rd_str(&r, vm);
                    p->consts[k] = s ? R2_VOBJ(R2_STR, s) : R2_VNIL();
                } else if (tag == C_TAG_PROTO) {
                    uint32_t pid = rd_u32(&r);
                    if (pid >= hdr.proto_count) { r.err = true; break; }
                    p->consts[k] = R2_VOBJ(R2_PROTO, protos[pid]);
                } else if (tag == C_TAG_NIL) {
                    p->consts[k] = R2_VNIL();
                } else {
                    r.err = true;
                }
            }
        }
    }

    if (!r.err && (protos[0]->arity != 0 || protos[0]->upval_count != 0)) {
        r.err = true;
    }
    for (uint32_t i = 0; i < hdr.proto_count && !r.err; i++) {
        if (!verify_proto_bytecode(protos[i], hdr.global_count)) r.err = true;
    }

    r2_closure *init_cl = NULL;
    if (!r.err) {
        init_cl = r2_closure_new(vm, protos[0]);
        if (!init_cl) r.err = true;
    }
    free(protos);
    vm->gc_paused--;

    if (r.err) {
        r2_error(vm, "corrupt Rabbit2 bytecode");
        return false;
    }

    vm->assets.base = hdr.asset_count ? base + hdr.assets_offset : NULL;
    vm->assets.size = hdr.assets_size;
    vm->assets.count = hdr.asset_count;
    *out_init = init_cl;
    *out_main_global = hdr.main_global;
    return true;
}

const uint8_t *r2_bundle_find_asset(const r2_asset_bundle *bundle, const char *path,
                                     size_t *out_len) {
    if (!bundle || !bundle->base || bundle->count == 0 || !path || !path[0]) return NULL;
    char norm[512];
    int pn = snprintf(norm, sizeof(norm), "/%s", path);
    if (pn < 0 || (size_t)pn >= sizeof(norm)) return NULL;
    r2_normalize_path(norm);
    const char *rel = norm[0] == '/' ? norm + 1 : norm;
    size_t plen = strlen(rel);
    if (plen == 0) return NULL;
    for (uint32_t i = 0; i < bundle->count; i++) {
        r2_asset_toc_entry ent;
        memcpy(&ent, bundle->base + (size_t)i * sizeof(ent), sizeof(ent));
        if (ent.name_len == plen &&
            memcmp(bundle->base + ent.name_offset, rel, plen) == 0) {
            if (out_len) *out_len = ent.data_size;
            return bundle->base + ent.data_offset;
        }
    }
    return NULL;
}

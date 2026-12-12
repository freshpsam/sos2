/* Rabbit 1.0 interpreter and prompt (docs/rabbit.md). The prompt lists
 * (:list) and runs (:run) scripts in the working folder. The terminal and its
 * keys come from sdk/terminal; files, sockets and time from the C library
 * and <sos2.h>. */
#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "rabbit.h"
#include "shell.h"
#include <sos2.h>
#include <sos2/terminal.h>

/* Fixed limits for the interpreter's storage and parser. */
#define POOL_SZ     131072
#define MAX_TOK     10240
#define MAX_NODE    10240
#define MAX_VAR     1024
#define MAX_FN      256
#define MAX_ARRAYS  1024
#define ARR_POOL_SZ 16384
#define MAX_PARAM 8
#define MAX_IMP   8
#define RABBIT_FILE_CAPACITY 32768 /* source/string I/O budget, not a disk limit */

/* Stop recursive parser/evaluator calls a fixed depth of stack below the
 * prompt's own frame, well inside the app's stack. */
#define STACK_BUDGET 262144
static const char *stack_floor;

static int stack_low(void) {
    return (const char *)__builtin_frame_address(0) < stack_floor;
}

static void int_text(int value, char *out) {
    sprintf(out, "%d", value);
}

/* INT_MIN / -1 and INT_MIN % -1 must be special-cased before CPU divide. */
#define R_INT_MIN (-2147483647 - 1)
#define R_INT_MAX 2147483647

/* Rabbit ints wrap; use unsigned math to avoid C signed-overflow UB. */
static int wrap_add(int a, int b) {
    return (int)((uint32_t)a + (uint32_t)b);
}

static int wrap_sub(int a, int b) {
    return (int)((uint32_t)a - (uint32_t)b);
}

static int wrap_mul(int a, int b) {
    return (int)((uint32_t)a * (uint32_t)b);
}

static int wrap_neg(int a) {
    return (int)(0u - (uint32_t)a);
}

static int is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int is_digit(char c) {
    return c >= '0' && c <= '9';
}

static int my_atoi(const char *s) {
    int neg = 0;
    if (*s == '-') {
        neg = 1;
        s++;
    }
    /* Unsigned magnitude preserves exact INT_MIN parsing. */
    uint32_t lim = neg ? (uint32_t)R_INT_MAX + 1 : (uint32_t)R_INT_MAX;
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        uint32_t d = (uint32_t)(*s++ - '0');
        if (v > (lim - d) / 10) {
            v = lim;  /* Clamp on overflow. */
            break;
        }
        v = v * 10 + d;
    }
    if (neg) {
        return v == (uint32_t)R_INT_MAX + 1 ? R_INT_MIN : -(int)v;
    }
    return (int)v;
}

/* Fixed-point decimal: 45 integer and 153 fractional digits, base 10^9.
 * Every binary32 rounding midpoint is a multiple of 2^-150, so at most
 * 150 fractional decimal digits describe it exactly. Retain a sticky bit
 * for any later nonzero input, including arbitrarily long loaded strings. */
#define ATOF_FRAC 17
#define ATOF_LIMBS 22
#define ATOF_BASE 1000000000u

/* Multiply or divide the decimal by two; return the discarded remainder.
 * Each intermediate is below 2*10^9, requiring only 32-bit arithmetic. */
static uint32_t atof_shift(uint32_t *dec, int up) {
    uint32_t carry = 0;
    for (int n = 0; n < ATOF_LIMBS; n++) {
        int i = up ? n : ATOF_LIMBS - 1 - n;
        uint32_t v = up ? dec[i] * 2u + carry : dec[i] + carry * ATOF_BASE;
        dec[i] = up ? v % ATOF_BASE : v / 2u;
        carry = up ? v / ATOF_BASE : v % 2u;
    }
    return carry;
}

static float my_atof_span(const char *s, int len) {
    const char *end = s + len;
    union {
        uint32_t u;
        float f;
    } result;
    result.u = 0;
    if (s < end && *s == '-') {
        result.u = 0x80000000u;
        s++;
    }
    uint32_t dec[ATOF_LIMBS] = {0};
    while (s < end && *s >= '0' && *s <= '9') {
        uint32_t carry = (uint32_t)(*s++ - '0');
        for (int i = ATOF_FRAC; i < ATOF_LIMBS; i++) {
            /* *10 needs no 64-bit intermediate: split off the top digit. */
            uint32_t v = dec[i];
            dec[i] = (v % 100000000u) * 10u + carry;
            carry = v / 100000000u;
        }
        if (carry) {
            result.u |= 0x7F800000u;
            return result.f;
        }
    }
    uint32_t sticky = 0;
    if (s < end && *s == '.') {
        s++;
        int i = ATOF_FRAC - 1;
        uint32_t place = 100000000u;
        while (s < end && *s >= '0' && *s <= '9') {
            uint32_t digit = (uint32_t)(*s++ - '0');
            if (i < 0) {
                sticky |= digit;
                continue;
            }
            dec[i] += digit * place;
            place /= 10u;
            if (!place) {
                place = 100000000u;
                i--;
            }
        }
    }
    uint32_t nonzero = 0;
    for (int i = 0; i < ATOF_LIMBS; i++) {
        nonzero |= dec[i];
    }
    if (!nonzero) {
        return result.f;   /* includes magnitudes below 10^-153 */
    }

    int exponent = 0;
    for (;;) {
        uint32_t high = 0;
        for (int i = ATOF_FRAC + 1; i < ATOF_LIMBS; i++) {
            high |= dec[i];
        }
        if (!high && dec[ATOF_FRAC] < 2u) {
            break;
        }
        sticky |= atof_shift(dec, 0);
        if (++exponent == 128) {
            result.u |= 0x7F800000u;
            return result.f;
        }
    }
    while (!dec[ATOF_FRAC] && exponent > -126) {
        atof_shift(dec, 1);
        exponent--;
    }

    /* Extract 24 significand bits, then round once, nearest/ties-even.
     * Stopping normalization at -126 also gives subnormals their correct
     * leading zeroes instead of rounding first as a normal and again later. */
    uint32_t mantissa = 0;
    for (int bit = 0; bit < 24; bit++) {
        mantissa = (mantissa << 1) | dec[ATOF_FRAC];
        dec[ATOF_FRAC] = 0;
        atof_shift(dec, 1);
    }
    for (int i = 0; i < ATOF_FRAC; i++) {
        sticky |= dec[i];
    }
    if (dec[ATOF_FRAC] && (sticky || (mantissa & 1u))) {
        mantissa++;
    }
    if (mantissa == 0x01000000u) {
        mantissa >>= 1;
        exponent++;
    }
    if (exponent == 128) {
        result.u |= 0x7F800000u;
    } else if (mantissa < 0x00800000u) {
        result.u |= mantissa;
    } else {
        result.u |= ((uint32_t)(exponent + 127) << 23) | (mantissa & 0x007FFFFFu);
    }
    return result.f;
}

static float my_atof(const char *s) {
    return my_atof_span(s, (int)strlen(s));
}

static int float_to_int(float v) {
    /* C leaves out-of-range float-to-int casts undefined; clamp before casting. */
    if (v != v) {
        return 0;
    }
    if (v >= (float)R_INT_MAX) {
        return R_INT_MAX;
    }
    if (v <= (float)R_INT_MIN) {
        return R_INT_MIN;
    }
    return (int)v;
}

static const char *err_msg;
static int err_line;
static int cur_line;   /* line of the statement being executed (0 while parsing) */
static int lex_line;   /* line being tokenized (0 outside tokenize) */
static int curln(void);

static void error(int line, const char *msg) {
    if (err_msg) {
        return;
    }
    err_msg = msg;
    /* Attribute allocation errors to the current execution, lexer, or parser line. */
    if (!line) {
        line = cur_line ? cur_line : (lex_line ? lex_line : curln());
    }
    err_line = line;
}

static void show_error(void) {
    char b[12];
    term_print("error line ");
    int_text(err_line, b);
    term_print(b);
    term_print(": ");
    term_print(err_msg);
    term_putchar('\n');
}

static char pool[POOL_SZ];
static int pool_pos;

static int pstrn(const char *s, int len) {
    if (pool_pos + len + 1 > POOL_SZ) {
        error(0, "pool full");
        return 0;
    }
    int idx = pool_pos;
    memcpy(&pool[idx], s, len);
    pool[idx + len] = '\0';
    pool_pos += len + 1;
    return idx;
}

static int pstr(const char *s) {
    return pstrn(s, strlen(s));
}

#define S(i) (&pool[i])
static int seq(int a, int b) {
    return strcmp(S(a), S(b)) == 0;
}

static int s_nil, s_true, s_false, s_main;
static int s_tint, s_tfloat, s_tbool, s_tstring, s_tarray;
static int s_empty;   /* pre-interned "" that recv() returns when nothing is ready */

enum { V_NIL, V_INT, V_FLOAT, V_BOOL, V_STR, V_ARR };

typedef struct {
    int type;
    union {
        int i;
        float f;
        int s;
    };
} value_t;

#define VNIL()   ((value_t){.type = V_NIL,   .i = 0})
#define VINT(x)  ((value_t){.type = V_INT,   .i = (x)})
#define VFLT(x)  ((value_t){.type = V_FLOAT, .f = (x)})
#define VBOOL(x) ((value_t){.type = V_BOOL,  .i = (x)})
#define VSTR(x)  ((value_t){.type = V_STR,   .s = (x)})
#define VARR(x)  ((value_t){.type = V_ARR,   .i = (x)})

/* Only nil and false count as false. */
static int truthy(value_t v) {
    return v.type != V_NIL && (v.type != V_BOOL || v.i);
}

typedef struct {
    int start;
    int len;
} arr_hdr_t;

static arr_hdr_t arrs[MAX_ARRAYS];
static int narr;
static value_t arr_pool[ARR_POOL_SZ];
static int arr_pool_pos;

/* Allocation-site collection (defined with the collector below). A caller
 * must have every value of its own frame on troots[] first (outer frames
 * always do) and must reload those values afterwards, since a collection
 * renumbers arrays and moves strings. */
static int gc_reserve_pool(int need, int line);
static int arr_alloc(int count, int line);
static int gc_pool_base;       /* first collectable byte after the fixed strings */

/* Temp-root stack: values a C frame must keep alive across a nested evaluation
 * or an on-demand collection. Entries are rewritten in place by gc_run. */
#define MAX_TROOT 2048
static value_t troots[MAX_TROOT];
static int ntroot;
static int troot_push(value_t v, int line);

/* Runtime string allocation that collects instead of failing. Every value the
 * caller still needs must be on troots[] (see gc_reserve_pool). */
static int pstr_rt(const char *s) {
    if (!gc_reserve_pool(strlen(s) + 1, 0)) {
        return s_nil;
    }
    return pstr(s);
}

static void fmt_float(float fv, char *buf) {
    union {
        float f;
        uint32_t u;
    } bits;
    bits.f = fv;
    uint32_t mag_bits = bits.u & 0x7FFFFFFFu;
    if ((mag_bits & 0x7F800000u) == 0x7F800000u) {
        if (mag_bits & 0x007FFFFFu) {
            strcpy(buf, "nan");
        } else {
            strcpy(buf, (bits.u & 0x80000000u) ? "-inf" : "inf");
        }
        return;
    }

    char *p = buf;
    if (bits.u & 0x80000000u) {
        *p++ = '-';
    }
    if (!mag_bits) {
        strcpy(p, "0.0f");
        return;
    }

    /* Form the exact decimal coefficient of mantissa * 2^e. For e < 0,
     * mantissa * 5^-e has decimal scale e; otherwise multiply by 2^e.
     * Even (2^24-1)*5^149 is below 10^112, so sixteen base-10^7 limbs
     * suffice. Every intermediate fits uint32_t, avoiding soft double or
     * 64-bit divide helpers on the smaller targets. */
    uint32_t dec[16];
    uint32_t mantissa = mag_bits & 0x007FFFFFu;
    int e = (int)(mag_bits >> 23);
    if (e) {
        mantissa |= 0x00800000u;
        e -= 150;
    } else {
        e = -149;
    }
    int point = e < 0 ? e : 0;
    int factor = e < 0 ? 5 : 2, count = 1;
    dec[0] = mantissa % 10000000u;
    if (mantissa >= 10000000u) {
        dec[count++] = mantissa / 10000000u;
    }
    for (int step = e < 0 ? -e : e; step > 0; step--) {
        uint32_t carry = 0;
        for (int i = 0; i < count; i++) {
            uint32_t v = dec[i] * (uint32_t)factor + carry;
            dec[i] = v % 10000000u;
            carry = v / 10000000u;
        }
        if (carry) {
            dec[count++] = carry;
        }
    }

    /* Keep seven significant digits and round once, nearest with ties to
     * even. The next limb supplies the discarded prefix; lower limbs provide
     * the sticky bit. Floating-point normalization loses this information. */
    uint32_t leading = dec[count - 1], divisor = 10, scale = 1000000;
    int digits = 1;
    while (leading >= divisor) {
        divisor *= 10;
        scale /= 10;
        digits++;
    }
    int sig = (int)(leading * scale);
    point += (count - 1) * 7 + digits;
    if (count > 1) {
        uint32_t next = dec[count - 2];
        sig += (int)(next / divisor);
        uint32_t remainder = next % divisor;
        int sticky = 0;
        for (int i = 0; i < count - 2; i++) {
            sticky |= dec[i] != 0;
        }
        if (remainder > divisor / 2 ||
            (remainder == divisor / 2 && (sticky || (sig & 1)))) {
            sig++;
        }
    }
    if (sig >= 10000000) {
        sig = 1000000;
        point++;
    }

    char tmp[16];
    int_text(sig, tmp);
    if (point <= 0) {
        *p++ = '0';
        *p++ = '.';
        memset(p, '0', (size_t)-point);
        p += -point;
        memcpy(p, tmp, 7);
        p += 7;
    } else {
        char *digits = p;
        memcpy(p, tmp, 7);
        p += 7;
        if (point < 7) {
            memmove(digits + point + 1, digits + point, (size_t)(7 - point));
            digits[point] = '.';
            p++;
        } else {
            memset(p, '0', (size_t)(point - 7));
            p += point - 7;
            *p++ = '.';
            *p++ = '0';
        }
    }
    *p++ = 'f';
    *p = '\0';
}

static int fmt_depth;
static int val_to_str(value_t v);

static void print_val(value_t v) {
    char buf[64];
    switch (v.type) {
        case V_NIL:
            term_print("nil");
            return;
        case V_BOOL:
            term_print(v.i ? "true" : "false");
            return;
        case V_INT:
            int_text(v.i, buf);
            term_print(buf);
            return;
        case V_FLOAT:
            fmt_float(v.f, buf);
            term_print(buf);
            return;
        case V_STR:
            term_print(S(v.s));
            return;
        case V_ARR: {
            int s = val_to_str(v);
            if (!err_msg) {
                term_print(S(s));
            }
            return;
        }
    }
}

static int val_to_str(value_t v) {
    char buf[64];
    switch (v.type) {
        case V_NIL:
            return s_nil;
        case V_BOOL:
            return v.i ? s_true : s_false;
        case V_INT:
            int_text(v.i, buf);
            return pstr_rt(buf);
        case V_FLOAT:
            fmt_float(v.f, buf);
            return pstr_rt(buf);
        case V_STR:
            return v.s;
        case V_ARR: {
            /* Recursive array formatting has its own stack guard and display depth limit. */
            if (stack_low()) {
                error(0, "recursion too deep");
                return s_nil;
            }
            if (fmt_depth >= 8) {
                return pstr_rt("[...]");
            }
            /* Converting an element may collect on demand, which renumbers arrays:
             * root this one and re-read it each iteration. */
            int m = troot_push(v, 0);
            if (m < 0) {
                return s_nil;
            }
            fmt_depth++;
            char abuf[256];
            int ap = 0;
            int lim = (int)sizeof(abuf) - 2;
            int len = arrs[v.i].len;
            int truncated = 0;
            abuf[ap++] = '[';
            for (int j = 0; j < len; j++) {
                v = troots[m];
                value_t elem = arr_pool[arrs[v.i].start + j];
                int es = val_to_str(elem);
                if (err_msg) {
                    break;
                }
                const char *estr = S(es);
                int elen = strlen(estr);
                int sep = j > 0 ? 2 : 0;                      /* ", " before element  */
                int quote = elem.type == V_STR ? 2 : 0;       /* surrounding quotes   */
                /* Reserve space for ", ..." and append whole elements only. */
                if (ap + sep + quote + elen + 5 >= lim) {
                    truncated = 1;
                    break;
                }
                if (sep) {
                    abuf[ap++] = ',';
                    abuf[ap++] = ' ';
                }
                if (quote) {
                    abuf[ap++] = '"';
                }
                memcpy(&abuf[ap], estr, elen);
                ap += elen;
                if (quote) {
                    abuf[ap++] = '"';
                }
            }
            if (truncated) {
                if (ap > 1) {
                    abuf[ap++] = ',';
                    abuf[ap++] = ' ';
                }
                memcpy(&abuf[ap], "...", 3);
                ap += 3;
            }
            abuf[ap++] = ']';
            abuf[ap] = '\0';
            fmt_depth--;
            ntroot = m;
            return pstr_rt(abuf);
        }
    }
    return s_nil;
}

enum {
    T_EOF, T_SEMI,
    T_INT, T_FLT, T_STR, T_ID,
    T_FUNC, T_VAR, T_IF, T_ELSE, T_WHILE, T_RET, T_IMP,
    T_TRUE, T_FALSE, T_NIL,
    T_PLUS, T_MINUS, T_STAR, T_SLASH, T_MOD,
    T_BANG, T_ASGN,
    T_EQ, T_NEQ, T_LT, T_LE, T_GT, T_GE,
    T_AND, T_OR,
    T_LP, T_RP, T_LB, T_RB, T_LSQ, T_RSQ, T_COMMA
};

typedef struct {
    int type;
    int line;
    union {
        int iv;
        float fv;
    };
} token_t;

static token_t toks[MAX_TOK];
static int ntok;

static const struct {
    const char *text;
    int type;
} keywords[] = {
    {"func", T_FUNC}, {"var", T_VAR}, {"if", T_IF}, {"else", T_ELSE}, {"while", T_WHILE},
    {"return", T_RET}, {"import", T_IMP}, {"true", T_TRUE}, {"false", T_FALSE}, {"nil", T_NIL},
}, symbols[] = {
    {"!=", T_NEQ}, {"==", T_EQ}, {"<=", T_LE}, {">=", T_GE}, {"&&", T_AND}, {"||", T_OR},
    {"+", T_PLUS}, {"-", T_MINUS}, {"*", T_STAR}, {"/", T_SLASH}, {"%", T_MOD}, {"!", T_BANG},
    {"=", T_ASGN}, {"<", T_LT}, {">", T_GT}, {"(", T_LP}, {")", T_RP}, {"{", T_LB}, {"}", T_RB},
    {"[", T_LSQ}, {"]", T_RSQ}, {",", T_COMMA},
};

/* Parse the decimal digits src[start..end) as a non-negative int, raising a
 * lexer error on overflow instead of silently wrapping past INT_MAX. */
static int lex_int(const char *src, int start, int end, int line) {
    /* Accumulate unsigned so the magnitude 2147483648 can be represented: it is
     * a legal literal only as the operand of unary minus (-2147483648), which
     * parse_unary folds into R_INT_MIN. parse_primary rejects it anywhere else. */
    uint32_t val = 0;
    uint32_t lim = (uint32_t)R_INT_MAX + 1u;
    for (int j = start; j < end; j++) {
        uint32_t d = (uint32_t)(src[j] - '0');
        if (val > (lim - d) / 10u) {
            error(line, "integer literal too large");
            return 0;
        }
        val = val * 10u + d;
    }
    return val == lim ? R_INT_MIN : (int)val;
}

/* The REPL's repl_read() mirrors the lexical forms below (whitespace, '#'
 * comments, string literals and their escapes) to choose submission
 * boundaries; change the two together. */
static void tokenize_run(const char *src, int len) {
    int p = 0, line = 1, tok_start = ntok;   /* first token index of THIS call */
    lex_line = 1;
    while (p < len && !err_msg) {
        char c = src[p];
        if (c == ' ' || c == '\t' || c == '\r') {
            p++;
            continue;
        }
        if (c == '\n') {
            line++;
            lex_line = line;
            p++;
            continue;
        }
        if (c == '#') {
            while (p < len && src[p] != '\n') {
                p++;
            }
            continue;
        }
        if (c == ';') {
            /* Suppress a leading ';' relative to THIS tokenize call, not the
             * shared toks[] tail an earlier import left behind. */
            if (ntok > tok_start && toks[ntok - 1].type != T_SEMI) {
                if (ntok >= MAX_TOK) {
                    error(line, "overflow");
                    return;
                }
                toks[ntok].type = T_SEMI;
                toks[ntok].line = line;
                ntok++;
            }
            p++;
            continue;
        }
        if (ntok >= MAX_TOK) {
            error(line, "overflow");
            return;
        }
        token_t *t = &toks[ntok];
        t->type = 0;
        t->line = line;
        t->iv = 0;

        if (is_digit(c)) {
            int start = p;
            while (p < len && is_digit(src[p])) {
                p++;
            }
            if (p < len && src[p] == '.') {
                int dp = p + 1;
                while (dp < len && is_digit(src[dp])) {
                    dp++;
                }
                if (dp < len && src[dp] == 'f') {
                    if (dp == p + 1) {
                        error(line, "syntax");
                        return;
                    }
                    t->type = T_FLT;
                    t->fv = my_atof_span(&src[start], dp - start);
                    p = dp + 1;
                } else {
                    if (dp > p + 1) {
                        error(line, "syntax");
                        return;
                    }
                    t->type = T_INT;
                    t->iv = lex_int(src, start, p, line);
                }
            } else if (p < len && src[p] == 'f') {
                t->type = T_FLT;
                t->fv = my_atof_span(&src[start], p - start);
                p++;
            } else {
                t->type = T_INT;
                t->iv = lex_int(src, start, p, line);
            }
            ntok++;
            continue;
        }

        if (c == '"') {
            p++;
            char sbuf[512];
            int si = 0;
            while (p < len && src[p] != '"') {
                if (src[p] == '\\') {
                    p++;
                    if (p >= len) {
                        error(line, "syntax");
                        return;
                    }
                    if (src[p] == 'n') {
                        sbuf[si++] = '\n';
                    } else if (src[p] == 'r') {
                        sbuf[si++] = '\r';
                    } else if (src[p] == '"') {
                        sbuf[si++] = '"';
                    } else if (src[p] == '\\') {
                        sbuf[si++] = '\\';
                    } else {
                        error(line, "syntax");
                        return;
                    }
                } else {
                    /* Count a newline embedded in a string literal so later error
                     * lines stay accurate (mirrors the whitespace/comment handlers). */
                    if (src[p] == '\n') {
                        line++;
                    }
                    sbuf[si++] = src[p];
                }
                p++;
                if (si >= 511) {
                    error(line, "string literal too long");
                    return;
                }
            }
            if (p >= len) {
                error(line, "syntax");
                return;
            }
            p++;
            sbuf[si] = '\0';
            t->type = T_STR;
            t->iv = pstrn(sbuf, si);
            ntok++;
            continue;
        }

        if (is_alpha(c)) {
            int start = p;
            while (p < len && (is_alpha(src[p]) || is_digit(src[p]))) {
                p++;
            }
            t->iv = pstrn(&src[start], p - start);
            t->type = T_ID;
            for (unsigned k = 0; k < sizeof(keywords) / sizeof(keywords[0]); k++) {
                if (strcmp(S(t->iv), keywords[k].text) == 0) {
                    t->type = keywords[k].type;
                }
            }
            ntok++;
            continue;
        }

        /* Operators and punctuation. The table lists two-character forms first. */
        for (unsigned k = 0; k < sizeof(symbols) / sizeof(symbols[0]) && !t->type; k++) {
            const char *text = symbols[k].text;
            if (c == text[0] && (!text[1] || (p + 1 < len && src[p + 1] == text[1]))) {
                t->type = symbols[k].type;
                p += text[1] ? 2 : 1;
            }
        }
        if (!t->type) {
            error(line, "syntax");
            return;
        }
        ntok++;
    }
    if (ntok >= MAX_TOK) {
        error(0, "overflow");
        return;
    }
    toks[ntok].type = T_EOF;
    toks[ntok].line = line;
    ntok++;
}

/* Wrapper so lex_line is cleared on every exit path of tokenize_run: outside
 * tokenization, error() should blame the token being parsed instead. */
static void tokenize(const char *src, int len) {
    tokenize_run(src, len);
    lex_line = 0;
}

enum {
    N_BLOCK,
    N_VAR, N_ASGN, N_IF, N_WHILE, N_RET, N_EXPST,
    N_BIN, N_UN, N_CALL, N_LIT, N_ID,
    N_ARR, N_INDEX, N_SET
};

typedef struct {
    int type;
    int c1, c2;
    int next;
    int si;
    int op;
    value_t val;
    int line;
} node_t;

/* Failed allocations use a scratch slot: callers may finish assigning fields
 * after error(), and must not overwrite an earlier function's live AST. */
static node_t nodes[MAX_NODE + 1];
static int nnod;
/* Function bodies grow from the front. One-shot REPL statements grow from
 * the back so a submission can interleave definitions and calls freely. */
static int prompt_start = MAX_NODE;
static int parsing_prompt;

static int new_node(int type, int ln) {
    if (nnod >= prompt_start) {
        error(ln, "overflow");
        return MAX_NODE;
    }
    int i = parsing_prompt ? --prompt_start : nnod++;
    nodes[i].type = type;
    nodes[i].line = ln;
    nodes[i].c1 = nodes[i].c2 = nodes[i].next = nodes[i].si = -1;
    nodes[i].op = 0;
    nodes[i].val = VNIL();
    return i;
}

typedef struct {
    int name;
    int body;
    int params[MAX_PARAM];
    int nparam;
} fn_t;

static fn_t fns[MAX_FN];
/* A :run script can call only functions defined or imported by that run. */
static int nfn, first_fn;

static int find_fn(int name_si) {
    for (int i = nfn - 1; i >= first_fn; i--) {
        if (seq(fns[i].name, name_si)) {
            return i;
        }
    }
    return -1;
}

typedef struct {
    int name;
    value_t val;
    int depth;
} var_t;

static var_t vars[MAX_VAR];
static int nvar;
static int scope;
static int var_base;

static var_t *find_var(int name_si) {
    for (int i = nvar - 1; i >= var_base; i--) {
        if (seq(vars[i].name, name_si)) {
            return &vars[i];
        }
    }
    return NULL;
}

static void push_var(int name_si, value_t v, int line) {
    if (nvar >= MAX_VAR) {
        error(line, "too many variables");
        return;
    }
    vars[nvar].name = name_si;
    vars[nvar].val = v;
    vars[nvar].depth = scope;
    nvar++;
}

static void pop_scope(int d) {
    while (nvar > var_base && vars[nvar - 1].depth >= d) {
        nvar--;
    }
}

static int tp;

static int at(int type) {
    return tp < ntok && toks[tp].type == type;
}

static int curln(void) {
    return tp < ntok ? toks[tp].line : 0;
}

static void advance(void) {
    if (tp < ntok) {
        tp++;
    }
}

static void expect(int type) {
    if (!at(type)) {
        error(curln(), "syntax");
        return;
    }
    advance();
}
static int parse_expr(void);
static int parse_block(void);
static void parse_file(int is_import);
static value_t call_fn(int fi, value_t *args, int nargs, int l);
static value_t eval(int n);
static void exec_block(int n);

static int parse_primary(void) {
    int l = curln();
    token_t *t = &toks[tp];
    if (at(T_INT) || at(T_FLT) || at(T_STR) || at(T_TRUE) || at(T_FALSE) || at(T_NIL)) {
        /* Only "-2147483648" may carry this magnitude; parse_unary consumes
         * that form before reaching here. */
        if (at(T_INT) && t->iv == R_INT_MIN) {
            error(l, "integer literal too large");
            return 0;
        }
        int n = new_node(N_LIT, l);
        if (t->type == T_INT) {
            nodes[n].val = VINT(t->iv);
        } else if (t->type == T_FLT) {
            nodes[n].val = VFLT(t->fv);
        } else if (t->type == T_STR) {
            nodes[n].val = VSTR(t->iv);
        } else if (t->type != T_NIL) {
            nodes[n].val = VBOOL(t->type == T_TRUE);
        }
        advance();
        return n;
    }
    if (at(T_ID)) {
        int n = new_node(N_ID, l);
        nodes[n].si = toks[tp].iv;
        advance();
        return n;
    }
    if (at(T_LP)) {
        advance();
        int n = parse_expr();
        expect(T_RP);
        return n;
    }
    if (at(T_LSQ)) {
        advance();
        int n = new_node(N_ARR, l);
        int first = -1, last = -1;
        if (!at(T_RSQ)) {
            first = parse_expr();
            last = first;
            while (at(T_COMMA) && !err_msg) {
                advance();
                int elem = parse_expr();
                nodes[last].next = elem;
                last = elem;
            }
        }
        nodes[n].c1 = first;
        expect(T_RSQ);
        return n;
    }
    error(l, "syntax");
    return 0;
}

static int parse_call(void) {
    int l = curln();
    int n;
    if (at(T_ID) && tp + 1 < ntok && toks[tp + 1].type == T_LP) {
        n = new_node(N_CALL, l);
        nodes[n].si = toks[tp].iv;
        advance();
        advance();
        int first = -1, last = -1;
        if (!at(T_RP)) {
            first = parse_expr();
            last = first;
            while (at(T_COMMA) && !err_msg) {
                advance();
                int arg = parse_expr();
                nodes[last].next = arg;
                last = arg;
            }
        }
        nodes[n].c1 = first;
        expect(T_RP);
    } else {
        n = parse_primary();
    }
    while (!err_msg && at(T_LSQ)) {
        int line = curln();
        advance();
        int index = parse_expr();
        expect(T_RSQ);
        if (err_msg) {
            return n;
        }
        int next = new_node(N_INDEX, line);
        nodes[next].c1 = n;
        nodes[next].c2 = index;
        n = next;
    }
    return n;
}

static int parse_unary(void) {
    if (stack_low()) {
        error(curln(), "recursion too deep");
        return -1;
    }
    int l = curln();
    if (at(T_BANG) || at(T_MINUS) || at(T_PLUS)) {
        int op = toks[tp].type;
        advance();
        /* Fold -2147483648 into one INT_MIN literal (see lex_int). */
        if (op == T_MINUS && at(T_INT) && toks[tp].iv == R_INT_MIN) {
            int n = new_node(N_LIT, l);
            nodes[n].val = VINT(R_INT_MIN);
            advance();
            return n;
        }
        int operand = parse_unary();
        int n = new_node(N_UN, l);
        nodes[n].op = op;
        nodes[n].c1 = operand;
        return n;
    }
    return parse_call();
}

static int binop_prec(int tok) {
    switch (tok) {
        case T_OR:
            return 1;
        case T_AND:
            return 2;
        case T_EQ:
        case T_NEQ:
            return 3;
        case T_LT:
        case T_LE:
        case T_GT:
        case T_GE:
            return 4;
        case T_PLUS:
        case T_MINUS:
            return 5;
        case T_STAR:
        case T_SLASH:
        case T_MOD:
            return 6;
        default:
            return 0;
    }
}

static int parse_binop(int min_prec) {
    if (stack_low()) {
        error(curln(), "recursion too deep");
        return -1;
    }
    int left = parse_unary();
    while (!err_msg) {
        int prec = binop_prec(toks[tp].type);
        if (prec < min_prec) {
            break;
        }
        int l = curln(), op = toks[tp].type;
        advance();
        int right = parse_binop(prec + 1);
        if (err_msg) {
            return left;
        }
        int n = new_node(N_BIN, l);
        nodes[n].op = op;
        nodes[n].c1 = left;
        nodes[n].c2 = right;
        left = n;
    }
    return left;
}

static int parse_expr(void) {
    return parse_binop(1);
}

static int parse_stmt(void) {
    int l = curln();
    if (at(T_VAR)) {
        advance();
        if (!at(T_ID)) {
            error(l, "syntax");
            return 0;
        }
        int n = new_node(N_VAR, l);
        nodes[n].si = toks[tp].iv;
        advance();
        expect(T_ASGN);
        nodes[n].c1 = parse_expr();
        return n;
    }
    if (at(T_IF)) {
        advance();
        int n = new_node(N_IF, l);
        nodes[n].c1 = parse_expr();
        nodes[n].c2 = parse_block();
        if (at(T_ELSE)) {
            advance();
            nodes[n].si = parse_block();
        }
        return n;
    }
    if (at(T_WHILE)) {
        advance();
        int n = new_node(N_WHILE, l);
        nodes[n].c1 = parse_expr();
        nodes[n].c2 = parse_block();
        return n;
    }
    if (at(T_RET)) {
        advance();
        int n = new_node(N_RET, l);
        nodes[n].c1 = parse_expr();
        return n;
    }
    int expr = parse_expr();
    if (err_msg) {
        return expr;
    }
    if (at(T_ASGN)) {
        node_t *target = &nodes[expr];
        if (target->type != N_ID && target->type != N_INDEX) {
            error(l, "syntax");
            return expr;
        }
        advance();
        int rhs = parse_expr();
        if (target->type == N_ID) {
            target->type = N_ASGN;
            target->c1 = rhs;
        } else {
            target->type = N_SET;
            target->si = rhs;
        }
        return expr;
    }
    int n = new_node(N_EXPST, l);
    nodes[n].c1 = expr;
    return n;
}

/* One statement plus its terminator: block-bodied statements (if/while) end
 * at their closing brace instead of a semicolon. Shared by blocks and the
 * REPL so both accept the same statement grammar. */
static int parse_item(void) {
    int n = parse_stmt();
    if (err_msg) {
        return n;
    }
    if (nodes[n].type != N_IF && nodes[n].type != N_WHILE) {
        expect(T_SEMI);
    }
    return n;
}

static int parse_block(void) {
    if (stack_low()) {
        error(curln(), "recursion too deep");
        return -1;
    }
    int l = curln();
    expect(T_LB);
    int n = new_node(N_BLOCK, l);
    int first = -1, last = -1;
    while (!at(T_RB) && !at(T_EOF) && !err_msg) {
        int s = parse_item();
        if (err_msg) {
            return n;
        }
        if (first == -1) {
            first = s;
        } else {
            nodes[last].next = s;
        }
        last = s;
    }
    nodes[n].c1 = first;
    expect(T_RB);
    return n;
}

static void parse_func_decl(int is_import) {
    int l = curln();
    advance();
    if (!at(T_ID)) {
        error(l, "syntax");
        return;
    }
    int name_si = toks[tp].iv;
    advance();
    expect(T_LP);
    int params[MAX_PARAM], np = 0;
    if (!at(T_RP)) {
        for (;;) {
            if (!at(T_ID)) {
                error(l, "syntax");
                return;
            }
            if (np >= MAX_PARAM) {
                error(l, "overflow");
                return;
            }
            for (int i = 0; i < np; i++) {
                if (seq(params[i], toks[tp].iv)) {
                    error(l, "duplicate param");
                    return;
                }
            }
            params[np++] = toks[tp].iv;
            advance();
            if (!at(T_COMMA)) {
                break;
            }
            advance();
        }
    }
    expect(T_RP);
    int at_prompt = parsing_prompt;
    int body_start = nnod;
    parsing_prompt = 0;
    int body = parse_block();
    parsing_prompt = at_prompt;
    if (err_msg) {
        return;
    }
    if (is_import && seq(name_si, s_main)) {
        nnod = body_start;
        return;
    }
    if (nfn >= MAX_FN) {
        error(l, "overflow");
        return;
    }
    fn_t *f = &fns[nfn++];
    *f = (fn_t){0};
    f->name = name_si;
    f->body = body;
    f->nparam = np;
    for (int i = 0; i < np; i++) {
        f->params[i] = params[i];
    }
}

/* The system under the builtins: files through the C library, sockets
 * through <sos2.h>, time through the clock. */
enum { FILE_TYPE_FILE = 0, FILE_TYPE_DIR = 1, FILE_PATH_MAX = USER_PATH_MAX, NET_PENDING = -2 };

/* Shell can browse all projects. Keep a script's reads, imports and writes
 * inside the directory from which the user entered Rabbit. SOS2 paths have
 * no symlinks. A new output file may not yet exist for realpath(). */
static const char *file_root;
static void normalize_import_path(char *path);

static int allowed_file(const char *path) {
    if (!file_root || !strcmp(file_root, "/")) return 1;
    size_t n = strlen(file_root);
    char full[FILE_PATH_MAX + 1];
    if (strlen(path) + (path[0] == '/' ? 0 : n + 1) >= sizeof(full)) return 0;
    if (path[0] == '/') strcpy(full, path);
    else {
        strcpy(full, file_root);
        full[n] = '/';
        strcpy(full + n + 1, path);
    }
    normalize_import_path(full);
    return !strncmp(full, file_root, n) && full[n] == '/';
}

/* FILE_TYPE_*, or -1; the size is optional. */
static int file_info(const char *path, int *size) {
    struct stat info;
    if (!allowed_file(path) || stat(path, &info) || (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode))) {
        return -1;
    }
    if (size) {
        *size = info.st_size > INT32_MAX ? INT32_MAX : (int)info.st_size;
    }
    return S_ISDIR(info.st_mode) ? FILE_TYPE_DIR : FILE_TYPE_FILE;
}

static int file_read(const char *path, char *buf, int len) {
    if (!allowed_file(path)) return -1;
    FILE *file = fopen(path, "rb");
    if (!file) {
        return -1;
    }
    setvbuf(file, 0, _IONBF, 0); /* one read, straight into buf */
    int done = (int)fread(buf, 1, (size_t)len, file);
    if (ferror(file)) {
        done = -1;
    }
    fclose(file);
    return done;
}

static int by_name(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Call each with the names of the files in a directory, in order. */
static int file_list(const char *path, void (*each)(const char *name)) {
    DIR *directory = opendir(path);
    if (!directory) {
        return -1;
    }
    char **names = 0;
    size_t count = 0, room = 0;
    int result = 0;
    for (struct dirent *entry; !result && (entry = readdir(directory));) {
        if (entry->d_type != DT_REG) {
            continue;
        }
        if (count == room) {
            char **more = realloc(names, (room = room ? room * 2 : 32) * sizeof(*names));
            if (!more) {
                result = -1;
            } else {
                names = more;
            }
        }
        if (!result && !(names[count] = strdup(entry->d_name))) {
            result = -1;
        }
        if (!result) {
            ++count;
        }
    }
    closedir(directory);
    if (count) {
        qsort(names, count, sizeof(*names), by_name);
    }
    for (size_t i = 0; i < count; ++i) {
        if (!result) {
            each(names[i]);
        }
        free(names[i]);
    }
    free(names);
    return result;
}

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

/* Sleep in short spans, between which the terminal shows what was printed
 * and Ctrl-C ends the sleep. */
static void sleep_ms(int ms) {
    if (ms <= 0) {
        return;
    }
    uint64_t end = now_us() + (uint64_t)ms * 1000;
    for (;;) {
        term_poll();
        uint64_t now = now_us();
        if (now >= end || term_stop) {
            return;
        }
        uint64_t left = end - now;
        struct timespec pause = {0, (long)(left < 10000 ? left : 10000) * 1000};
        nanosleep(&pause, 0);
    }
}

/* A script's socket is a place for one connection, which connect makes:
 * SOS2's calls need no socket before it. */
enum { SOCKETS = USER_NET_HANDLE_MAX };
static struct {
    int used, handle;
} sockets[SOCKETS];

static int socket_valid(int sd) {
    return sd >= 0 && sd < SOCKETS && sockets[sd].used;
}

static int net_socket(void) {
    for (int sd = 0; sd < SOCKETS; ++sd) {
        if (!sockets[sd].used) {
            sockets[sd].used = 1;
            sockets[sd].handle = -1;
            return sd;
        }
    }
    return -1;
}

/* "host:port": 0 once connected, NET_PENDING until then, -1 on failure. */
static int net_connect(int sd, const char *host_port) {
    if (!socket_valid(sd)) {
        return -1;
    }
    if (sockets[sd].handle < 0) {
        /* The port is 1 to 65535 in digits alone. */
        char host[USER_NET_HOST_MAX + 1];
        const char *colon = strrchr(host_port, ':');
        size_t length = colon ? (size_t)(colon - host_port) : 0;
        if (!length || length > USER_NET_HOST_MAX) {
            return -1;
        }
        unsigned port = 0;
        for (const char *digit = colon + 1; *digit; ++digit) {
            if (*digit < '0' || *digit > '9') {
                return -1;
            }
            port = port * 10 + (unsigned)(*digit - '0');
            if (port > 65535) {
                return -1;
            }
        }
        if (!port) {
            return -1;
        }
        memcpy(host, host_port, length);
        host[length] = 0;
        if ((sockets[sd].handle = sos2_net_open(host, port)) < 0) {
            return -1;
        }
    }
    struct user_net_status status;
    if (sos2_net_status(sockets[sd].handle, &status) || status.state == USER_NET_FAILED) {
        return -1;
    }
    return status.state == USER_NET_CONNECTED ? 0 : NET_PENDING;
}

/* Bytes sent, 0 if busy, or -1. */
static int net_send(int sd, const void *buf, int len) {
    if (!socket_valid(sd) || sockets[sd].handle < 0 || len < 0) {
        return -1;
    }
    int n = sos2_net_write(sockets[sd].handle, buf, (size_t)len);
    return n >= 0 ? n : n == -EAGAIN ? 0 : -1;
}

/* Bytes read, 0 if none wait, or -1: no bytes read is the peer's close. */
static int net_recv(int sd, void *buf, int len) {
    if (!socket_valid(sd) || sockets[sd].handle < 0 || len <= 0) {
        return -1;
    }
    int n = sos2_net_read(sockets[sd].handle, buf, (size_t)len);
    return n > 0 ? n : n == -EAGAIN ? 0 : -1;
}

static int net_close(int sd) {
    if (!socket_valid(sd)) {
        return -1;
    }
    if (sockets[sd].handle >= 0) {
        (void)sos2_net_close(sockets[sd].handle);
    }
    sockets[sd].used = 0;
    return 0;
}

#define IMPORT_CANON_PATH (FILE_PATH_MAX + 1)
#define IMPORT_RAW_PATH (IMPORT_CANON_PATH + 511 + 3) /* base + literal + .ra */
static char base_dir[IMPORT_CANON_PATH];
static char saved_dirs[MAX_IMP][IMPORT_CANON_PATH];
static char import_path[IMPORT_RAW_PATH];
static int imported[MAX_IMP], nimported;
static int importing[MAX_IMP], nimporting;
static char srcbuf[RABBIT_FILE_CAPACITY + 1];

static int extract_dir(const char *path) {
    int last = -1;
    for (int i = 0; path[i]; i++) {
        if (path[i] == '/') {
            last = i;
        }
    }
    if (last >= 0) {
        int n = last + 1;
        if (n > (int)sizeof(base_dir) - 1) {
            return -1;
        }
        strncpy(base_dir, path, n);
        base_dir[n] = '\0';
    } else {
        base_dir[0] = '\0';
    }
    return 0;
}

/* Use canonical module paths to detect repeated and circular imports. */
static void normalize_import_path(char *path) {
    int read = 0, write = 1;
    while (path[read] == '/') {
        read++;
    }
    path[0] = '/';
    while (path[read]) {
        int start = read;
        while (path[read] && path[read] != '/') {
            read++;
        }
        int len = read - start;
        while (path[read] == '/') {
            read++;
        }
        if (len == 1 && path[start] == '.') {
            continue;
        }
        if (len == 2 && path[start] == '.' && path[start + 1] == '.') {
            while (write > 1 && path[write - 1] != '/') {
                write--;
            }
            if (write > 1) {
                write--;
            }
            continue;
        }
        if (write > 1) {
            path[write++] = '/';
        }
        memmove(path + write, path + start, (size_t)len);
        write += len;
    }
    path[write] = '\0';
}

static void parse_import_stmt(void) {
    int l = curln();
    advance();
    if (!at(T_STR)) {
        error(l, "syntax");
        return;
    }
    int mod_si = toks[tp].iv;
    advance();

    char *path = import_path;
    const char *module = S(mod_si);
    /* Absolute names start at the filesystem root; relative names start at
     * the importing module's directory, including inside nested imports. */
    const char *prefix = module[0] == '/' ? "" : base_dir;
    int plen = strlen(prefix) + strlen(module) + 3;
    if (plen >= IMPORT_RAW_PATH) {
        error(l, "overflow");
        return;
    }
    strcpy(path, prefix);
    strcat(path, module);
    strcat(path, ".ra");

    /* Resolve the raw path first so a missing directory before ".." still fails. */
    int file_size;
    if (file_info(path, &file_size) != FILE_TYPE_FILE) {
        error(l, "import failed");
        return;
    }
    if (file_size > RABBIT_FILE_CAPACITY) {
        error(l, "source exceeds 32 KB Rabbit capacity");
        return;
    }
    normalize_import_path(path);
    int pool_mark = pool_pos;            /* reclaim the temp path string on dedup/abort */
    int path_si = pstr(path);
    if (err_msg) {
        return;
    }

    for (int i = 0; i < nimported; i++) {
        if (seq(imported[i], path_si)) {
            pool_pos = pool_mark;
            return;
        }
    }
    for (int i = 0; i < nimporting; i++) {
        if (seq(importing[i], path_si)) {
            error(l, "circular import");
            pool_pos = pool_mark;
            return;
        }
    }

    int n = file_read(path, srcbuf, sizeof(srcbuf));
    if (n < 0) {
        error(l, "import failed");
        return;
    }
    if (n > RABBIT_FILE_CAPACITY) {
        error(l, "source exceeds 32 KB Rabbit capacity");
        return;
    }
    srcbuf[n] = '\0';

    int saved_tp = tp;
    int tok_start = ntok;
    tokenize(srcbuf, n);
    if (err_msg) {
        return;
    }

    if (nimporting >= MAX_IMP) {
        error(l, "overflow");
        return;
    }
    int import_depth = nimporting;
    strcpy(saved_dirs[import_depth], base_dir);
    importing[nimporting++] = path_si;

    if (extract_dir(path) < 0) {
        error(l, "import path too long");
        nimporting--;
        return;
    }

    tp = tok_start;
    parse_file(1);

    strcpy(base_dir, saved_dirs[import_depth]);
    nimporting--;
    if (err_msg) {
        return;
    }
    if (nimported >= MAX_IMP) {
        error(l, "overflow");
        return;
    }
    imported[nimported++] = path_si;
    tp = saved_tp;
}

/* One top-level declaration (func or import); 0 when the cursor is on
 * neither. Shared by files and the REPL so both accept the same forms. */
static int parse_decl(int is_import) {
    if (at(T_FUNC)) {
        parse_func_decl(is_import);
    } else if (at(T_IMP)) {
        parse_import_stmt();
        expect(T_SEMI);
    } else {
        return 0;
    }
    return 1;
}

static void parse_file(int is_import) {
    if (stack_low()) {
        error(curln(), "recursion too deep");
        return;
    }
    while (!at(T_EOF) && !err_msg) {
        if (!parse_decl(is_import)) {
            error(curln(), "syntax");
            return;
        }
    }
}

/* Map a polled socket result to Rabbit: NET_PENDING becomes false ("call me
 * again"), success true, a terminal failure nil. */
static value_t net_tristate(int result) {
    if (result == NET_PENDING) {
        return VBOOL(0);
    }
    return result < 0 ? VNIL() : VBOOL(1);
}

/* Evaluate an indexed target once, leaving its container on troots[]. The
 * caller restores ntroot on every exit and recomputes the physical array slot
 * after any RHS evaluation: GC may move both the array header and its elements. */
static int eval_index(int n, int writing) {
    node_t *nd = &nodes[n];
    value_t base = eval(nd->c1);
    if (err_msg) {
        return -1;
    }
    int mark = troot_push(base, nd->line);
    if (mark < 0) {
        return -1;
    }
    value_t idx = eval(nd->c2);
    if (err_msg) {
        return -1;
    }
    base = troots[mark];
    const char *msg = NULL;
    if (writing && base.type == V_STR) {
        msg = "string is immutable";
    } else if (base.type != V_ARR && base.type != V_STR) {
        msg = "not an array";
    } else if (idx.type != V_INT) {
        msg = "bad index";
    } else {
        int len = base.type == V_STR ? (int)strlen(S(base.s)) : arrs[base.i].len;
        if (idx.i < 0 || idx.i >= len) {
            msg = "out of bounds";
        }
    }
    if (msg) {
        error(nd->line, msg);
        return -1;
    }
    return idx.i;
}

static int type_name(value_t v) {
    switch (v.type) {
        case V_NIL:
            return s_nil;
        case V_INT:
            return s_tint;
        case V_FLOAT:
            return s_tfloat;
        case V_BOOL:
            return s_tbool;
        case V_STR:
            return s_tstring;
        case V_ARR:
            return s_tarray;
        default:
            return s_nil;
    }
}

/* Built-in functions, in the order of the table below. */
enum {
    B_PRINT, B_INPUT, B_LEN, B_TYPE, B_INT, B_FLOAT, B_STRING, B_ARRAY, B_LOAD, B_SAVE,
    B_CLEAR, B_COLOR, B_CURSOR, B_WRITE, B_CONSOLE, B_DISPLAY, B_FILL, B_KEYBOARD, B_MOUSE,
    B_SLEEP, B_TICKS, B_SOCKET, B_CONNECT, B_SEND, B_RECV, B_CLOSE
};

/* Parameters: i = integer, s = string, ? = any type. */
static const struct {
    const char *name, *params;
} builtins[] = {
    {"print", "?"}, {"input", ""}, {"len", "?"}, {"type", "?"}, {"int", "?"}, {"float", "?"},
    {"string", "?"}, {"array", "i?"}, {"load", "s"}, {"save", "ss"}, {"clear", ""},
    {"color", "ii"}, {"cursor", "ii"}, {"write", "iii"}, {"console", ""}, {"display", ""},
    {"fill", "iii"}, {"keyboard", ""}, {"mouse", ""}, {"sleep", "i"}, {"ticks", ""},
    {"socket", "s"}, {"connect", "is"}, {"send", "is"}, {"recv", "i"}, {"close", "i"},
};

/* Read a line of printable characters from the keyboard. */
static value_t builtin_input(int line) {
    static char ibuf[256];
    int i = 0;
    unsigned int overflow = 0;
    for (;;) {
        int c = term_getchar();
        if (c == TERM_KEY_CTRL_C) {       /* only a stopped script's wait returns it */
            term_putchar('\n');
            error(line, "stopped");
            return VNIL();
        }
        if (c == '\n' || c == '\r') {
            break;
        }
        if (c == '\b') {
            if (overflow > 0) {
                overflow--;
            } else if (i > 0) {
                i--;
            } else {
                continue;
            }
            term_putchar('\b');
            continue;
        }
        if (c >= 32 && c < 127) {
            if (i < (int)sizeof(ibuf) - 1) {
                ibuf[i++] = (char)c;
            } else {
                overflow++;
            }
            term_putchar((char)c);
        }
    }
    ibuf[i] = '\0';
    term_putchar('\n');
    if (!gc_reserve_pool(i + 1, line)) {
        return VNIL();
    }
    return VSTR(pstrn(ibuf, i));
}

static value_t builtin_load(const value_t *path, int line) {
    int file_size;
    if (file_info(S(path->s), &file_size) != FILE_TYPE_FILE) {
        return VNIL();
    }
    if (file_size < 0 || file_size > RABBIT_FILE_CAPACITY) {
        return VNIL();
    }
    if (!gc_reserve_pool(file_size + 1, line)) {
        return VNIL();
    }
    /* Its root slot follows the path across collection. The extra byte also
     * detects a file that grew between the size check and open. */
    int n = file_read(S(path->s), &pool[pool_pos], file_size + 1);
    if (n != file_size) {
        return VNIL();
    }
    pool[pool_pos + n] = '\0';
    int idx = pool_pos;
    pool_pos += n + 1;
    return VSTR(idx);
}

/* Send a whole string. A TCP send takes one segment at a time. */
static value_t builtin_send(int sd, const char *data) {
    int len = strlen(data), off = 0;
    if (len == 0) {
        return VBOOL(net_send(sd, data, 0) >= 0);
    }
    while (off < len) {
        int w = net_send(sd, data + off, len - off);
        if (w < 0) {
            return VBOOL(0);
        }
        if (w == 0) {
            if (term_stop) {
                return VBOOL(0);
            }
            sleep_ms(2);
        }
        off += w;
    }
    return VBOOL(1);
}

static value_t builtin_recv(int sd, int line) {
    static char nbuf[1500];
    int n = net_recv(sd, nbuf, (int)sizeof(nbuf));
    if (n < 0) {
        return VNIL();
    }
    if (n == 0) {
        return VSTR(s_empty);
    }
    if (!gc_reserve_pool(n + 1, line)) {
        return VNIL();
    }
    return VSTR(pstrn(nbuf, n));
}

/* Not inlined: its variables would take stack in every level of eval's recursion. */
static __attribute__((noinline)) value_t call_builtin(int name_si, value_t *args, int nargs, int line) {
    int id = 0, count = (int)(sizeof(builtins) / sizeof(builtins[0]));
    while (id < count && strcmp(S(name_si), builtins[id].name) != 0) {
        id++;
    }
    if (id == count) {
        error(line, "undefined func");
        return VNIL();
    }
    const char *params = builtins[id].params;
    int bad = nargs != (int)strlen(params);
    for (int i = 0; i < nargs && !bad; i++) {
        bad = (params[i] == 'i' && args[i].type != V_INT) || (params[i] == 's' && args[i].type != V_STR);
    }
    if (bad) {
        error(line, "bad args");
        return VNIL();
    }

    value_t a = nargs > 0 ? args[0] : VNIL(), b = nargs > 1 ? args[1] : VNIL();
    int x, y;
    switch (id) {
        case B_PRINT:
            print_val(a);
            term_putchar('\n');
            break;
        case B_INPUT:
            return builtin_input(line);
        case B_LEN:
            if (a.type == V_STR) {
                return VINT(strlen(S(a.s)));
            }
            if (a.type == V_ARR) {
                return VINT(arrs[a.i].len);
            }
            error(line, "bad args");
            break;
        case B_TYPE:
            return VSTR(type_name(a));
        case B_INT:
            switch (a.type) {
                case V_INT:
                    return a;
                case V_FLOAT:
                    return VINT(float_to_int(a.f));
                case V_STR:
                    return VINT(my_atoi(S(a.s)));
                case V_BOOL:
                    return VINT(a.i);
            }
            error(line, "bad cast");
            break;
        case B_FLOAT:
            switch (a.type) {
                case V_FLOAT:
                    return a;
                case V_INT:
                case V_BOOL:
                    return VFLT((float)a.i);
                case V_STR:
                    return VFLT(my_atof(S(a.s)));
            }
            error(line, "bad cast");
            break;
        case B_STRING: {
            int s = val_to_str(a);
            return err_msg ? VNIL() : VSTR(s);
        }
        case B_ARRAY: {     /* the type name doubles as the constructor */
            int new_id = arr_alloc(a.i, line);
            if (new_id < 0) {
                break;
            }
            for (int k = 0; k < a.i; k++) {
                arr_pool[arrs[new_id].start + k] = args[1];    /* reread: allocation may collect */
            }
            return VARR(new_id);
        }
        case B_LOAD:
            return builtin_load(&args[0], line);
        case B_SAVE: {
            int len = strlen(S(b.s));
            return VBOOL(len <= RABBIT_FILE_CAPACITY && allowed_file(S(a.s)) &&
                         save_text(S(a.s), S(b.s), len));
        }
        case B_CLEAR:
            term_clear(-1);
            break;
        case B_COLOR:
            term_color((uint8_t)a.i, (uint8_t)b.i);
            break;
        case B_CURSOR:
            term_cursor(a.i, b.i);
            break;
        case B_WRITE:       /* write(column, row, character code) */
            term_putchar_at((char)args[2].i, a.i, b.i);
            break;
        case B_CONSOLE:     /* sizes and positions are packed in base 4096 */
            term_size(&x, &y);
            return VINT(wrap_add(wrap_mul(y, 4096), x));
        case B_DISPLAY:
            term_display(&x, &y);
            return VINT(wrap_add(wrap_mul(y, 4096), x));
        case B_FILL:
            term_fill(a.i, b.i, 1, 1, (uint32_t)args[2].i);
            break;
        case B_KEYBOARD:
            x = term_keyboard();
            return x < 0 ? VNIL() : VINT(x);
        case B_MOUSE: {
            int buttons = term_mouse(&x, &y);
            if (buttons < 0) {
                break;
            }
            return VINT(wrap_add(wrap_add(wrap_mul(buttons, 16777216), wrap_mul(y, 4096)), x));
        }
        case B_SLEEP:
            sleep_ms(a.i);
            break;
        case B_TICKS:       /* a nonnegative 31-bit millisecond count */
            return VINT((int)((now_us() / 1000) & 0x7FFFFFFFu));
        case B_SOCKET: {
            int tcp = strcmp(S(a.s), "tcp") == 0;
            if (!tcp && strcmp(S(a.s), "udp") != 0) {
                error(line, "bad proto");
                break;
            }
            x = tcp ? net_socket() : -1;     /* SOS2 apps have no UDP */
            return x < 0 ? VNIL() : VINT(x);
        }
        case B_CONNECT:     /* "a.b.c.d:port", or a host's name before the port */
            return net_tristate(net_connect(a.i, S(b.s)));
        case B_SEND:
            return builtin_send(a.i, S(b.s));
        case B_RECV:
            return builtin_recv(a.i, line);
        case B_CLOSE:
            return net_tristate(net_close(a.i));
    }
    return VNIL();
}

static int ret_flag;
static value_t ret_val;

/* File scripts pin their syntax strings once. The REPL mixes new syntax
 * with runtime values, so its live syntax participates in each collection. */
#define GC_BLOCK  256
static int repl_mode;
static int gc_pool_trigger, gc_arr_trigger, gc_narr_trigger;
static uint32_t str_mark[POOL_SZ / 32];      /* bit per byte: live string starts */
static uint32_t arr_mark[MAX_ARRAYS / 32];
static int arr_fwd[MAX_ARRAYS];
static int arr_work[MAX_ARRAYS];
static int gc_nwork;
/* Live bytes before each block, plus a sentinel: script text may fill the
 * pool exactly, making gc_pool_base == POOL_SZ index one past the last block. */
static int str_prefix[POOL_SZ / GC_BLOCK + 1];

static int troot_push(value_t v, int line) {
    if (ntroot >= MAX_TROOT) {
        error(line, "recursion too deep");
        return -1;
    }
    troots[ntroot] = v;
    return ntroot++;
}

static int bit_test(const uint32_t *m, int i) {
    return (int)((m[i >> 5] >> (i & 31)) & 1u);
}

static void bit_set(uint32_t *m, int i) {
    m[i >> 5] |= 1u << (i & 31);
}

static void gc_set_triggers(void) {
    /* Collect again once half of the currently free space is consumed, so a
     * script whose live data nearly fills a pool still makes progress between
     * passes instead of collecting on every statement. */
    gc_pool_trigger = pool_pos + (POOL_SZ - pool_pos) / 2;
    gc_arr_trigger = arr_pool_pos + (ARR_POOL_SZ - arr_pool_pos) / 2;
    gc_narr_trigger = narr + (MAX_ARRAYS - narr) / 2;
}

/* Boundary collections keep on-demand pauses rare; correctness never depends
 * on them, because every runtime allocation site collects before failing. */
static int gc_due(void) {
    return pool_pos > gc_pool_trigger || arr_pool_pos > gc_arr_trigger ||
           narr > gc_narr_trigger;
}

static void gc_mark(value_t v) {
    if (v.type == V_STR) {
        if (v.s >= gc_pool_base && v.s < pool_pos) {
            bit_set(str_mark, v.s);
        }
    } else if (v.type == V_ARR) {
        if (v.i >= 0 && v.i < narr && !bit_test(arr_mark, v.i)) {
            bit_set(arr_mark, v.i);
            arr_work[gc_nwork++] = v.i;   /* each id is queued at most once */
        }
    }
}

/* New offset of a live runtime string that still sits at its old offset. */
static int gc_str_fwd(int old) {
    int blk = old / GC_BLOCK;
    int n = gc_pool_base + str_prefix[blk];
    /* Strings never overlap and `old` starts one, so every live string that
     * starts in [block start, old) also ends before old: the scan below touches
     * at most GC_BLOCK bytes in total. */
    for (int p = blk * GC_BLOCK; p < old; p++) {
        if (bit_test(str_mark, p)) {
            n += strlen(&pool[p]) + 1;
        }
    }
    return n;
}

static void gc_mark_string(int *offset) {
    gc_mark(VSTR(*offset));
}

static void gc_fix_string(int *offset) {
    if (*offset >= gc_pool_base && *offset < pool_pos) {
        *offset = gc_str_fwd(*offset);
    }
}

static void visit_node_strings(int start, int end, void (*visit)(int *)) {
    for (int i = start; i < end; i++) {
        node_t *nd = &nodes[i];
        if (nd->type == N_LIT && nd->val.type == V_STR) {
            visit(&nd->val.s);
        } else if (nd->type == N_VAR || nd->type == N_ASGN ||
                   nd->type == N_ID || nd->type == N_CALL) {
            visit(&nd->si);
        }
    }
}

static void visit_repl_strings(void (*visit)(int *)) {
    visit_node_strings(0, nnod, visit);
    visit_node_strings(prompt_start, MAX_NODE, visit);
    for (int i = 0; i < nfn; i++) {
        visit(&fns[i].name);
        for (int j = 0; j < fns[i].nparam; j++) {
            visit(&fns[i].params[j]);
        }
    }
    for (int i = 0; i < nimported; i++) {
        visit(&imported[i]);
    }
}

static void gc_fix(value_t *v, int old_narr) {
    if (v->type == V_ARR) {
        if (v->i >= 0 && v->i < old_narr && arr_fwd[v->i] >= 0) {
            v->i = arr_fwd[v->i];
        }
    } else if (v->type == V_STR) {
        gc_fix_string(&v->s);
    }
}

static void gc_run(void) {
    memset(str_mark, 0, sizeof(str_mark));
    memset(arr_mark, 0, sizeof(arr_mark));
    gc_nwork = 0;

    /* Mark from the roots, then transitively through array elements. */
    if (repl_mode) {
        visit_repl_strings(gc_mark_string);
    }
    for (int i = 0; i < nvar; i++) {
        gc_mark(vars[i].val);
        gc_mark(VSTR(vars[i].name));
    }
    for (int i = 0; i < ntroot; i++) {
        gc_mark(troots[i]);
    }
    if (ret_flag) {
        gc_mark(ret_val);
    }
    while (gc_nwork > 0) {
        arr_hdr_t *a = &arrs[arr_work[--gc_nwork]];
        for (int j = 0; j < a->len; j++) {
            gc_mark(arr_pool[a->start + j]);
        }
    }

    /* Per-block prefix of live string bytes, consumed by gc_str_fwd. */
    int live = 0;
    str_prefix[gc_pool_base / GC_BLOCK] = 0;
    for (int p = gc_pool_base; p < pool_pos; p++) {
        if ((p % GC_BLOCK) == 0) {
            str_prefix[p / GC_BLOCK] = live;
        }
        if (bit_test(str_mark, p)) {
            live += strlen(&pool[p]) + 1;
        }
    }

    /* Compact arrays: headers by id, elements by address (both increase
     * together, so a destination never passes its source). */
    int old_narr = narr, nid = 0, npos = 0;
    for (int i = 0; i < old_narr; i++) {
        if (!bit_test(arr_mark, i)) {
            arr_fwd[i] = -1;
            continue;
        }
        int len = arrs[i].len, start = arrs[i].start;
        arr_fwd[i] = nid;
        if (npos != start) {
            memmove(&arr_pool[npos], &arr_pool[start], (size_t)len * sizeof(value_t));
        }
        arrs[nid].start = npos;
        arrs[nid].len = len;
        nid++;
        npos += len;
    }

    /* Rewrite every reference while strings still sit at their old offsets. */
    if (repl_mode) {
        visit_repl_strings(gc_fix_string);
    }
    for (int i = 0; i < nvar; i++) {
        gc_fix(&vars[i].val, old_narr);
        gc_fix_string(&vars[i].name);
    }
    for (int i = 0; i < ntroot; i++) {
        gc_fix(&troots[i], old_narr);
    }
    if (ret_flag) {
        gc_fix(&ret_val, old_narr);
    } else {
        ret_val = VNIL();
    }
    for (int i = 0; i < npos; i++) {
        gc_fix(&arr_pool[i], old_narr);
    }
    narr = nid;
    arr_pool_pos = npos;

    /* Slide live strings down in address order. */
    int np = gc_pool_base;
    for (int p = gc_pool_base; p < pool_pos; p++) {
        if (!bit_test(str_mark, p)) {
            continue;
        }
        int len = strlen(&pool[p]) + 1;
        if (np != p) {
            memmove(&pool[np], &pool[p], (size_t)len);
        }
        np += len;
        p += len - 1;
    }
    pool_pos = np;
    gc_set_triggers();
}

/* Collect on demand before reporting a full pool. */
static int gc_reserve_pool(int need, int line) {
    if (need > POOL_SZ - pool_pos) {
        gc_run();
    }
    if (need > POOL_SZ - pool_pos) {
        error(line, "pool full");
        return 0;
    }
    return 1;
}

static int arr_alloc(int count, int line) {
    if (count < 0 || count > ARR_POOL_SZ) {
        error(line, "overflow");
        return -1;
    }
    if (narr == MAX_ARRAYS || count > ARR_POOL_SZ - arr_pool_pos) {
        gc_run();
    }
    if (narr == MAX_ARRAYS || count > ARR_POOL_SZ - arr_pool_pos) {
        error(line, "overflow");
        return -1;
    }
    int id = narr++;
    arrs[id].start = arr_pool_pos;
    arrs[id].len = count;
    arr_pool_pos += count;
    return id;
}

static value_t call_fn(int fi, value_t *args, int nargs, int l) {
    fn_t *fn = &fns[fi];
    if (nargs != fn->nparam) {
        error(l, "bad args");
        return VNIL();
    }
    if (stack_low()) {
        error(l, "recursion too deep");
        return VNIL();
    }
    int sv = nvar, ss = scope, sb = var_base, sl = cur_line;
    int sr = ret_flag;
    value_t srv = ret_val;
    var_base = nvar;
    scope = 1;
    for (int i = 0; i < fn->nparam; i++) {
        push_var(fn->params[i], args[i], l);
    }
    /* Parameters now own the arguments. Release their temporary roots. */
    ntroot -= nargs;
    ret_flag = 0;
    exec_block(fn->body);
    value_t result = ret_flag ? ret_val : VNIL();
    ret_flag = sr;
    ret_val = srv;
    nvar = sv;
    scope = ss;
    var_base = sb;
    cur_line = sl;      /* errors after the call blame the caller's statement */
    return result;
}

static value_t eval(int n) {
    if (err_msg || n < 0) {
        return VNIL();
    }
    node_t *nd = &nodes[n];
    /* The AST can be deeper than the parser call stack. */
    if (stack_low()) {
        error(nd->line, "recursion too deep");
        return VNIL();
    }

    switch (nd->type) {
        case N_LIT:
            return nd->val;

        case N_ID: {
            var_t *v = find_var(nd->si);
            if (!v) {
                error(nd->line, "undefined var");
                return VNIL();
            }
            return v->val;
        }

        case N_UN: {
            value_t a = eval(nd->c1);
            if (err_msg) {
                return VNIL();
            }
            switch (nd->op) {
                case T_BANG:
                    return VBOOL(!truthy(a));
                case T_MINUS:
                    if (a.type == V_INT) {
                        return VINT(wrap_neg(a.i));
                    }
                    if (a.type == V_FLOAT) {
                        return VFLT(-a.f);
                    }
                    break;
                case T_PLUS:
                    if (a.type == V_INT || a.type == V_FLOAT) {
                        return a;
                    }
                    break;
            }
            error(nd->line, "bad op");
            return VNIL();
        }

        case N_BIN: {
            /* Logical operators yield a boolean, and skip the right side when
             * the left side already decides the result. */
            if (nd->op == T_AND || nd->op == T_OR) {
                value_t a = eval(nd->c1);
                if (err_msg) {
                    return VNIL();
                }
                if (truthy(a) == (nd->op == T_OR)) {
                    return VBOOL(nd->op == T_OR);
                }
                value_t b = eval(nd->c2);
                if (err_msg) {
                    return VNIL();
                }
                return VBOOL(truthy(b));
            }

            value_t a = eval(nd->c1);
            if (err_msg) {
                return VNIL();
            }
            /* Park a on the temp-root stack: evaluating b may call a function, and
             * a collection at one of its statement boundaries can move a's storage. */
            int mark = troot_push(a, nd->line);
            if (mark < 0) {
                return VNIL();
            }
            value_t b = eval(nd->c2);
            a = troots[mark];
            ntroot = mark;
            if (err_msg) {
                return VNIL();
            }

            if (nd->op == T_EQ || nd->op == T_NEQ) {
                /* Strings are equal by content, arrays only if they are the same array. */
                int eq = a.type == b.type &&
                         (a.type == V_NIL || (a.type == V_FLOAT ? a.f == b.f :
                                              a.type == V_STR ? strcmp(S(a.s), S(b.s)) == 0 : a.i == b.i));
                return VBOOL(nd->op == T_EQ ? eq : !eq);
            }

            if (a.type == V_NIL || b.type == V_NIL) {
                error(nd->line, "nil in op");
                return VNIL();
            }

            if (nd->op == T_PLUS && a.type == V_ARR && b.type == V_ARR) {
                int total = arrs[a.i].len + arrs[b.i].len;
                /* Root both operands so an on-demand collection is safe, then
                 * reload them (it may have renumbered the arrays). */
                int ma = troot_push(a, nd->line), mb = troot_push(b, nd->line);
                if (ma < 0 || mb < 0) {
                    ntroot = mark;
                    return VNIL();
                }
                int id = arr_alloc(total, nd->line);
                a = troots[ma];
                b = troots[mb];
                ntroot = mark;
                if (id < 0) {
                    return VNIL();
                }
                arr_hdr_t *ha = &arrs[a.i], *hb = &arrs[b.i];
                value_t *items = &arr_pool[arrs[id].start];
                memcpy(items, &arr_pool[ha->start], ha->len * sizeof(value_t));
                memcpy(items + ha->len, &arr_pool[hb->start], hb->len * sizeof(value_t));
                return VARR(id);
            }

            if (nd->op == T_PLUS && a.type == V_STR && b.type == V_STR) {
                int la = strlen(S(a.s)), lb = strlen(S(b.s));
                int ma = troot_push(a, nd->line), mb = troot_push(b, nd->line);
                if (ma < 0 || mb < 0) {
                    ntroot = mark;
                    return VNIL();
                }
                if (!gc_reserve_pool(la + lb + 1, nd->line)) {
                    ntroot = mark;
                    return VNIL();
                }
                a = troots[ma];
                b = troots[mb];
                ntroot = mark;
                int idx = pool_pos;
                memcpy(&pool[idx], S(a.s), la);
                memcpy(&pool[idx + la], S(b.s), lb + 1);
                pool_pos += la + lb + 1;
                return VSTR(idx);
            }

            if (a.type != b.type) {
                error(nd->line, "type mismatch");
                return VNIL();
            }

            if (nd->op == T_LT || nd->op == T_LE || nd->op == T_GT || nd->op == T_GE) {
                /* less, equal, greater: all false when a float is not a number */
                int lt, eq, gt;
                if (a.type == V_STR) {
                    int c = strcmp(S(a.s), S(b.s));     /* byte order */
                    lt = c < 0;
                    eq = c == 0;
                    gt = c > 0;
                } else if (a.type == V_INT) {
                    lt = a.i < b.i;
                    eq = a.i == b.i;
                    gt = a.i > b.i;
                } else if (a.type == V_FLOAT) {
                    lt = a.f < b.f;
                    eq = a.f == b.f;
                    gt = a.f > b.f;
                } else {
                    error(nd->line, "bad op");
                    return VNIL();
                }
                return VBOOL(nd->op == T_LT ? lt : nd->op == T_LE ? lt || eq :
                             nd->op == T_GT ? gt : gt || eq);
            }

            if (a.type == V_INT) {
                switch (nd->op) {
                    case T_PLUS:
                        return VINT(wrap_add(a.i, b.i));
                    case T_MINUS:
                        return VINT(wrap_sub(a.i, b.i));
                    case T_STAR:
                        return VINT(wrap_mul(a.i, b.i));
                    case T_SLASH:
                        if (b.i == 0) {
                            error(nd->line, "division by zero");
                            return VNIL();
                        }
                        /* INT_MIN / -1 overflows and traps on some CPUs. Wrap instead. */
                        return VINT(a.i == R_INT_MIN && b.i == -1 ? R_INT_MIN : a.i / b.i);
                    case T_MOD:
                        if (b.i == 0) {
                            error(nd->line, "modulo by zero");
                            return VNIL();
                        }
                        return VINT(a.i == R_INT_MIN && b.i == -1 ? 0 : a.i % b.i);
                }
            }

            if (a.type == V_FLOAT) {
                switch (nd->op) {
                    case T_PLUS:
                        return VFLT(a.f + b.f);
                    case T_MINUS:
                        return VFLT(a.f - b.f);
                    case T_STAR:
                        return VFLT(a.f * b.f);
                    case T_SLASH:
                        if (b.f == 0.0f) {
                            error(nd->line, "division by zero");
                            return VNIL();
                        }
                        return VFLT(a.f / b.f);
                }
            }

            error(nd->line, "bad op");
            return VNIL();
        }

        case N_INDEX: {
            int mark = ntroot;
            int index = eval_index(n, 0);
            value_t result = VNIL();
            if (index >= 0) {
                value_t base = troots[mark];
                result = base.type == V_STR ? VINT((unsigned char)S(base.s)[index])
                                           : arr_pool[arrs[base.i].start + index];
            }
            ntroot = mark;
            return result;
        }

        case N_CALL: {
            int nargs = 0;
            int arg = nd->c1;
            int mark = ntroot;
            while (arg != -1 && nargs < MAX_PARAM) {
                value_t v = eval(arg);
                if (err_msg) {
                    ntroot = mark;
                    return VNIL();
                }
                /* Root each argument: a later argument's evaluation may run a
                 * function whose statement boundaries collect garbage. */
                if (troot_push(v, nd->line) < 0) {
                    ntroot = mark;
                    return VNIL();
                }
                nargs++;
                arg = nodes[arg].next;
            }
            if (arg != -1) {
                ntroot = mark;
                error(nd->line, "too many arguments");
                return VNIL();
            }
            /* Use the root stack as the argument array so a collecting builtin sees current values. */
            int fi = find_fn(nd->si);
            value_t result = fi >= 0 ? call_fn(fi, &troots[mark], nargs, nd->line)
                                     : call_builtin(nd->si, &troots[mark], nargs, nd->line);
            ntroot = mark;
            return result;
        }

        case N_ARR: {
            int count = 0;
            for (int e = nd->c1; e != -1; e = nodes[e].next) {
                count++;
            }
            int id = arr_alloc(count, nd->line);
            if (id < 0) {
                return VNIL();
            }
            /* Element evaluation can collect. Give the collector valid slots from the start. */
            for (int k = 0; k < count; k++) {
                arr_pool[arrs[id].start + k] = VNIL();
            }
            /* Root the half-built array; a collection may also renumber it. */
            int mark = troot_push(VARR(id), nd->line);
            if (mark < 0) {
                return VNIL();
            }
            int k = 0;
            for (int e = nd->c1; e != -1; e = nodes[e].next) {
                value_t ev = eval(e);
                if (err_msg) {
                    ntroot = mark;
                    return VNIL();
                }
                id = troots[mark].i;
                arr_pool[arrs[id].start + k++] = ev;
            }
            ntroot = mark;
            return VARR(id);
        }
    }

    error(nd->line, "bad node");
    return VNIL();
}

/* A running script lets the terminal show its output and read its input
 * every 256 statements or loop turns, and Ctrl-C ends it there. */
static void poll_terminal(int line) {
    static unsigned turns;
    if (!(++turns & 255)) {
        term_poll();
    }
    if (term_stop) {
        error(line, "stopped");
    }
}

static void exec_stmt(int n) {
    if (err_msg || ret_flag || n < 0) {
        return;
    }
    node_t *nd = &nodes[n];
    if (stack_low()) {
        error(nd->line, "recursion too deep");
        return;
    }
    cur_line = nd->line;

    switch (nd->type) {
        case N_VAR:
        case N_ASGN: {
            var_t *vp = find_var(nd->si);
            if (nd->type == N_VAR) {
                if (vp && vp->depth == scope) {
                    error(nd->line, "duplicate var");
                    break;
                }
                vp = NULL;  /* A new binding shadows an outer name after its initializer. */
            } else if (!vp) {
                error(nd->line, "undefined var");
                break;
            }
            /* vars[] slots stay put across RHS calls and garbage collection. Validate
             * the target first, and publish the new value only if evaluation succeeds. */
            value_t v = eval(nd->c1);
            if (err_msg) {
                break;
            }
            if (vp) {
                vp->val = v;
            } else {
                push_var(nd->si, v, nd->line);
            }
            break;
        }
        case N_SET: {
            int mark = ntroot;
            int index = eval_index(n, 1);
            if (index >= 0) {
                value_t v = eval(nd->si);
                if (!err_msg) {
                    arr_pool[arrs[troots[mark].i].start + index] = v;
                }
            }
            ntroot = mark;
            break;
        }
        case N_IF: {
            value_t cond = eval(nd->c1);
            if (err_msg) {
                break;
            }
            int blk = truthy(cond) ? nd->c2 : nd->si;
            if (blk != -1) {
                scope++;
                exec_block(blk);
                pop_scope(scope);
                scope--;
            }
            break;
        }
        case N_WHILE: {
            while (!err_msg && !ret_flag) {
                /* The top of an iteration is a boundary too (the previous condition
                 * is dead); an empty body has no statement boundary of its own. */
                if (gc_due()) {
                    gc_run();
                }
                poll_terminal(nd->line);
                cur_line = nd->line;   /* body statements moved it; blame the condition */
                value_t cond = eval(nd->c1);
                if (err_msg || !truthy(cond)) {
                    break;
                }
                scope++;
                exec_block(nd->c2);
                pop_scope(scope);
                scope--;
            }
            break;
        }
        case N_RET: {
            ret_val = eval(nd->c1);
            if (!err_msg) {
                ret_flag = 1;
            }
            break;
        }
        case N_EXPST:
            eval(nd->c1);
            break;
    }
}

static void exec_block(int n) {
    if (err_msg || n < 0) {
        return;
    }
    if (stack_low()) {
        error(nodes[n].line, "recursion too deep");
        return;
    }
    int s = nodes[n].c1;
    while (s != -1 && !err_msg && !ret_flag) {
        if (gc_due()) {
            gc_run();
        }
        poll_terminal(nodes[s].line);
        exec_stmt(s);
        s = nodes[s].next;
    }
}

/* REPL statements share one persistent function frame. */

/* Read a REPL submission into srcbuf. Return its length, zero when there is
 * nothing to run, or -1 to quit. A blank line or a trailing semicolon submits
 * once strings and brackets close, and Ctrl-C discards what was typed. */
static int repl_read(void) {
    int len = 0, depth = 0, quoted = 0, escaped = 0, comment = 0, last = 0;
    for (;;) {
        int start = len;
        unsigned overflow = 0;
        term_print(len ? "... " : ">>> ");
        for (;;) {
            int c = term_getchar();
            if (c == TERM_KEY_CTRL_D) {
                term_putchar('\n');
                return -1;
            }
            if (c == TERM_KEY_CTRL_C) {
                term_print("^C\n");
                return 0;
            }
            if (c == '\n' || c == '\r') {
                break;
            }
            if (c == TERM_KEY_BACKSPACE) {
                if (overflow) {
                    overflow--;
                } else if (len > start) {
                    len--;
                } else {
                    continue;
                }
                term_putchar('\b');
            } else if (c == '\t' || (c >= 32 && c < 127)) {
                if (len < RABBIT_FILE_CAPACITY - 1) {
                    srcbuf[len++] = (char)c;
                } else {
                    overflow++;
                }
                /* One cell per stored byte keeps Backspace in step; the
                 * framebuffer console would draw a glyph for a raw tab. */
                term_putchar(c == '\t' ? ' ' : (char)c);
            }
        }
        srcbuf[len] = '\0';
        term_putchar('\n');
        if (overflow) {
            goto too_long;
        }
        int p = start;
        while (srcbuf[p] == ' ' || srcbuf[p] == '\t') {
            p++;
        }
        if (!srcbuf[p] && !quoted && depth <= 0) {
            /* Drop the newline ending the last typed line, so an error at
             * end of input blames that line rather than the blank one. */
            if (start) {
                start--;
            }
            srcbuf[start] = '\0';
            return start;
        }
        if (!start && srcbuf[p] == ':') {
            while (len > p && (srcbuf[len - 1] == ' ' || srcbuf[len - 1] == '\t')) {
                len--;
            }
            srcbuf[len] = '\0';
            memmove(srcbuf, srcbuf + p, (size_t)(len - p + 1));
            return len - p;
        }
        if (len >= RABBIT_FILE_CAPACITY) {
            goto too_long;
        }
        srcbuf[len++] = '\n';
        srcbuf[len] = '\0';
        for (int i = start; i < len; i++) {   /* only this line's bytes */
            char c = srcbuf[i];
            if (comment) {
                if (c == '\n') {
                    comment = 0;
                }
                continue;
            }
            if (quoted) {
                if (escaped) {
                    escaped = 0;
                } else if (c == '\\') {
                    escaped = 1;
                } else if (c == '"') {
                    quoted = 0;
                }
                continue;
            }
            if (c == '#') {
                comment = 1;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\n') {
                continue;
            }
            last = c;
            if (c == '"') {
                quoted = 1;
            } else if (c == '(' || c == '[' || c == '{') {
                depth++;
            } else if (c == ')' || c == ']' || c == '}') {
                depth--;
            }
        }
        if (!quoted && depth <= 0 && last == ';') {
            srcbuf[--len] = '\0';
            return len;
        }
    }
too_long:
    term_print("Input too long; submission discarded\n");
    return 0;
}

static int parse_repl(void) {
    int block = new_node(N_BLOCK, 1), last = -1;
    while (!at(T_EOF) && !err_msg) {
        /* A ';' after a closing brace lets Enter submit a declaration or
         * block without the blank line; it is not a statement. */
        if (at(T_SEMI)) {
            advance();
            continue;
        }
        if (parse_decl(0)) {
            continue;
        }
        int n = parse_item();
        if (err_msg) {
            break;
        }
        if (last < 0) {
            nodes[block].c1 = n;
        } else {
            nodes[last].next = n;
        }
        last = n;
    }
    return block;
}

static void repl_submit(int len) {
    /* Checkpoint the parse storage so an invalid submission can be discarded. */
    gc_run();
    int pm = pool_pos, nm = nnod, fm = nfn, im = nimported;
    tokenize(srcbuf, len);
    int block = -1;
    if (!err_msg) {
        parsing_prompt = 1;
        block = parse_repl();
        parsing_prompt = 0;
    }
    if (err_msg) {
        show_error();
        pool_pos = pm;
        nnod = nm;
        nfn = fm;
        nimported = im;
    } else {
        term_run(1);
        exec_block(block);
        term_run(0);
        if (err_msg) {
            show_error();
        }
    }
    prompt_start = MAX_NODE;
    /* Reset tokenization and source locations for the next submission. */
    tp = ntok = cur_line = 0;
    err_msg = NULL;
}

/* The file a prompt command names: name.ra, in the prompt's directory unless
 * the name starts at the root. Return 0 when there is no name or it is too
 * long. */
static int command_path(const char *name, char *path) {
    int n = (int)strlen(name);
    const char *prefix = name[0] == '/' ? "" : base_dir;
    const char *suffix = n > 3 && strcmp(name + n - 3, ".ra") == 0 ? "" : ".ra";
    if (!n || strlen(prefix) + n + strlen(suffix) > FILE_PATH_MAX) {
        term_print(n ? "Name too long\n" : "Which script? Give its name\n");
        return 0;
    }
    strcpy(path, prefix);
    strcat(path, name);
    strcat(path, suffix);
    normalize_import_path(path);
    return 1;
}

/* :run. The script's functions, its main() and what it imports are loaded
 * for the run alone, over the prompt's own, and unloaded after it: the prompt
 * keeps its functions and variables, and a script changed since runs as it
 * now is. */
static int read_script(const char *path) {
    int file_size;
    int type = file_info(path, &file_size);
    if (type != FILE_TYPE_FILE) {
        term_print(type < 0 ? "File not found: " : "Not a file: ");
        term_print(path);
        term_putchar('\n');
        return -1;
    }
    if (file_size > RABBIT_FILE_CAPACITY) {
        term_print("Source exceeds 32 KB Rabbit capacity\n");
        return -1;
    }
    int len = file_read(path, srcbuf, sizeof(srcbuf));
    if (len < 0) {
        term_print("Cannot read: ");
        term_print(path);
        term_putchar('\n');
        return -1;
    }
    if (len > RABBIT_FILE_CAPACITY) {
        term_print("Source exceeds 32 KB Rabbit capacity\n");
        return -1;
    }
    srcbuf[len] = '\0';

    return len;
}

static void run_file(const char *path) {
    static char prompt_dir[IMPORT_CANON_PATH];
    int len = read_script(path);
    if (len < 0) return;

    /* Checkpoint as repl_submit does. Nested imports are relative to the file. */
    gc_run();
    int pm = pool_pos, nm = nnod, fm = nfn, im = nimported;
    first_fn = fm;
    /* Keep the prompt's import strings rooted across script collections.
     * Reparse its modules from disk even if the prompt loaded them earlier. */
    int roots = ntroot;
    for (int i = 0; i < im; ++i) troot_push(VSTR(imported[i]), 0);
    nimported = 0;
    strcpy(prompt_dir, base_dir);
    extract_dir(path);
    tokenize(srcbuf, len);
    if (!err_msg) {
        tp = 0;
        parse_file(0);
    }
    if (err_msg) {
        show_error();
        pool_pos = pm;
    } else {
        int mi = find_fn(s_main);
        if (mi < 0) {
            term_print("no main() function\n");
        } else if (fns[mi].nparam != 0) {
            term_print("main() takes no args\n");
        } else {
            term_run(1);
            call_fn(mi, NULL, 0, 0);
            term_run(0);
            if (err_msg) {
                show_error();
            }
        }
    }
    /* The next collection takes the script's strings with it. */
    nnod = nm;
    nfn = fm;
    first_fn = 0;
    for (int i = 0; i < im; ++i) imported[i] = troots[roots + i].s;
    ntroot = roots;
    nimported = im;
    strcpy(base_dir, prompt_dir);
    tp = ntok = cur_line = 0;
    err_msg = NULL;
}

/* :list. The scripts in the prompt's directory, by the names :run takes,
 * in rows as wide as the console. */
static int list_column, list_columns;

static void list_name(const char *name) {
    int n = (int)strlen(name) - 3;
    if (n <= 0 || strcmp(name + n, ".ra") != 0) {
        return;
    }
    if (list_column && list_column + 2 + n > list_columns) {
        term_putchar('\n');
        list_column = 0;
    }
    if (list_column) {
        term_print("  ");
        list_column += 2;
    }
    for (int i = 0; i < n; i++) {
        term_putchar(name[i]);
    }
    list_column += n;
}

static void list_command(void) {
    int rows;
    term_size(&list_columns, &rows);
    list_column = 0;
    if (file_list(base_dir, list_name) < 0 || !list_column) {
        term_print("No scripts yet");
    }
    term_putchar('\n');
}

/* A prompt command, ":" aside: its word, and the name after it. */
static void command(char *line) {
    char *name = line;
    while (*name && *name != ' ' && *name != '\t') {
        name++;
    }
    if (*name) {
        *name++ = '\0';
        while (*name == ' ' || *name == '\t') {
            name++;
        }
    }
    static char path[FILE_PATH_MAX + 1];
    if (strcmp(line, "list") == 0 && !*name) {
        list_command();
    } else if (strcmp(line, "run") == 0) {
        if (command_path(name, path)) {
            run_file(path);
        }
    } else {
        term_print("Unknown command. Try :list, :run name or :quit\n");
    }
}

static int run_repl(void) {
    repl_mode = 1;
    /* Relative imports and the commands' names resolve against the working
     * directory. The canonical form is "/a/b"; add the trailing slash
     * extract_dir() keeps. */
    if (!getcwd(base_dir, sizeof(base_dir))) {
        term_print("Cannot resolve working directory\n");
        return 1;
    }
    int n = (int)strlen(base_dir);
    if (n > 1) {
        if (n >= (int)sizeof(base_dir) - 1) {
            term_print("Import path too long\n");
            return 1;
        }
        base_dir[n++] = '/';
        base_dir[n] = '\0';
    }
    term_print("Rabbit 1.0: ; submits; a blank line ends blocks.\n"
               ":list shows the scripts, :run name runs one, :quit closes.\n");
    for (;;) {
        int len = repl_read();
        if (len < 0) {
            return 0;
        }
        if (!len) {
            continue;
        }
        if (strcmp(srcbuf, ":quit") == 0) {
            return 0;
        }
        if (srcbuf[0] == ':') {
            command(srcbuf + 1);
            continue;
        }
        repl_submit(len);
        if (ret_flag) {
            return 0;
        }
    }
}

static void init_interpreter(void) {
    /* Preallocate the strings used for type names and formatting. */
    static const struct {
        const char *name;
        int *slot;
    } symbols[] = {
        {"nil", &s_nil}, {"true", &s_true}, {"false", &s_false},
        {"main", &s_main}, {"int", &s_tint}, {"float", &s_tfloat},
        {"bool", &s_tbool}, {"string", &s_tstring}, {"array", &s_tarray},
        {"", &s_empty}
    };
    for (unsigned i = 0; i < sizeof(symbols) / sizeof(symbols[0]); i++) {
        *symbols[i].slot = pstr(symbols[i].name);
    }

    gc_pool_base = pool_pos;
    gc_set_triggers();
}

static void reset_interpreter(const char *directory) {
    file_root = directory;
    prompt_start = MAX_NODE;
    tp = ntok = cur_line = parsing_prompt = repl_mode = 0;
    pool_pos = narr = arr_pool_pos = ntroot = nnod = nfn = first_fn = 0;
    nvar = scope = var_base = nimported = nimporting = ret_flag = 0;
    err_msg = NULL;
    init_interpreter();
}

int rabbit_prompt(const char *directory) {
    reset_interpreter(directory);
    stack_floor = (const char *)__builtin_frame_address(0) - STACK_BUDGET;
    int result = run_repl();
    for (int sd = 0; sd < SOCKETS; ++sd) net_close(sd);
    file_root = NULL;
    return result;
}

/* All AST references are indexes, including the strings in the pool.
 * The runner is built from this same source for the same target. Copy
 * only the used entries, including imported functions, into the ELF. */
struct rabbit_image {
    int functions, nodes, strings, entry;
    unsigned char data[];
};

void *rabbit_build(const char *path, size_t *size) {
    char absolute[FILE_PATH_MAX + 1], root[FILE_PATH_MAX + 1];
    if (!realpath(path, absolute) || extract_dir(absolute)) {
        term_print("Cannot open script\n");
        return NULL;
    }
    strcpy(root, base_dir);
    if (root[1]) root[strlen(root) - 1] = 0;
    reset_interpreter(root);
    stack_floor = (const char *)__builtin_frame_address(0) - STACK_BUDGET;
    int length = read_script(absolute);
    if (length >= 0) {
        tokenize(srcbuf, length);
        tp = 0;
        if (!err_msg) parse_file(0);
    }
    file_root = NULL;
    if (length < 0) return NULL;
    if (err_msg) {
        show_error();
        return NULL;
    }
    int entry = find_fn(s_main);
    if (entry < 0 || fns[entry].nparam) {
        term_print("Expected func main() with no arguments\n");
        return NULL;
    }
    size_t funcs = nfn * sizeof(fn_t), syntax = nnod * sizeof(node_t);
    *size = sizeof(struct rabbit_image) + funcs + syntax + pool_pos;
    struct rabbit_image *image = malloc(*size);
    if (!image) {
        term_print("Out of memory\n");
        return NULL;
    }
    *image = (struct rabbit_image){nfn, nnod, pool_pos, entry};
    memcpy(image->data, fns, funcs);
    memcpy(image->data + funcs, nodes, syntax);
    memcpy(image->data + funcs + syntax, pool, pool_pos);
    return image;
}

int rabbit_run(const void *data) {
    const struct rabbit_image *image = data;
    term_start();
    if (chdir("/data")) return 1;
    reset_interpreter(NULL);
    stack_floor = (const char *)__builtin_frame_address(0) - STACK_BUDGET;
    nfn = image->functions;
    nnod = image->nodes;
    gc_pool_base = pool_pos = image->strings;
    size_t funcs = nfn * sizeof(fn_t), syntax = nnod * sizeof(node_t);
    memcpy(fns, image->data, funcs);
    memcpy(nodes, image->data + funcs, syntax);
    memcpy(pool, image->data + funcs + syntax, pool_pos);
    gc_set_triggers();
    term_run(1);
    call_fn(image->entry, NULL, 0, 0);
    term_run(0);
    if (err_msg) show_error();
    term_getchar();
    return err_msg != NULL;
}

/* The reference assembler: .tasm text -> a TRN0 image, in C. */
#include "../src/trine_int.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

int trine_assemble_ref(const char *src, size_t srclen, uint8_t **out_bytes, size_t *out_len,
                       char *err, size_t errsz);

#define MAX_LABEL 63
#define MAX_LINE  512

typedef struct { char name[MAX_LABEL + 1]; uint32_t addr; } Label;
typedef struct { char name[MAX_LABEL + 1]; uint32_t off, size; } DItem;

typedef struct {
    Label   *lab;  size_t nlab,  clab;
    int64_t *cst;  size_t ncst,  ccst;
    uint32_t *code; size_t ncode, ccode;
    char entry_name[MAX_LABEL + 1];
    int  have_entry;
    uint32_t n_mem;
    char *err; size_t errsz;
    int   line;
    DItem   *dit; size_t ndit, cdit;        /* data items, in order */
    uint8_t *dat; size_t ndat, cdat;        /* their bytes, back to back      */
    Label   *fn;  size_t nfn,  cfn;         /* .func names; addr after pass 1 */
    Label   *ex;  size_t nex,  cex;         /* .export names, likewise */
} Asm;

static int aerr(Asm *s, const char *fmt, ...)
{
    va_list ap;
    if (s->err && s->errsz) {
        int k = snprintf(s->err, s->errsz, "line %d: ", s->line);
        if (k < 0) k = 0;
        if ((size_t)k < s->errsz) {
            va_start(ap, fmt);
            vsnprintf(s->err + k, s->errsz - (size_t)k, fmt, ap);
            va_end(ap);
        }
    }
    return 1;
}

static int push_code(Asm *s, uint32_t w)
{
    if (s->ncode == s->ccode) {
        size_t nc = s->ccode ? s->ccode * 2 : 256;
        uint32_t *p = realloc(s->code, nc * sizeof *p);
        if (!p) return aerr(s, "out of memory");
        s->code = p; s->ccode = nc;
    }
    s->code[s->ncode++] = w;
    return 0;
}

/* Interning dedupes, so repeating a literal costs no pool slot. */
static int intern_const(Asm *s, int64_t v, uint32_t *out)
{
    for (size_t i = 0; i < s->ncst; i++)
        if (s->cst[i] == v) { *out = (uint32_t)i; return 0; }
    if (s->ncst == s->ccst) {
        size_t nc = s->ccst ? s->ccst * 2 : 64;
        int64_t *p = realloc(s->cst, nc * sizeof *p);
        if (!p) return aerr(s, "out of memory");
        s->cst = p; s->ccst = nc;
    }
    if (s->ncst >= TRINE_MAX_CONSTS)
        return aerr(s, "constant pool exceeds %u entries", TRINE_MAX_CONSTS);
    s->cst[s->ncst] = v;
    *out = (uint32_t)s->ncst++;
    return 0;
}

/* a name is at most MAX_LABEL bytes, and a longer one is an error where it
 * is defined or named. Until then it was kept as its first 63 bytes, and whole names were compared with kept ones:
 * `.entry` of an undefined long name started the run at another label, and two long exports made an image the
 * loader refuses. */
static int long_name(Asm *s, const char *name)
{
#ifndef ASMREF_CTL_NAMECUT
    if (strlen(name) > MAX_LABEL) return aerr(s, "name longer than %d bytes", MAX_LABEL);
#else
    (void)s; (void)name;
#endif
    return 0;
}

static int add_label(Asm *s, const char *name, uint32_t addr)
{
    if (long_name(s, name)) return 1;
    for (size_t i = 0; i < s->nlab; i++)
        if (strcmp(s->lab[i].name, name) == 0)
            return aerr(s, "duplicate label '%s'", name);
    if (s->nlab == s->clab) {
        size_t nc = s->clab ? s->clab * 2 : 64;
        Label *p = realloc(s->lab, nc * sizeof *p);
        if (!p) return aerr(s, "out of memory");
        s->lab = p; s->clab = nc;
    }
    snprintf(s->lab[s->nlab].name, sizeof s->lab[0].name, "%s", name);
    s->lab[s->nlab].addr = addr;
    s->nlab++;
    if (getenv("ASMREF_LABELS")) fprintf(stderr, "%u %s\n", addr, name);
    return 0;
}

static int find_label(Asm *s, const char *name, uint32_t *out)
{
    for (size_t i = 0; i < s->nlab; i++)
        if (strcmp(s->lab[i].name, name) == 0) { *out = s->lab[i].addr; return 0; }
    return 1;
}

/* ---- lexing ------------------------------------------------------------ */

static char *trim(char *p)
{
    while (*p && isspace((unsigned char)*p)) p++;
    char *e = p + strlen(p);
    while (e > p && isspace((unsigned char)e[-1])) *--e = 0;
    return p;
}

static int is_ident_start(int c) { return isalpha(c) || c == '_' || c == '.'; }
static int is_ident(int c) { return isalnum(c) || c == '_' || c == '.'; }

/* splits "a, b, c" into up to `max` trimmed pieces; returns the count */
static int split_ops(char *rest, char **ops, int max, Asm *s)
{
    int n = 0;
    rest = trim(rest);
    if (!*rest) return 0;
    char *p = rest;
    while (*p) {
        if (n == max) { aerr(s, "too many operands"); return -1; }
        ops[n++] = p;
        char *comma = strchr(p, ',');
        if (!comma) break;
        *comma = 0;
        p = comma + 1;
    }
    for (int i = 0; i < n; i++) {
        ops[i] = trim(ops[i]);
        if (!*ops[i]) { aerr(s, "empty operand %d", i + 1); return -1; }
    }
    return n;
}

static int parse_reg(Asm *s, const char *t, unsigned *out)
{
    if ((t[0] != 'r' && t[0] != 'R') || !isdigit((unsigned char)t[1]))
        return aerr(s, "expected a register, got '%s'", t);
    char *end;
    long v = strtol(t + 1, &end, 10);
    if (*end) return aerr(s, "malformed register '%s'", t);
    if (v < 0 || v >= TRINE_NREG)
        return aerr(s, "register r%ld outside r0..r%d", v, TRINE_NREG - 1);
    *out = (unsigned)v;
    return 0;
}

static int parse_int(Asm *s, const char *t, int64_t *out)
{
    errno = 0;
    char *end;
    long long v = strtoll(t, &end, 0);
    if (end == t || *end) return aerr(s, "expected an integer, got '%s'", t);
    if (errno == ERANGE) {
        /* Decimal stays signed. The conversion is arithmetic, not a cast, so it is defined rather than
         * implementation-defined. */
        const char *h = t + (*t == '+');
        if (h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) {
            errno = 0;
            unsigned long long u = strtoull(h, &end, 16);
            if (!errno && !*end) {
                *out = u > (unsigned long long)INT64_MAX ? -(int64_t)(~u) - 1 : (int64_t)u;
                return 0;
            }
        }
        return aerr(s, "integer '%s' does not fit in 64 bits", t);
    }
    *out = (int64_t)v;
    return 0;
}

/* signed range check — an out-of-range immediate is an error, not a truncation */
static int fit_signed(Asm *s, int64_t v, int bits, const char *what)
{
    int64_t lo = -((int64_t)1 << (bits - 1));
    int64_t hi =  ((int64_t)1 << (bits - 1)) - 1;
    if (v < lo || v > hi)
        return aerr(s, "%s %lld outside %d-bit signed range [%lld,%lld] "
                       "(use ldc for wide constants)",
                    what, (long long)v, bits, (long long)lo, (long long)hi);
    return 0;
}

/* a branch operand is either a label or a literal word index */
static int parse_target(Asm *s, const char *t, uint32_t *out)
{
    if (is_ident_start((unsigned char)t[0])) {
        if (find_label(s, t, out)) return aerr(s, "unknown label '%s'", t);
        return 0;
    }
    int64_t v;
    if (parse_int(s, t, &v)) return 1;
    if (v < 0 || v >= (int64_t)TRINE_MAX_CODE)
        return aerr(s, "target %lld outside [0,%u)", (long long)v,
                    TRINE_MAX_CODE);
    *out = (uint32_t)v;
    return 0;
}

/* a target is encoded relative to the branch's own word (the one
 * about to be emitted), so code can outgrow 18 bits. A branch reaches 131,071
 * words either way; farther goes through the function table. */
static int rel_target(Asm *s, uint32_t *t)
{
    int64_t d = (int64_t)*t - (int64_t)s->ncode;
    if (d < -131072 || d > 131071)
        return aerr(s, "target %u is %lld words away; a branch reaches 131,071 (use callx)",
                    *t, (long long)d);
    *t = (uint32_t)d & 0x3FFFFu;
    return 0;
}

static int lookup_op(const char *m, uint8_t *op)
{
    for (int i = 0; i < 256; i++)
        if (trine_ops[i].name && strcmp(trine_ops[i].name, m) == 0) {
            *op = (uint8_t)i; return 0;
        }
    return 1;
}

/* ---- data items and the function table ---- */

static int find_item(Asm *s, const char *name, uint32_t *out)
{
    for (size_t i = 0; i < s->ndit; i++)
        if (strcmp(s->dit[i].name, name) == 0) { *out = (uint32_t)i; return 0; }
    return 1;
}

static int find_func(Asm *s, const char *name, uint32_t *out)
{
    for (size_t i = 0; i < s->nfn; i++)
        if (strcmp(s->fn[i].name, name) == 0) { *out = (uint32_t)i; return 0; }
    return 1;
}

/* Appends to the CURRENT item; the size cap is the object cap, because each
 * item becomes one object. */
static int push_bytes(Asm *s, const uint8_t *b, size_t n)
{
    if (!s->ndit) return aerr(s, "data before any .data item");
    DItem *it = &s->dit[s->ndit - 1];
    if ((size_t)it->size + n > TRINE_MAX_OBJ)
        return aerr(s, "data item '%s' exceeds %u bytes", it->name, TRINE_MAX_OBJ);
    if (s->ndat + n > s->cdat) {
        size_t nc = s->cdat ? s->cdat : 256;
        while (nc < s->ndat + n) nc *= 2;
        uint8_t *p = realloc(s->dat, nc);
        if (!p) return aerr(s, "out of memory");
        s->dat = p; s->cdat = nc;
    }
    if (b) memcpy(s->dat + s->ndat, b, n); else memset(s->dat + s->ndat, 0, n);
    s->ndat += n; it->size += (uint32_t)n;
    return 0;
}

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = tolower(c);
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

/* A string literal: "...", escapes \n \t \r \0 \\ \" \xNN, nothing else. */
static int ascii_literal(Asm *s, const char *t)
{
    if (*t != '"') return aerr(s, ".ascii takes one \"string\"");
    uint8_t buf[MAX_LINE]; size_t n = 0;
    for (t++; *t && *t != '"'; t++) {
        int c = (unsigned char)*t;
        if (c == '\\') {
            t++;
            switch (*t) {
            case 'n': c = '\n'; break;   case 't': c = '\t'; break;
            case 'r': c = '\r'; break;   case '0': c = 0;    break;
            case '\\': c = '\\'; break;  case '"': c = '"';  break;
            case 'x': {
                int h = t[1] ? hexv((unsigned char)t[1]) : -1;
                int l = (h >= 0 && t[2]) ? hexv((unsigned char)t[2]) : -1;
                if (h < 0 || l < 0) return aerr(s, "\\x needs two hex digits");
                c = h * 16 + l; t += 2; break;
            }
            default: return aerr(s, "unknown escape '\\%c'", *t ? *t : '?');
            }
        }
        buf[n++] = (uint8_t)c;
    }
    if (*t != '"') return aerr(s, "unterminated string");
    for (t++; *t; t++)
        if (!isspace((unsigned char)*t)) return aerr(s, "text after the string");
    if (n == 0) return aerr(s, "empty string");
    return push_bytes(s, buf, n);
}

/* .byte / .i16 / .i32 / .i64: each value range-checked, stored little-endian.
 * The range admits signed and unsigned spellings of the same bits. */
static int data_values(Asm *s, char *rest, unsigned width)
{
    char *ops[64];
    int n = split_ops(rest, ops, 64, s);
    if (n < 0) return 1;
    if (n == 0) return aerr(s, "no values");
    for (int i = 0; i < n; i++) {
        int64_t v;
        if (parse_int(s, ops[i], &v)) return 1;
        if (width < 8) {
            int64_t lo = -((int64_t)1 << (8 * width - 1));
            int64_t hi = ((int64_t)1 << (8 * width)) - 1;
            if (v < lo || v > hi)
                return aerr(s, "%lld does not fit %u byte%s", (long long)v, width,
                            width == 1 ? "" : "s");
        }
        uint8_t b[8];
        for (unsigned k = 0; k < width; k++) b[k] = (uint8_t)((uint64_t)v >> (8 * k));
        if (push_bytes(s, b, width)) return 1;
    }
    return 0;
}

/* A comment starts at the first ';' that is not inside a string. */
static void strip_comment(char *p)
{
    int in_str = 0;
    for (; *p; p++) {
        if (in_str && *p == '\\' && p[1]) { p++; continue; }
        if (*p == '"') in_str = !in_str;
        else if (*p == ';' && !in_str) { *p = 0; return; }
    }
}

/* ---- the two passes ---------------------------------------------------- */

/* Handles one logical line. In pass 1 only addresses/labels matter; in pass 2
 * words are emitted. Sharing the parser between passes is deliberate: two
 * parsers is two grammars, and they drift. */
static int do_line(Asm *s, char *line, int pass, uint32_t *addr)
{
    char *p = trim(line);
    strip_comment(p);            /* a ';' inside a string is text */
    p = trim(p);
    if (!*p) return 0;

    /* label? (a ':' inside a string is text, too) */
    char *colon = strchr(p, ':');
    char *quote = strchr(p, '"');
    if (colon && (!quote || colon < quote)) {
        *colon = 0;
        char *name = trim(p);
        if (!*name || !is_ident_start((unsigned char)name[0]))
            return aerr(s, "malformed label");
        for (char *q = name; *q; q++)
            if (!is_ident((unsigned char)*q))
                return aerr(s, "illegal character in label '%s'", name);
        if (pass == 1 && add_label(s, name, *addr)) return 1;
        p = trim(colon + 1);
        if (!*p) return 0;
    }

    /* mnemonic */
    char *sp = p;
    while (*sp && !isspace((unsigned char)*sp)) sp++;
    char saved = *sp; *sp = 0;
    char mnem[32];
    snprintf(mnem, sizeof mnem, "%s", p);
    *sp = saved;
    char *rest = sp;

    /* directives */
    if (mnem[0] == '.') {
        if (strcmp(mnem, ".mem") == 0) {
            char *ops2[2]; int n2 = split_ops(rest, ops2, 2, s);
            if (n2 < 0) return 1;
            if (n2 != 1) return aerr(s, ".mem takes one size in bytes");
            int64_t v2;
            if (parse_int(s, ops2[0], &v2)) return 1;
            if (v2 < 64 || v2 > (int64_t)TRINE_MAX_MEM || (v2 & 7))
                return aerr(s, ".mem %lld must be a multiple of 8 in [64,%u]",
                            (long long)v2, TRINE_MAX_MEM);
            if (pass == 1) s->n_mem = (uint32_t)v2;
            return 0;
        }
        if (strcmp(mnem, ".entry") == 0) {
            char *ops[2]; int n = split_ops(rest, ops, 2, s);
            if (n < 0) return 1;
            if (n != 1) return aerr(s, ".entry takes one label");
            if (pass == 1) {
                if (long_name(s, ops[0])) return 1;
                snprintf(s->entry_name, sizeof s->entry_name, "%s", ops[0]);
                s->have_entry = 1;
            }
            return 0;
        }
        /* ---- data and the function table, collected in pass 1 ---- */
        if (strcmp(mnem, ".data") == 0) {
            char *ops[2]; int n = split_ops(rest, ops, 2, s);
            if (n < 0) return 1;
            if (n != 1) return aerr(s, ".data takes one name");
            if (!is_ident_start((unsigned char)ops[0][0])) return aerr(s, "malformed data name");
            for (char *q = ops[0]; *q; q++)
                if (!is_ident((unsigned char)*q)) return aerr(s, "illegal character in data name '%s'", ops[0]);
            if (pass != 1) return 0;
            if (long_name(s, ops[0])) return 1;
            uint32_t dummy;
            if (!find_item(s, ops[0], &dummy)) return aerr(s, "duplicate data item '%s'", ops[0]);
            if (s->ndit && s->dit[s->ndit - 1].size == 0)
                return aerr(s, "data item '%s' is empty", s->dit[s->ndit - 1].name);
            if (s->ndit == s->cdit) {
                size_t nc = s->cdit ? s->cdit * 2 : 16;
                DItem *q = realloc(s->dit, nc * sizeof *q);
                if (!q) return aerr(s, "out of memory");
                s->dit = q; s->cdit = nc;
            }
            if (s->ndit >= TRINE_MAX_CONSTS) return aerr(s, "more than %u data items", TRINE_MAX_CONSTS);
            snprintf(s->dit[s->ndit].name, sizeof s->dit[0].name, "%s", ops[0]);
            s->dit[s->ndit].off = (uint32_t)s->ndat; s->dit[s->ndit].size = 0;
            s->ndit++;
            return 0;
        }
        if (strcmp(mnem, ".ascii") == 0) return pass == 1 ? ascii_literal(s, trim(rest)) : 0;
        if (strcmp(mnem, ".byte") == 0)  return pass == 1 ? data_values(s, rest, 1) : 0;
        if (strcmp(mnem, ".i16") == 0)   return pass == 1 ? data_values(s, rest, 2) : 0;
        if (strcmp(mnem, ".i32") == 0)   return pass == 1 ? data_values(s, rest, 4) : 0;
        if (strcmp(mnem, ".i64") == 0)   return pass == 1 ? data_values(s, rest, 8) : 0;
        if (strcmp(mnem, ".zero") == 0) {
            char *ops[2]; int n = split_ops(rest, ops, 2, s);
            if (n < 0) return 1;
            if (n != 1) return aerr(s, ".zero takes one size");
            int64_t v; if (parse_int(s, ops[0], &v)) return 1;
            if (v < 1 || v > (int64_t)TRINE_MAX_OBJ) return aerr(s, ".zero %lld outside 1..%u", (long long)v, TRINE_MAX_OBJ);
            return pass == 1 ? push_bytes(s, NULL, (size_t)v) : 0;
        }
        if (strcmp(mnem, ".func") == 0) {
            char *ops[2]; int n = split_ops(rest, ops, 2, s);
            if (n < 0) return 1;
            if (n != 1) return aerr(s, ".func takes one label");
            if (pass != 1) return 0;
            if (long_name(s, ops[0])) return 1;
            uint32_t dummy;
            if (!find_func(s, ops[0], &dummy)) return aerr(s, "duplicate .func '%s'", ops[0]);
            if (s->nfn == s->cfn) {
                size_t nc = s->cfn ? s->cfn * 2 : 16;
                Label *q = realloc(s->fn, nc * sizeof *q);
                if (!q) return aerr(s, "out of memory");
                s->fn = q; s->cfn = nc;
            }
            snprintf(s->fn[s->nfn].name, sizeof s->fn[0].name, "%s", ops[0]);
            s->fn[s->nfn].addr = 0; s->nfn++;
            return 0;
        }
        /* a name a host can call (an EXPORTS section, IMAGE.md §7) */
        if (strcmp(mnem, ".export") == 0) {
            char *ops[2]; int n = split_ops(rest, ops, 2, s);
            if (n < 0) return 1;
            if (n != 1) return aerr(s, ".export takes one label");
            if (pass != 1) return 0;
            if (long_name(s, ops[0])) return 1;
            for (size_t i = 0; i < s->nex; i++)
                if (strcmp(s->ex[i].name, ops[0]) == 0) return aerr(s, "duplicate .export '%s'", ops[0]);
            if (s->nex == s->cex) {
                size_t nc = s->cex ? s->cex * 2 : 16;
                Label *q = realloc(s->ex, nc * sizeof *q);
                if (!q) return aerr(s, "out of memory");
                s->ex = q; s->cex = nc;
            }
            snprintf(s->ex[s->nex].name, sizeof s->ex[0].name, "%s", ops[0]);
            s->ex[s->nex].addr = 0; s->nex++;
            return 0;
        }
        return aerr(s, "unknown directive '%s'", mnem);
    }

    for (char *q = mnem; *q; q++) *q = (char)tolower((unsigned char)*q);
    uint8_t op;
    if (lookup_op(mnem, &op)) return aerr(s, "unknown instruction '%s'", mnem);
    uint8_t form = trine_ops[op].form;

    char *ops[4];
    int n = split_ops(rest, ops, 4, s);
    if (n < 0) return 1;

    if (pass == 1) { (*addr)++; return 0; }

    unsigned a = 0, b = 0, c = 0;
    uint32_t w = 0, t = 0, k = 0;
    int64_t v = 0;

    switch (form) {
    case F_NONE:
        if (n != 0) return aerr(s, "%s takes no operands", mnem);
        w = (uint32_t)op; break;
    case F_R:
        if (n != 1) return aerr(s, "%s takes 1 operand", mnem);
        if (parse_reg(s, ops[0], &a)) return 1;
        w = t_enc_rrr(op, a, 0, 0, 0); break;
    case F_RR:
        if (n != 2) return aerr(s, "%s takes 2 operands", mnem);
        if (parse_reg(s, ops[0], &a) || parse_reg(s, ops[1], &b)) return 1;
        if (op == OP_SAVE && a > b)
            return aerr(s, "save r%u, r%u: the first register must not be above "
                           "the second", a, b);
        w = t_enc_rrr(op, a, b, 0, 0); break;
    case F_RRR:
        if (n != 3) return aerr(s, "%s takes 3 operands", mnem);
        if (parse_reg(s, ops[0], &a) || parse_reg(s, ops[1], &b)
            || parse_reg(s, ops[2], &c)) return 1;
        if (op == OP_COPY && (a > 62 || b > 62))
            return aerr(s, "copy r%u, r%u, r%u: the first two registers name pairs (a reference and "
                           "its offset), so neither may be r63", a, b, c);
        if (((op >= OP_VSUM64 && op <= OP_VMAXF) || op == OP_VMIN32 || op == OP_VMAX32) && b > 62)
            return aerr(s, "%s r%u, r%u, r%u: the second register names a pair (a reference and "
                           "its offset), so it may not be r63", mnem, a, b, c);
        if (op == OP_VMAP64 && (a > 62 || b > 62 || c > 61))
            return aerr(s, "%s r%u, r%u, r%u: the first two registers name pairs (a reference and its offset) and "
                           "the third a triple (the count, the operation and its operand), so the first two may not "
                           "be r63 and the third not r62 or r63", mnem, a, b, c);
        if (op == OP_VDOT2N && (a > 60 || b > 60 || c > 60))
            return aerr(s, "%s r%u, r%u, r%u: the first two registers name pairs (a reference and its offset) and "
                           "the third four (y's reference, its offset, a row's elements and the rows); none may be "
                           "past r60", mnem, a, b, c);
        if (op == OP_VGROUP && (a > 60 || b > 60 || c > 60))
            return aerr(s, "%s r%u, r%u, r%u: each of the three registers names four (the table, its offset, its slots "
                           "and the groups; the keys and the values, a reference and an offset each; the count, the "
                           "operation, the least key and the first row), so none may be past r60", mnem, a, b, c);
        if ((op == OP_VZIP64 || op == OP_VI2F32) && (a > 62 || b > 62 || c > 62))
            return aerr(s, "%s r%u, r%u, r%u: the three registers name pairs (two references and their offsets, "
                           "then the count and the operation), so none may be r63", mnem, a, b, c);
        if ((op == OP_VSEL64 || op == OP_VSELF || op == OP_VSEL32)
            && (a > 62 || b > 62 || c > 61))
            return aerr(s, "%s r%u, r%u, r%u: the first two registers name pairs (a reference and its offset) and "
                           "the third a triple (the count and two bounds), so the first two may not be r63 and the "
                           "third not r62 or r63", mnem, a, b, c);
        if (op >= OP_VDOT && op <= OP_VDOT2X && (b > 62 || c > 62 || (op >= OP_VDOT2 && a > 62)))
            return aerr(s, "%s r%u, r%u, r%u: the second and third registers name pairs (a reference and its "
                           "offset) and vdot2 writes the first and the next, so none of them may be r63",
                        mnem, a, b, c);
        w = t_enc_rrr(op, a, b, c, 0); break;
    case F_RI:
        if (n != 2) return aerr(s, "%s takes 2 operands", mnem);
        if (parse_reg(s, ops[0], &a)) return 1;
        if (ops[1][0] == '@') {                  /* a function index */
            if (find_func(s, ops[1] + 1, &k)) return aerr(s, "'%s' is not a .func", ops[1] + 1);
            v = k;
        } else if (parse_int(s, ops[1], &v)) return 1;
        if (fit_signed(s, v, 18, "immediate")) return 1;
        w = t_enc_ri(op, a, (uint32_t)(v & 0x3FFFF)); break;
    case F_RRI:
        if (n != 3) return aerr(s, "%s takes 3 operands", mnem);
        if (parse_reg(s, ops[0], &a) || parse_reg(s, ops[1], &b)
            || parse_int(s, ops[2], &v)) return 1;
        if (fit_signed(s, v, 12, "immediate")) return 1;
        w = t_enc_rri(op, a, b, (uint32_t)(v & 0xFFF)); break;
    case F_MEM:
        if (n != 3) return aerr(s, "%s takes 3 operands", mnem);
        if (parse_reg(s, ops[0], &a) || parse_reg(s, ops[1], &b)
            || parse_int(s, ops[2], &v)) return 1;
        if (v < 0 || v > 4095)
            return aerr(s, "memory offset %lld outside 12-bit unsigned range "
                           "[0,4095] (an offset before a span can never be "
                           "valid)", (long long)v);
        w = t_enc_rri(op, a, b, (uint32_t)v); break;
    case F_TARGET:
        if (n != 1) return aerr(s, "%s takes 1 operand", mnem);
        if (parse_target(s, ops[0], &t) || rel_target(s, &t)) return 1;
        w = t_enc_ri(op, 0, t); break;
    case F_RTARGET:
        if (n != 2) return aerr(s, "%s takes 2 operands", mnem);
        if (parse_reg(s, ops[0], &a) || parse_target(s, ops[1], &t) || rel_target(s, &t)) return 1;
        w = t_enc_ri(op, a, t); break;
    case F_CONST:
        if (n != 2) return aerr(s, "%s takes 2 operands", mnem);
        if (parse_reg(s, ops[0], &a) || parse_int(s, ops[1], &v)) return 1;
        if (intern_const(s, v, &k)) return 1;
        w = t_enc_ri(op, a, k); break;
    case F_DATA: {                               /* ldd rA, item */
        if (n != 2) return aerr(s, "%s takes 2 operands", mnem);
        if (parse_reg(s, ops[0], &a)) return 1;
        if (is_ident_start((unsigned char)ops[1][0])) {
            if (find_item(s, ops[1], &k)) return aerr(s, "unknown data item '%s'", ops[1]);
        } else {
            if (parse_int(s, ops[1], &v)) return 1;
            if (v < 0 || (uint64_t)v >= s->ndit) return aerr(s, "data index %lld outside %zu items", (long long)v, s->ndit);
            k = (uint32_t)v;
        }
        w = t_enc_ri(op, a, k); break;
    }
    case F_IMM:
        if (n != 1) return aerr(s, "%s takes 1 operand", mnem);
        if (parse_int(s, ops[0], &v)) return 1;
        if (v < 0 || v > 0x3FFFF)
            return aerr(s, "code %lld outside [0,%d]", (long long)v, 0x3FFFF);
        w = t_enc_ri(op, 0, (uint32_t)v); break;
    default:
        return aerr(s, "instruction '%s' has no assembler form", mnem);
    }
    return push_code(s, w);
}

static int run_pass(Asm *s, const char *src, size_t srclen, int pass)
{
    uint32_t addr = 0;
    s->line = 0;
    size_t i = 0;
    char buf[MAX_LINE];
    while (i <= srclen) {
        size_t j = i;
        while (j < srclen && src[j] != '\n') j++;
        size_t len = j - i;
        s->line++;
        if (len >= sizeof buf) {
            return aerr(s, "line longer than %d characters", MAX_LINE - 1);
        }
#ifndef ASMREF_CTL_NUL
        if (memchr(src + i, 0, len)) return aerr(s, "NUL byte in the source");
#endif
        memcpy(buf, src + i, len);
        buf[len] = 0;
        /* tolerate CRLF */
        if (len && buf[len - 1] == '\r') buf[len - 1] = 0;
        if (do_line(s, buf, pass, &addr)) return 1;
        if (j >= srclen) break;
        i = j + 1;
    }
    return 0;
}

static void wr32(uint8_t *p, uint32_t v)
{ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void wr16(uint8_t *p, uint16_t v)
{ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void wr64(uint8_t *p, int64_t sv)
{ uint64_t v = (uint64_t)sv; for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8*i)); }

int trine_assemble_ref(const char *src, size_t srclen,
                   uint8_t **out_bytes, size_t *out_len,
                   char *err, size_t errsz)
{
    Asm s;
    memset(&s, 0, sizeof s);
    s.err = err; s.errsz = errsz;
    s.n_mem = 65536u;      /* default; .mem overrides */
    if (err && errsz) err[0] = 0;

    if (run_pass(&s, src, srclen, 1)) goto bad;
    s.line = 0;
    if (s.ndit && s.dit[s.ndit - 1].size == 0) {
        aerr(&s, "data item '%s' is empty", s.dit[s.ndit - 1].name); goto bad;
    }
    for (size_t i = 0; i < s.nfn; i++)
        if (find_label(&s, s.fn[i].name, &s.fn[i].addr)) {
            aerr(&s, ".func '%s' is not a label", s.fn[i].name); goto bad;
        }
    for (size_t i = 0; i < s.nex; i++)
        if (find_label(&s, s.ex[i].name, &s.ex[i].addr)) {
            aerr(&s, ".export '%s' is not a label", s.ex[i].name); goto bad;
        }
    if (s.ncode == 0 && s.clab == 0) { /* nothing at all */ }
    if (run_pass(&s, src, srclen, 2)) goto bad;

    s.line = 0;
    if (s.ncode == 0) { aerr(&s, "no instructions"); goto bad; }
    if (s.ncode > TRINE_MAX_CODE) {
        aerr(&s, "code %zu words exceeds %u", s.ncode, TRINE_MAX_CODE);
        goto bad;
    }

    uint32_t entry = 0;
    if (s.have_entry && find_label(&s, s.entry_name, &entry)) {
        aerr(&s, "entry label '%s' not found", s.entry_name); goto bad;
    }

    /* sections follow the data, declared in the header (flag 1, and
     * their bytes in word 36) so the image's size stays exact. */
    size_t nsec = 0;
    if (s.nex) {
        nsec = 8 + 4;
        for (size_t i = 0; i < s.nex; i++) nsec += 8 + strlen(s.ex[i].name);
    }
    size_t nb = TRINE_HDR_BYTES + s.ncode * 4 + s.ncst * 8 + s.nfn * 4 + s.ndit * 4 + s.ndat + nsec;
    uint8_t *out = malloc(nb);
    if (!out) { aerr(&s, "out of memory"); goto bad; }
    wr32(out + 0, TRINE_MAGIC);
    wr16(out + 4, TRINE_IMAGE_VERSION);
    wr16(out + 6, nsec ? TRINE_IMG_SECTIONS : 0);
    wr32(out + 8,  (uint32_t)s.ncode);
    wr32(out + 12, (uint32_t)s.ncst);
    wr32(out + 16, (uint32_t)s.ndat);              /* v3 */
    wr32(out + 20, entry);
    wr32(out + 24, s.n_mem);
    wr32(out + 28, (uint32_t)s.ndit);
    wr32(out + 32, (uint32_t)s.nfn);
    wr32(out + 36, (uint32_t)nsec);
    for (size_t i = 0; i < s.ncode; i++)
        wr32(out + TRINE_HDR_BYTES + i * 4, s.code[i]);
    for (size_t i = 0; i < s.ncst; i++)
        wr64(out + TRINE_HDR_BYTES + s.ncode * 4 + i * 8, s.cst[i]);
    {   /* function table, item sizes, item bytes */
        uint8_t *q = out + TRINE_HDR_BYTES + s.ncode * 4 + s.ncst * 8;
        for (size_t i = 0; i < s.nfn; i++)  { wr32(q, s.fn[i].addr); q += 4; }
        for (size_t i = 0; i < s.ndit; i++) { wr32(q, s.dit[i].size); q += 4; }
        if (s.ndat) memcpy(q, s.dat, s.ndat);
        q += s.ndat;
        if (nsec) {                                 /* EXPORTS */
            wr32(q, TRINE_SEC_EXPORTS); wr32(q + 4, (uint32_t)(nsec - 8));
            wr32(q + 8, (uint32_t)s.nex); q += 12;
            for (size_t i = 0; i < s.nex; i++) {
                size_t len = strlen(s.ex[i].name);
                wr32(q, s.ex[i].addr); wr32(q + 4, (uint32_t)len);
                memcpy(q + 8, s.ex[i].name, len); q += 8 + len;
            }
        }
    }

    *out_bytes = out; *out_len = nb;
    free(s.lab); free(s.cst); free(s.code); free(s.dit); free(s.dat); free(s.fn); free(s.ex);
    return 0;
bad:
    free(s.lab); free(s.cst); free(s.code); free(s.dit); free(s.dat); free(s.fn); free(s.ex);
    return 1;
}

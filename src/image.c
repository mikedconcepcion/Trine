/* Loader and validator.
 *
 * The loader takes a byte buffer rather than a path so that hostile images can
 * be constructed in memory by tests/test_loader.c. A validator that is
 * awkward to attack does not get attacked. */
#include "trine_int.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd16(const uint8_t *p)
{ return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8)); }

static int64_t rd64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return (int64_t)v;      /* defined: uint64 -> int64 is impl-defined only
                             * for out-of-range, and we want the bit pattern;
                             * two's complement is guaranteed since C23 and
                             * assumed by the ISA. */
}

static int fail(char *err, size_t errsz, const char *fmt, ...)
{
    va_list ap;
    if (err && errsz) {
        va_start(ap, fmt);
        vsnprintf(err, errsz, fmt, ap);
        va_end(ap);
    }
    return 1;
}

/* ---- sections after the data (IMAGE.md §7) ---- */

static int cmp_name(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* EXPORTS: u32 count, then per name u32 word, u32 length, the bytes. Every word
 * is in the code; every name is 1..255 printable ASCII bytes, and unique. */
static int load_exports(TrineImage *img, const uint8_t *p, uint32_t len, char *err, size_t errsz)
{
    if (len < 4) return fail(err, errsz, "EXPORTS: bad count");
    uint32_t count = rd32(p), at = 4;
    if (count == 0 || (uint64_t)count * 9u > (uint64_t)len - 4u)
        return fail(err, errsz, "EXPORTS: bad count");
    img->ex_pc = malloc((size_t)count * 4);
    img->ex_off = malloc((size_t)count * 4);
    img->ex_names = malloc(len);              /* names + NULs < len - 4 - 4 * count */
    if (!img->ex_pc || !img->ex_off || !img->ex_names) return fail(err, errsz, "out of memory");
    size_t used = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (len - at < 8) return fail(err, errsz, "EXPORTS: name %u is %u bytes", i, len - at);
        uint32_t pc = rd32(p + at), nl = rd32(p + at + 4);
        at += 8;
        if (nl == 0 || nl > 255 || nl > len - at)
            return fail(err, errsz, "EXPORTS: name %u is %u bytes", i, nl);
        for (uint32_t j = 0; j < nl; j++)
            if (p[at + j] < 0x21 || p[at + j] > 0x7E)
                return fail(err, errsz, "EXPORTS: name %u has byte %02x", i, p[at + j]);
        if (pc >= img->n_code)
            return fail(err, errsz, "EXPORTS: name %u outside code", i);
        memcpy(img->ex_names + used, p + at, nl);
        img->ex_names[used + nl] = 0;
        img->ex_off[i] = (uint32_t)used; img->ex_pc[i] = pc;
        used += nl + 1; at += nl;
    }
    if (at != len) return fail(err, errsz, "EXPORTS: %u bytes left over", len - at);
    img->n_exports = count;
    const char **v = malloc((size_t)count * sizeof *v);   /* unique: sort, compare neighbours */
    if (!v) return fail(err, errsz, "out of memory");
    for (uint32_t i = 0; i < count; i++) v[i] = img->ex_names + img->ex_off[i];
    qsort(v, count, sizeof *v, cmp_name);
    for (uint32_t i = 1; i < count; i++)
        if (strcmp(v[i - 1], v[i]) == 0) {
            int rc = fail(err, errsz, "EXPORTS: '%s' is named twice", v[i]);
            free(v); return rc;
        }
    free(v);
    return 0;
}

/* The sections fill exactly n bytes. An unknown type is skipped unless bit 31
 * marks it required; then the image is one this engine cannot run. */
static int load_sections(TrineImage *img, const uint8_t *p, uint32_t n, char *err, size_t errsz)
{
    int exports = 0;
    for (uint32_t at = 0; at < n; ) {
        if (n - at < 8) return fail(err, errsz, "section header truncated");
        uint32_t type = rd32(p + at), len = rd32(p + at + 4);
        at += 8;
        if (len > n - at)
            return fail(err, errsz, "section %08x: %u bytes, %u remain", type, len, n - at);
        if (type == TRINE_SEC_EXPORTS) {
            if (exports++) return fail(err, errsz, "a second EXPORTS section");
            if (load_exports(img, p + at, len, err, errsz)) return 1;
        } else if (type & TRINE_SEC_REQUIRED) {
            return fail(err, errsz, "required section %08x unknown", type);
        }
        at += len;
    }
    return 0;
}

int trine_image_load_into(TrineImage *img, const uint8_t *bytes, size_t nbytes,
                          char *err, size_t errsz)
{
    memset(img, 0, sizeof *img);
    if (err && errsz) err[0] = 0;

    /* --- header presence and identity --- */
    if (nbytes < TRINE_HDR_BYTES)
        return fail(err, errsz, "truncated: %zu bytes, header needs %d",
                    nbytes, TRINE_HDR_BYTES);
    if (rd32(bytes) != TRINE_MAGIC)
        return fail(err, errsz, "bad magic %08x (want TRN0)", rd32(bytes));

    uint16_t version = rd16(bytes + 4);
    uint16_t flags   = rd16(bytes + 6);
    if (version != TRINE_IMAGE_VERSION)
        return fail(err, errsz, "version %u, this build speaks %d",
                    version, TRINE_IMAGE_VERSION);
    /* Unknown flag bits are REJECTED, not ignored: a future flag that changes semantics must not be silently
     * dropped by an old runtime. */
    if (flags & ~TRINE_IMG_SECTIONS)
        return fail(err, errsz, "unknown flag bits %04x", flags & ~TRINE_IMG_SECTIONS);

    uint32_t n_code   = rd32(bytes + 8);
    uint32_t n_consts = rd32(bytes + 12);
    uint32_t n_data   = rd32(bytes + 16);
    uint32_t entry    = rd32(bytes + 20);
    uint32_t n_mem    = rd32(bytes + 24);
    uint32_t n_items  = rd32(bytes + 28);
    uint32_t n_funcs  = rd32(bytes + 32);
    uint32_t rsvd     = rd32(bytes + 36);

    /* A reserved word that is not checked is not reserved. Under flag 1 it
     * holds the sections' bytes, so the size stays exact. */
    uint32_t n_sec = 0;
    if (flags & TRINE_IMG_SECTIONS) {
        if (rsvd < 8 || rsvd > TRINE_MAX_SECTION_BYTES)
            return fail(err, errsz, "sections: %u bytes, outside [8,%u]", rsvd, TRINE_MAX_SECTION_BYTES);
        n_sec = rsvd;
    } else if (rsvd != 0)
        return fail(err, errsz, "reserved header word is %08x, must be 0", rsvd);
    /* The memory the program needs. */
    if (n_mem < 64u || n_mem > TRINE_MAX_MEM)
        return fail(err, errsz, "memory %u outside [64,%u]", n_mem,
                    TRINE_MAX_MEM);
    if ((n_mem & 7u) != 0)
        return fail(err, errsz, "memory %u must be a multiple of 8", n_mem);

    /* --- section counts, bounded BEFORE any arithmetic uses them --- */
    if (n_code == 0)
        return fail(err, errsz, "empty code section");
    if (n_code > TRINE_MAX_CODE)
        return fail(err, errsz, "code %u words exceeds %u", n_code, TRINE_MAX_CODE);
    if (n_consts > TRINE_MAX_CONSTS)
        return fail(err, errsz, "consts %u exceeds %u", n_consts,
                    TRINE_MAX_CONSTS);
    /* both tables are indexed by 18-bit immediates or proved
     * entries, and the data cannot exceed the memory it must fit in. */
    if (n_items > TRINE_MAX_CONSTS)
        return fail(err, errsz, "data items %u exceed %u", n_items, TRINE_MAX_CONSTS);
    if (n_funcs > TRINE_MAX_CODE)
        return fail(err, errsz, "function table %u exceeds %u", n_funcs, TRINE_MAX_CODE);
    if (n_data > TRINE_MAX_MEM)
        return fail(err, errsz, "data %u bytes exceeds %u", n_data, TRINE_MAX_MEM);
    if ((n_items == 0) != (n_data == 0))
        return fail(err, errsz, "data: %u items but %u bytes", n_items, n_data);

    /* --- the declared size must EXACTLY match the bytes we were given ---
     * Not ">=": trailing bytes mean the file is not what its header says it
     * is, and silently ignoring them is how a smuggled payload rides along.
     * All three counts are already bounded above, so this cannot overflow. */
    uint64_t need = (uint64_t)TRINE_HDR_BYTES
                  + (uint64_t)n_code * 4u
                  + (uint64_t)n_consts * 8u
                  + (uint64_t)n_funcs * 4u
                  + (uint64_t)n_items * 4u
                  + (uint64_t)n_data
                  + (uint64_t)n_sec;
    if (need != (uint64_t)nbytes)
        return fail(err, errsz, "size mismatch: header declares %llu, got %zu",
                    (unsigned long long)need, nbytes);

    if (entry >= n_code)
        return fail(err, errsz, "entry %u outside code (%u words)",
                    entry, n_code);

    /* --- materialise --- */
    /* +1 word for the sentinel (makes the per-instruction pc bounds
     * check unnecessary, because sequential execution can only ever step ONE
     * word past the last instruction, and every branch target is proved
     * in-range below). */
    img->code = malloc(((size_t)n_code + 1) * sizeof(uint32_t));
    img->consts = n_consts ? malloc((size_t)n_consts * sizeof(int64_t)) : NULL;
    img->funcs  = n_funcs ? malloc((size_t)n_funcs * sizeof(uint32_t)) : NULL;
    img->isize  = n_items ? malloc((size_t)n_items * sizeof(uint32_t)) : NULL;
    img->data   = n_data  ? malloc((size_t)n_data) : NULL;
    if (!img->code || (n_consts && !img->consts) || (n_funcs && !img->funcs)
        || (n_items && (!img->isize || !img->data))) {
        trine_image_release(img);
        return fail(err, errsz, "out of memory");
    }
    const uint8_t *p = bytes + TRINE_HDR_BYTES;
    for (uint32_t i = 0; i < n_code; i++) img->code[i] = rd32(p + (size_t)i * 4);
    p += (size_t)n_code * 4;
    for (uint32_t i = 0; i < n_consts; i++)
        img->consts[i] = rd64(p + (size_t)i * 8);
    p += (size_t)n_consts * 8;
    for (uint32_t i = 0; i < n_funcs; i++) img->funcs[i] = rd32(p + (size_t)i * 4);
    p += (size_t)n_funcs * 4;
    for (uint32_t i = 0; i < n_items; i++) img->isize[i] = rd32(p + (size_t)i * 4);
    p += (size_t)n_items * 4;
    if (n_data) memcpy(img->data, p, n_data);
    const uint8_t *sec = p + n_data;                 /* n_sec bytes */

    img->code[n_code] = (uint32_t)OP_SENTINEL;
    img->n_code = n_code; img->n_consts = n_consts;
    img->n_data = n_data; img->n_items = n_items; img->n_funcs = n_funcs;
    img->entry = entry; img->n_mem = n_mem;

    /* ---- the function table and the data items ----
     * Every function-table entry is a valid word index, so callx/tailx need
     * only check the INDEX at run time. Every item is a legal object size,
     * the sizes account for every data byte, and all of them fit the pool
     * together, so placing them before the first instruction cannot fail. */
    for (uint32_t i = 0; i < n_funcs; i++)
        if (img->funcs[i] >= n_code) {
            uint32_t t = img->funcs[i]; trine_image_release(img);
            return fail(err, errsz, "function %u at word %u, outside code (%u words)",
                        i, t, n_code);
        }
    uint64_t sum = 0, pool = 0;
    for (uint32_t i = 0; i < n_items; i++) {
        uint32_t sz = img->isize[i];
        if (sz == 0 || sz > TRINE_MAX_OBJ) {
            trine_image_release(img);
            return fail(err, errsz, "data item %u is %u bytes, outside 1..%u",
                        i, sz, TRINE_MAX_OBJ);
        }
        sum  += sz;
        pool += TRINE_HDR_SZ + (uint64_t)((sz + TRINE_POOL_GRAN - 1u) / TRINE_POOL_GRAN)
                                * TRINE_POOL_GRAN;
    }
    if (sum != n_data) {
        trine_image_release(img);
        return fail(err, errsz, "data items total %llu bytes, header says %u",
                    (unsigned long long)sum, n_data);
    }
    if (pool > n_mem) {
        trine_image_release(img);
        return fail(err, errsz, "data needs %llu bytes of memory, image has %u",
                    (unsigned long long)pool, n_mem);
    }

    /* --- per-instruction proof ---
     * After this loop the interpreter may assume: every opcode is assigned,
     * every branch target is a valid word index, every constant index is in
     * range. Register fields need no check — 6 bits address exactly the 64
     * registers that exist. */
    for (uint32_t i = 0; i < n_code; i++) {
        uint32_t w  = img->code[i];
        uint8_t  op = T_OP(w);
        uint8_t  fm = trine_ops[op].form;

        if (fm == F_BAD) {
            trine_image_release(img);
            return fail(err, errsz, "word %u: unassigned opcode %02x", i, op);
        }
#ifndef TRINE_FLOAT
        /* Rejected AT LOAD, not trapped at run time. A program that uses
         * floats on an engine built without them is not a program that will
         * misbehave later -- it is one this engine cannot run, and saying so
         * before the first instruction executes is the only honest answer.
         * The alternative, trapping on first use, would let a program run for
         * a while and then fail somewhere unrelated to the cause. */
        if ((op >= OP_FADD && op <= OP_F2S) || (op >= OP_VDOT && op <= OP_VDOT2X) || op == OP_VGROUP
            || op == OP_VI2F32 || op == OP_VDOT2N) {
            trine_image_release(img);
            return fail(err, errsz,
                        "word %u: %s needs floating point, which this engine "
                        "was built without (build.sh float)",
                        i, trine_ops[op].name);
        }
#endif
        /* Bits the form does not use must be zero. Without this the spare
         * encoding space is spent the first time a program is allowed to put
         * junk there and something starts depending on it being ignored. */
        if ((w & ~trine_form_mask(fm)) != 0) {
            trine_image_release(img);
            return fail(err, errsz,
                        "word %u: %s has non-zero reserved bits (%08x)",
                        i, trine_ops[op].name, w & ~trine_form_mask(fm));
        }
        if (fm == F_TARGET || fm == F_RTARGET) {
            /* relative to this word, so code can outgrow 18 bits. */
            int64_t t = (int64_t)i + t_s18(w);
            if (t < 0 || t >= (int64_t)n_code) {
                trine_image_release(img);
                return fail(err, errsz,
                            "word %u: %s target %lld outside code (%u words)",
                            i, trine_ops[op].name, (long long)t, n_code);
            }
        }
        /* `save rA, rB` names a range, so it must not be empty. */
        if (op == OP_SAVE && T_A(w) > T_B(w)) {
            trine_image_release(img);
            return fail(err, errsz, "word %u: save r%u, r%u is an empty range",
                        i, T_A(w), T_B(w));
        }
        /* `copy rA, rB, rC` reads the pairs rA, rA+1 and rB, rB+1. */
        if (op == OP_COPY && (T_A(w) > 62 || T_B(w) > 62)) {
            trine_image_release(img);
            return fail(err, errsz, "word %u: copy r%u, r%u names a pair past r63",
                        i, T_A(w), T_B(w));
        }
        /* a span reduction reads the pair rB, rB+1. */
        if (((op >= OP_VSUM64 && op <= OP_VMAXF) || op == OP_VMIN32 || op == OP_VMAX32) && T_B(w) > 62) {
            trine_image_release(img);
            return fail(err, errsz, "word %u: %s r%u, r%u names a pair past r63",
                        i, trine_ops[op].name, T_A(w), T_B(w));
        }
        /* vmap names two pairs and a triple, vzip three pairs. */
        if ((op == OP_VMAP64 && (T_A(w) > 62 || T_B(w) > 62 || T_C(w) > 61)) ||
            ((op == OP_VZIP64 || op == OP_VI2F32) && (T_A(w) > 62 || T_B(w) > 62 || T_C(w) > 62))) {
            trine_image_release(img);
            return fail(err, errsz, "word %u: %s r%u, r%u, r%u names a pair or a triple past r63",
                        i, trine_ops[op].name, T_A(w), T_B(w), T_C(w));
        }
        /* vgroup names four registers from each of its operands. */
        if ((op == OP_VGROUP || op == OP_VDOT2N) && (T_A(w) > 60 || T_B(w) > 60 || T_C(w) > 60)) {
            trine_image_release(img);
            return fail(err, errsz, "word %u: %s r%u, r%u, r%u names four registers past r63",
                        i, trine_ops[op].name, T_A(w), T_B(w), T_C(w));
        }
        /* vsel names the pairs rA, rA+1 and rB, rB+1, and the triple rC, rC+1, rC+2. */
        if ((op == OP_VSEL64 || op == OP_VSELF || op == OP_VSEL32)
            && (T_A(w) > 62 || T_B(w) > 62 || T_C(w) > 61)) {
            trine_image_release(img);
            return fail(err, errsz, "word %u: %s r%u, r%u, r%u names a pair or a triple past r63",
                        i, trine_ops[op].name, T_A(w), T_B(w), T_C(w));
        }
        /* a dot product reads the pairs rB, rB+1 and rC, rC+1; vdot2 writes rA and rA+1. */
        if (op >= OP_VDOT && op <= OP_VDOT2X
            && (T_B(w) > 62 || T_C(w) > 62 || (op >= OP_VDOT2 && T_A(w) > 62))) {
            trine_image_release(img);
            return fail(err, errsz, "word %u: %s r%u, r%u, r%u names a pair past r63",
                        i, trine_ops[op].name, T_A(w), T_B(w), T_C(w));
        }
        if (fm == F_DATA && T_U18(w) >= n_items) {
            trine_image_release(img);
            return fail(err, errsz, "word %u: ldd index %u outside data (%u items)",
                        i, T_U18(w), n_items);
        }
        if (fm == F_CONST) {
            uint32_t k = T_U18(w);
            if (k >= n_consts) {
                trine_image_release(img);
                return fail(err, errsz,
                            "word %u: ldc index %u outside pool (%u consts)",
                            i, k, n_consts);
            }
        }
    }
    if (n_sec && load_sections(img, sec, n_sec, err, errsz)) {
        trine_image_release(img);
        return 1;
    }
    return 0;
}

void trine_image_release(TrineImage *img)
{
    if (!img) return;
    free(img->code); free(img->consts); free(img->data);
    free(img->isize); free(img->funcs);
    free(img->ex_pc); free(img->ex_off); free(img->ex_names);
    memset(img, 0, sizeof *img);
}

/* §11.10. One pass per call, so enumerating every K costs passes times services;
 * the images are small and this is asked once, before a run. */
uint32_t trine_image_host_next(const TrineImage *img, uint32_t from, uint32_t *sites)
{
    uint32_t best = TRINE_NO_HOST, n = 0;
    for (uint32_t i = 0; i < img->n_code; i++) {
        uint32_t w = img->code[i];
        if (T_OP(w) != OP_HOST) continue;
        uint32_t k = T_U18(w);
        if (k < from || k > best) continue;
        if (k < best) { best = k; n = 0; }
        n++;
    }
    if (sites) *sites = n;
    return best;
}

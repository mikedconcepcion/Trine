/* The assembler: .tasm text -> a TRN0 image.
 *
 * The assembler is written in Trine: the files in src/asm. Its image is the seed, src/tasm_seed.c, which it
 * built itself (`./build.sh tasm`), as FASM ships the binary that assembles its own source. This file only runs it:
 * the source goes in through the assembler's READ requests, and its WRITEs bring back the image (handle 1) or the
 * message (handle 2). The C assembler it replaced is tests/asm_ref.c, the oracle the tests hold it to.
 *
 * Every immediate is range-checked, and a value that does not fit is an error, never a truncation: the Trine
 * assembler keeps the C one's rules byte for byte, messages included.
 */
#include "trine_int.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A JIT control build (`TRINE_JIT_CTL_*`, CONTROL ONLY) breaks the JIT on purpose, so that a test is seen to
 * catch it under --jit. It breaks it for the program under test, which the assembler is not: in such a build
 * the assembler runs interpreted, and the control fails only where it was built to. */
#if defined(TRINE_JIT_CTL_CHAIN_MISCOUNT) || defined(TRINE_JIT_CTL_CHAIN_NOGUARD) || defined(TRINE_JIT_CTL_COPY_NOCHECK) || \
    defined(TRINE_JIT_CTL_DIV_MISCOUNT) || defined(TRINE_JIT_CTL_DIV_NOOVF) || defined(TRINE_JIT_CTL_F2I_EDGE) || \
    defined(TRINE_JIT_CTL_FNAN) || defined(TRINE_JIT_CTL_GUARD_HERE) || defined(TRINE_JIT_CTL_GUARD_NOBRANCH) || \
    defined(TRINE_JIT_CTL_LEND_NOWNEED) || defined(TRINE_JIT_CTL_NARROW_NOSTORE) || defined(TRINE_JIT_CTL_NARROW_ZX) || \
    defined(TRINE_JIT_CTL_RA_NOBUDGETFLUSH) || defined(TRINE_JIT_CTL_RA_NODOORLOAD) || defined(TRINE_JIT_CTL_RA_NOEXITFLUSH) || \
    defined(TRINE_JIT_CTL_RA_NOHALTFLUSH) || defined(TRINE_JIT_CTL_RA_NOTRAPFLUSH) || defined(TRINE_JIT_CTL_RG_NOALIAS) || \
    defined(TRINE_JIT_CTL_RG_NOCOUNT) || defined(TRINE_JIT_CTL_RG_NOFLUSH) || defined(TRINE_JIT_CTL_RG_NOREGUARD) || \
    defined(TRINE_JIT_CTL_STORE_NOCHECK) || defined(TRINE_JIT_CTL_TIGHT_NOBOUND) || defined(TRINE_JIT_CTL_TRAP_NOCOUNT) || \
    defined(TRINE_JIT_CTL_RLEN_GEN) || defined(TRINE_JIT_CTL_SLICE_STRICT) || defined(TRINE_JIT_CTL_SLICE_KEEPLEN) || \
    defined(TRINE_JIT_CTL_SLICE_NOCOUNT) || defined(TRINE_JIT_CTL_CHAIN_NEXTPC) || defined(TRINE_JIT_CTL_TWIN_HEAD) || \
    defined(TRINE_JIT_CTL_TWIN_RESTEP) || defined(TRINE_JIT_CTL_SPAN_RAWBITS) || defined(TRINE_JIT_CTL_SPAN_WIDTHN) || \
    defined(TRINE_JIT_CTL_SPAN_NOTAIL) || defined(TRINE_JIT_CTL_VDOT_NOFMA) || defined(TRINE_JIT_CTL_VDOT_COMBINE) || \
    defined(TRINE_JIT_CTL_VDOT_WIDTHN) || defined(TRINE_JIT_CTL_RA_NOSPILL) || defined(TRINE_JIT_CTL_RA_NORELOAD) || \
    defined(TRINE_JIT_CTL_RA_NOVIEW) || defined(TRINE_JIT_CTL_RA_SLOTALL) || defined(TRINE_JIT_CTL_RA_CALLNOFLUSH) || \
    defined(TRINE_JIT_CTL_RA_RETNOFLUSH) || defined(TRINE_JIT_CTL_XMM_NOWT) || defined(TRINE_JIT_CTL_XMM_NOLOAD) || \
    defined(TRINE_JIT_CTL_XMM_NOSYNC) || defined(TRINE_JIT_CTL_XMM_DIRTYF2S) || defined(TRINE_JIT_CTL_XMM_NOSAVE) || \
    defined(TRINE_JIT_CTL_VSEL_RAW) || defined(TRINE_JIT_CTL_VSEL_TAIL) || defined(TRINE_JIT_CTL_VSEL_OVER) || \
    defined(TRINE_JIT_CTL_VMAP_TAIL) || defined(TRINE_JIT_CTL_VZIP_SUB) || defined(TRINE_JIT_CTL_VMAP_ALIAS) || \
    defined(TRINE_JIT_CTL_VGROUP_ALIAS) || defined(TRINE_JIT_CTL_VGROUP_FIRST) || \
    defined(TRINE_JIT_CTL_VGROUP_NOSTORE) || defined(TRINE_JIT_CTL_AHEAD_WRITE) || \
    defined(TRINE_JIT_CTL_AHEAD_RCX) || defined(TRINE_JIT_CTL_S32_NOTAIL) || \
    defined(TRINE_JIT_CTL_VDOTN_STAY) || defined(TRINE_JIT_CTL_VDOTN_NOTAIL) || defined(TRINE_JIT_CTL_TC_OLD) || \
    defined(TRINE_JIT_CTL_VDOTN_LANES) || defined(TRINE_JIT_CTL_VDOTN_ALIAS) || \
    defined(TRINE_JIT_CTL_S32_CLAMP) || defined(TRINE_JIT_CTL_S32_ALIAS) || \
    defined(TRINE_JIT_CTL_ARENA_NOZERO) || defined(TRINE_JIT_CTL_ARENA_NOHI) || defined(TRINE_JIT_CTL_ARENA_LIMIT) || \
    defined(TRINE_JIT_CTL_RESET_NOGUARD) || defined(TRINE_JIT_CTL_RESET_NOCTX) || defined(TRINE_JIT_CTL_RESET_WRAP0) || \
    defined(TRINE_JIT_CTL_FREE_NOGUARD) || defined(TRINE_JIT_CTL_POOL_NOZERO) || defined(TRINE_JIT_CTL_POOL_LIFO) || \
    defined(TRINE_JIT_CTL_FREE_NOSTATIC) || defined(TRINE_JIT_CTL_HOST_NODOOR) || defined(TRINE_JIT_CTL_STOP_NOARG) || \
    defined(TRINE_JIT_CTL_STOP_MISCOUNT) || defined(TRINE_JIT_CTL_SAVE_LAZY) || defined(TRINE_JIT_CTL_BAIL_OUT) || \
    defined(TRINE_JIT_CTL_BAIL_NEXT) || defined(TRINE_JIT_CTL_EXPORT_NODOOR) || defined(TRINE_JIT_CTL_SENTINEL_NODOOR) || \
    defined(TRINE_JIT_CTL_ENC_BAD) || defined(TRINE_JIT_CTL_ENC_MIDJUMP) || \
    defined(TRINE_JIT_CTL_SHARED_NOZERO) || defined(TRINE_JIT_CTL_SHARED_NOGEN) || \
    defined(TRINE_JIT_CTL_SLOT_NOCHECK) || defined(TRINE_JIT_CTL_ALLOC_NOGUARD) || \
    defined(TRINE_JIT_CTL_NOCEIL) || defined(TRINE_JIT_CTL_EXITS1) || defined(TRINE_JIT_CTL_EXITS_OPEN) || \
    defined(TRINE_JIT_CTL_LISTS_ONE) || defined(TRINE_JIT_CTL_LISTS_OPEN) || \
    defined(TRINE_JIT_CTL_PART_NOALIGN) || defined(TRINE_JIT_CTL_LI_ZEXT) || defined(TRINE_JIT_CTL_STEPS_IMM8) || \
    defined(TRINE_JIT_CTL_ONEPASS_NORETRY) || defined(TRINE_JIT_CTL_ONEPASS_NOTWIN) || \
    defined(TRINE_JIT_CTL_TWIN_NOGROW) || defined(TRINE_JIT_CTL_TWIN_FULL) || \
    defined(TRINE_JIT_CTL_REFUSE_LATE) || defined(TRINE_JIT_CTL_REFUSE_ENTRIES)
#define TASM_JIT 0
#else
#define TASM_JIT 1
#endif

/* There it keeps no VM. */
#ifdef TRINE_NO_ZEROING
#define TASM_KEEP 0
#else
#define TASM_KEEP 1
#endif

extern const uint8_t trine_tasm_seed[];
extern const size_t  trine_tasm_seed_len;

/* Loaded and compiled once a process. Neither changes after that, so every thread shares them. */
static pthread_once_t  seed_once = PTHREAD_ONCE_INIT;
static TrineImage     *seed_img;
static TrineJit       *seed_jit;
/* One VM kept for the next call; a caller that finds it busy makes its own and frees it. */
static pthread_mutex_t kept_mu = PTHREAD_MUTEX_INITIALIZER;
static TrineVM        *kept_vm;

static void seed_load(void)
{
    if (trine_image_load(&seed_img, trine_tasm_seed, trine_tasm_seed_len, NULL, 0)) seed_img = NULL;
    else if (TASM_JIT) seed_jit = trine_jit_build(seed_img);   /* NULL with no code generator: interpreted */
}

typedef struct { uint8_t *p; size_t n, cap; int oom; } Buf;

static void put(Buf *b, const void *d, size_t n)
{
    if (b->oom || n == 0) return;
    if (n > b->cap - b->n) {
        size_t c = b->cap ? b->cap : 4096;
        while (c - b->n < n) c *= 2;
        uint8_t *q = realloc(b->p, c);
        if (!q) { b->oom = 1; return; }
        b->p = q; b->cap = c;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}

/* The message, as snprintf would leave it: at most errsz - 1 bytes, then a NUL. */
static int fail(char *err, size_t errsz, const char *m, size_t n)
{
    if (err && errsz) {
        if (n > errsz - 1) n = errsz - 1;
        memcpy(err, m, n);
        err[n] = 0;
    }
    return 1;
}

/* A run past it is the assembler's fault, not an image. */
static uint64_t budget_for(size_t n)
{
    const uint64_t base = 50000000u;
    return n > (UINT64_MAX - base) / 1000u ? UINT64_MAX : base + 1000u * (uint64_t)n;
}

/* One run on a VM: the trap it ended with. The source is given as asked; the WRITEs are collected. */
static int run(TrineVM *vm, const char *src, size_t n, Buf *img, Buf *msg, uint64_t budget)
{
    size_t at = 0;
    trine_vm_reset(vm);
    for (unsigned r = 0; r < TRINE_NREG; r++) trine_vm_set_reg(vm, r, 0);
    uint64_t s0 = trine_vm_steps(vm);
    int t = trine_vm_call(vm, trine_image_entry(seed_img), budget);
    while (t == TRAP_HOST) {
        int64_t k = trine_vm_trap_arg(vm), h = trine_vm_reg(vm, 1), want = trine_vm_reg(vm, 3), reply = -1;
        void *p; uint32_t len;
        /* READ fills the buffer, so it is asked for with the store's check */
        if ((k == 1 || k == 2) && want >= 0 &&
            !(k == 1 ? trine_host_get_w(vm, trine_vm_reg(vm, 2), &p, &len)
                     : trine_host_get(vm, trine_vm_reg(vm, 2), &p, &len)) && (uint64_t)want <= len) {
            if (k == 1 && h == 0) {                                  /* READ standard input: the source */
                size_t c = n - at < (size_t)want ? n - at : (size_t)want;
                if (c) memcpy(p, src + at, c);
                at += c; reply = (int64_t)c;
            } else if (k == 2 && (h == 1 || h == 2)) {               /* WRITE: the image, or the message */
                put(h == 1 ? img : msg, p, (size_t)want);
                reply = want;
            }
        }
        trine_vm_set_reg(vm, 0, reply);
        uint64_t used = trine_vm_steps(vm) - s0;
        if (used >= budget) return TRAP_STEP_BUDGET;
        t = trine_vm_resume(vm, budget - used);
    }
    return t;
}

int trine_assemble(const char *src, size_t srclen,
                   uint8_t **out_bytes, size_t *out_len,
                   char *err, size_t errsz)
{
    if (err && errsz) err[0] = 0;
    pthread_once(&seed_once, seed_load);
    if (!seed_img) {
        static const char m[] = "the assembler's seed image does not load";
        return fail(err, errsz, m, sizeof m - 1);
    }

    TrineVM *vm = NULL;
    int kept = 0;
    if (TASM_KEEP && pthread_mutex_trylock(&kept_mu) == 0) {
        if (!kept_vm && trine_vm_new(&kept_vm, seed_img, NULL, seed_jit, NULL)) kept_vm = NULL;
        if (kept_vm) { vm = kept_vm; kept = 1; }
        else pthread_mutex_unlock(&kept_mu);
    }
    if (!vm && trine_vm_new(&vm, seed_img, NULL, seed_jit, NULL)) {
        static const char m[] = "out of memory";
        return fail(err, errsz, m, sizeof m - 1);
    }

    Buf img = {0}, msg = {0};
    uint64_t budget = budget_for(srclen);
    int t = run(vm, src, srclen, &img, &msg, budget);
    int64_t code = trine_vm_trap_arg(vm);
    uint32_t pc = trine_vm_pc(vm);
    if (kept) pthread_mutex_unlock(&kept_mu);
    else trine_vm_free(vm);

    int rc = 1;
    char m[160];
    if (img.oom || msg.oom) {
        rc = fail(err, errsz, "out of memory", 13);
    } else if (t == TRAP_NONE && img.n >= TRINE_HDR_BYTES) {
        uint8_t *q = realloc(img.p, img.n);                         /* the image, at its size */
        *out_bytes = q ? q : img.p; *out_len = img.n;
        img.p = NULL; rc = 0;
    } else if (t == TRAP_USER && code == 1 && msg.n && msg.p[msg.n - 1] == '\n') {
        rc = fail(err, errsz, (const char *)msg.p, msg.n - 1);      /* "line N: ...", its newline dropped */
    } else if (t == TRAP_STEP_BUDGET) {
        int k = snprintf(m, sizeof m, "the assembler stopped after %llu steps, its limit for %zu bytes",
                         (unsigned long long)budget, srclen);
        rc = fail(err, errsz, m, k < 0 ? 0 : (size_t)k);
    } else {
        int k = snprintf(m, sizeof m, "the assembler failed: trap %d (%s) at pc %u", t, trine_trap_name(t), pc);
        rc = fail(err, errsz, m, k < 0 ? 0 : (size_t)k);
    }
    free(img.p);
    free(msg.p);
    return rc;
}

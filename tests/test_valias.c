/* A verb whose operands overlap gives the same trap and the same memory at 1, 2, 4 and 12 workers as serially,
 * at many distances between the operand it writes and each one it reads. */
#include "../src/trine_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REPS 3
#define NVM 5
static const int WORKERS[NVM] = { 0, 1, 2, 4, 12 };      /* 0: no pool */
static TrineVM *VMS[NVM];
static TrinePool *POOLS[NVM];
static TrineImage *IMG;
static uint32_t ENTRY;

/* The VM's memory: two allocations of BLK bytes, one after the other, then the descriptor. Two operands of 64,000
 * bytes at a long shift run on from the first allocation into the second, as forged references may. */
#define NMEM 139264u
#define BLK 65528u
#define AT1 8u                               /* the first allocation's payload */
#define AT2 (AT1 + BLK + 8u)                 /* the second's: 65,544 */
#define LOW (AT1 + 64u)                      /* the lower of the two operands a case places */
#define FAR 65536                            /* the shift that puts the other one in the second allocation */
#define THIRD (AT2 + 40000u)                 /* MAC's operand that is not under test */
#define CHUNKS (AT2 + 8192u)                 /* SCAN's chunks, 256 bytes between them */
static uint8_t FILL[NMEM], START[NMEM], SERIAL[NMEM], WANT[NMEM];
static int64_t DESC;

/* One line per kind in the summary: the cases, and each check's count and failures. */
enum { C_EQUAL, C_RULE, C_KEPT, C_ANSWER, NCHECK };
static const char *const CHECK[NCHECK] = { "equal", "rule", "kept", "answer" };
typedef struct { const char *name; int cases, n[NCHECK], bad[NCHECK], shown[NCHECK]; int32_t last[NCHECK]; } Kind;
static Kind MAC = { .name = "MAC I32" }, ELEM = { .name = "ELEMENTWISE I64" }, SCANI = { .name = "SCAN integer" };
#ifdef TRINE_FLOAT
static Kind SCANF = { .name = "SCAN F64" };
#endif

/* A verb, its operands by offset and length, and the operand (1 or 2, or a chunk) REF0 is `shift` bytes from. */
typedef struct {
    Kind *k; int kind, acc; int64_t p[3]; uint32_t qty, off[3], len[3]; int32_t shift; const char *from; int want;
} Case;

/* Counts a check; says what differed for the first failures of each check of each kind, at two shifts. */
static void check(const Case *c, int which, int ok, int workers, int trap, const uint8_t *mem, const uint8_t *ref)
{
    c->k->n[which]++;
    if (ok) return;
    if (c->k->bad[which]++ && (c->k->shown[which] == 2 || c->k->last[which] == c->shift)) return;
    c->k->shown[which]++; c->k->last[which] = c->shift;
    printf("  FAIL %s: %s, quantity %u, written %d bytes from %s, %d workers: trap %d, the rule says %d", CHECK[which],
           c->k->name, c->qty, (int)c->shift, c->from, workers, trap, c->want);
    uint32_t i = 0;
    while (i < NMEM && mem[i] == ref[i]) i++;
    if (i < NMEM) printf("; byte %u is %02x, not %02x", i, mem[i], ref[i]);
    printf("\n");
}

/* ---- operands in START ------------------------------------------------- */

static int64_t get64(const uint8_t *m, uint32_t at) { int64_t v; memcpy(&v, m + at, 8); return v; }
static void set64(uint8_t *m, uint32_t at, int64_t v) { memcpy(m + at, &v, 8); }

/* A header for an operand that is read. The written operand's (epoch_at) is put in afterwards and is only the two
 * bytes a deref compares with the epoch, 1 for the arena and for the pool; its generation is whatever lies there,
 * and the reference names it. So it can lie across another header or a chunk vector and leave both good. One byte
 * away it cannot (the two epochs would share a byte), so no case is shifted by 1. */
static void header(uint32_t off, uint32_t len)
{
    set64(START, off - 8, (int64_t)TH_MAKE(1, 1, len, TRINE_DISC_ARENA));
}
static void epoch_at(uint32_t off) { START[off - 6] = 1; START[off - 5] = 0; }
static int64_t name(uint32_t off, uint32_t len)
{
    return TR_MAKE(off, len, START[off - 8] | (uint32_t)START[off - 7] << 8);
}
static int resolves(int64_t ref)
{
    TrineMem m = VMS[0]->mem; uint8_t *p;
    m.mem = START;
    return trine_deref(&m, ref, 0, TR_LEN(ref), &p) == 0;
}

/* The written and the read operand `shift` bytes apart, the lower one at LOW. */
static void place(Case *c, int read, int32_t shift, const char *from)
{
    c->shift = shift; c->from = from;
    c->off[0] = LOW + (shift > 0 ? (uint32_t)shift : 0u);
    c->off[read] = LOW + (shift < 0 ? (uint32_t)-shift : 0u);
}
static int shares(int32_t shift, uint32_t wrote, uint32_t read)      /* a byte in common */
{
    return shift < (int32_t)read && shift > -(int32_t)wrote;
}

/* Every shift worth a case for a written operand of w bytes and a read one of r, each once; returns how many. */
static int distances(int32_t w, int32_t r, int32_t *out)
{
    const int32_t all[] = { 0, 2, -2, 3, -3, 4, -4, 8, -8, 9, -9, 12, -12, 16, -16, 64, -64, r / 2, -(w / 2),
                            r - 8, 8 - w, r - 4, 4 - w, r - 1, 1 - w, r, -w, r + 64, -w - 64, FAR, -FAR };
    int n = 0;
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) {
        int seen = all[i] == 1 || all[i] == -1;
        for (int j = 0; j < n; j++) seen |= out[j] == all[i];
        if (!seen) out[n++] = all[i];
    }
    return n;
}
#define MAXD 31

/* ---- one case ---------------------------------------------------------- */

static int go(int v)
{
    memcpy(VMS[v]->mem.mem, START, NMEM);
    trine_vm_set_reg(VMS[v], 1, DESC);
    return trine_vm_call(VMS[v], ENTRY, 0);
}

static void answer(const Case *c);

/* START holds the operands, their headers too (the written one's excepted). */
static void judge(Case *c)
{
    epoch_at(c->off[0]);
    uint32_t d = TR_OFF(DESC);
    uint16_t kind = (uint16_t)c->kind, acc = (uint16_t)c->acc;
    memset(START + d, 0, TRINE_DESC_BYTES);
    memcpy(START + d, &kind, 2); memcpy(START + d + 2, &acc, 2); memcpy(START + d + 4, &c->qty, 4);
    for (uint32_t i = 0; i < 3; i++) {
        set64(START, d + 32 + 8 * i, c->p[i]);
        if (!c->len[i]) continue;
        int64_t ref = name(c->off[i], c->len[i]);
        set64(START, d + 8 + 8 * i, ref);
        if (!resolves(ref)) { printf("  a reference this test made does not resolve (%s)\n", c->k->name); exit(2); }
    }
    c->k->cases++;
    int trap = go(0);
    memcpy(SERIAL, VMS[0]->mem.mem, NMEM);
    check(c, C_RULE, trap == c->want, 0, trap, SERIAL, SERIAL);
    if (trap) check(c, C_KEPT, !memcmp(SERIAL, START, NMEM), 0, trap, SERIAL, START);
    if (!trap && !c->want) { answer(c); check(c, C_ANSWER, !memcmp(SERIAL, WANT, NMEM), 0, trap, SERIAL, WANT); }
    for (int v = 1; v < NVM; v++) for (int k = 0; k < (WORKERS[v] > 1 ? REPS : 1); k++) {
        const uint8_t *mem = VMS[v]->mem.mem;
        int t = go(v);
        check(c, C_EQUAL, t == trap && !memcmp(mem, SERIAL, NMEM), WORKERS[v], t, mem, SERIAL);
        if (t) check(c, C_KEPT, !memcmp(mem, START, NMEM), WORKERS[v], t, mem, START);
    }
}

/* ---- the answers, in plain C over START, into WANT ---------------------- */

static void answer(const Case *c)
{
    memcpy(WANT, START, NMEM);
    uint8_t *dst = WANT + c->off[0];
    if (c->kind == TV_ELEMENTWISE) {
        for (uint32_t i = 0; i < c->qty; i++) {
            uint64_t x = (uint64_t)get64(START, c->off[0] + 8 * i), y = (uint64_t)get64(START, c->off[1] + 8 * i);
            set64(dst, 8 * i, (int64_t)(x + y * (uint64_t)c->p[0]));
        }
        return;
    }
    if (c->kind == TV_MAC) {
        const uint8_t *a = START + c->off[1], *b = START + c->off[2];
        int64_t M = c->p[0], K = c->p[1], N = c->p[2];
        for (int64_t i = 0; i < M; i++) for (int64_t j = 0; j < N; j++) {
            uint32_t s; memcpy(&s, dst + (i * N + j) * 4, 4);
            for (int64_t k = 0; k < K; k++) s += (uint32_t)((int8_t)a[i * K + k] * (int8_t)b[k * N + j]);
            memcpy(dst + (i * N + j) * 4, &s, 4);
        }
        return;
    }
    int64_t cnt = 0, sum = 0; double fsum = 0.0;            /* SCAN, threshold 0: the count, then the sum */
    for (uint32_t ch = 0; ch < (uint32_t)c->p[1]; ch++) {
        uint32_t at = TR_OFF(get64(START, c->off[1] + 8 * ch));
        double lane[8] = { 0 }, part = 0.0;                 /* SPEC 5.1: row i in lane i % 8, lanes, then chunks */
        for (uint32_t i = 0; i < (uint32_t)c->p[2]; i++) {
            double f; int32_t w; int64_t x;
            memcpy(&f, START + at + 8 * i, 8); memcpy(&w, START + at + 4 * i, 4); memcpy(&x, &f, 8);
            if (c->acc == TA_F64) { if (f > 0.0) { cnt++; lane[i % 8] += f; } continue; }
            if (c->acc == TA_I32) x = w;
            if (x > 0) { cnt++; sum = (int64_t)((uint64_t)sum + (uint64_t)x); }
        }
        for (int i = 0; i < 8; i++) part += lane[i];
        fsum += part;
    }
    if (c->acc == TA_F64) memcpy(&sum, &fsum, 8);
    set64(dst, 0, cnt); set64(dst, 8, sum);
}

/* ---- the kinds --------------------------------------------------------- */

/* C (M x N, i32) against A (M x K, i8) and against B (K x N, i8), the other one far from both. */
static void mac(int M, int K, int N)
{
    for (int read = 1; read <= 2; read++) {
        Case c = { .k = &MAC, .kind = TV_MAC, .acc = TA_I32, .p = { M, K, N }, .qty = (uint32_t)(M * K * N),
                   .len = { (uint32_t)(M * N * 4), (uint32_t)(M * K), (uint32_t)(K * N) } };
        int32_t s[MAXD]; int n = distances((int32_t)c.len[0], (int32_t)c.len[read], s);
        for (int i = 0; i < n; i++) {
            memcpy(START, FILL, NMEM);
            place(&c, read, s[i], read == 1 ? "A" : "B");
            c.off[3 - read] = THIRD;
            header(c.off[1], c.len[1]); header(c.off[2], c.len[2]);
            c.want = shares(s[i], c.len[0], c.len[read]) ? TRAP_VERB_ALIAS : TRAP_NONE;
            judge(&c);
        }
    }
}

static void elementwise(uint32_t rows)
{
    Case c = { .k = &ELEM, .kind = TV_ELEMENTWISE, .acc = TA_I64, .p = { 3, 0, 0 }, .qty = rows,
               .len = { rows * 8, rows * 8, 0 } };
    int32_t s[MAXD]; int n = distances((int32_t)c.len[0], (int32_t)c.len[1], s);
    for (int i = 0; i < n; i++) {
        memcpy(START, FILL, NMEM);
        place(&c, 1, s[i], "its source");
        header(c.off[1], c.len[1]);
        c.want = s[i] && shares(s[i], c.len[0], c.len[1]) ? TRAP_VERB_ALIAS : TRAP_NONE;
        judge(&c);
    }
}

/* Count and sum of the rows above 0. The vector names at most eight chunks, over and over, so that a VM of 136 KB
 * holds a scan past the pool's threshold. The result against the vector, then against the first and last chunk. */
static void scan(Kind *k, int acc, uint32_t nchunk, uint32_t rows, uint32_t width)
{
    uint32_t nd = nchunk < 8 ? nchunk : 8, bytes = rows * width, step = (bytes + 7) / 8 * 8 + 256;
    for (int against = 0; against < 3; against++) {
        Case c = { .k = k, .kind = TV_SCAN, .acc = acc, .p = { 0, nchunk, rows }, .qty = nchunk * rows,
                   .len = { 16, nchunk * 8, 0 }, .want = TRAP_NONE };
        int32_t s[MAXD]; int n = distances(16, (int32_t)(against ? bytes : c.len[1]), s);
        for (int i = 0; i < n; i++) {
            memcpy(START, FILL, NMEM);
            for (uint32_t j = 0; acc == TA_F64 && j < nd * step; j += 8) {      /* doubles that are whole numbers */
                double f = (double)(get64(FILL, CHUNKS + j) >> 32);
                memcpy(START + CHUNKS + j, &f, 8);
            }
            if (!against) {
                /* Inside the vector the header's epoch lies in a chunk reference, which holds it only at a multiple of
                 * 4: in the offset (each chunk's is 65,536 to 131,071) or in the generation. */
                if (s[i] > 4 && s[i] < (int32_t)c.len[1] && s[i] % 4) continue;
                place(&c, 1, s[i], "the chunk vector");
            } else {
                c.off[1] = LOW; c.shift = s[i]; c.from = against == 1 ? "the first chunk" : "the last chunk";
                c.off[0] = (uint32_t)((int32_t)(CHUNKS + (against == 1 ? 0 : nd - 1) * step) + s[i]);
                if (c.off[0] + 16 > AT2 + BLK) continue;                       /* FAR above a chunk: past the memory */
            }
            for (uint32_t ch = 0; ch < nd; ch++) header(CHUNKS + ch * step, bytes);
            header(c.off[1], c.len[1]);
            /* The written header first, as judge() puts it: it may move a chunk's generation, which name() reads. */
            epoch_at(c.off[0]);
            for (uint32_t ch = 0; ch < nchunk; ch++)
                set64(START, c.off[1] + 8 * ch, name(CHUNKS + ch % nd * step, bytes));
            epoch_at(c.off[0]);
            int bad = 0;
            for (uint32_t ch = 0; ch < nchunk; ch++) bad |= !resolves(get64(START, c.off[1] + 8 * ch));
            if (bad) { printf("  a chunk reference this test made does not resolve (%d)\n", (int)s[i]); exit(2); }
            judge(&c);
        }
    }
}

/* ---- the VMs ----------------------------------------------------------- */

static void open_vms(void)
{
    static const char *src = ".mem 139264\n.entry main\nmain:\n    vop r1\n    halt\n";
    uint8_t *b; size_t n; char err[256];
    if (trine_assemble(src, strlen(src), &b, &n, err, sizeof err)) { printf("assemble: %s\n", err); exit(2); }
    if (trine_image_load(&IMG, b, n, err, sizeof err)) { printf("load: %s\n", err); exit(2); }
    free(b);
    ENTRY = trine_image_entry(IMG);
    for (int v = 0; v < NVM; v++) {
        int64_t r1, r2, d;
        POOLS[v] = WORKERS[v] ? trine_pool_create(WORKERS[v]) : NULL;
        if (WORKERS[v] && (!POOLS[v] || trine_pool_threads(POOLS[v]) != WORKERS[v])) { printf("pool\n"); exit(2); }
        if (trine_vm_new(&VMS[v], IMG, POOLS[v], NULL, NULL) || trine_host_put(VMS[v], NULL, BLK, &r1) ||
            trine_host_put(VMS[v], NULL, BLK, &r2) || trine_host_put(VMS[v], NULL, TRINE_DESC_BYTES, &d) ||
            VMS[v]->mem.n_mem != NMEM || TR_OFF(r1) != AT1 || TR_OFF(r2) != AT2 || (v && d != DESC)) {
            printf("vm\n"); exit(2);
        }
        DESC = d;
    }
    memcpy(FILL, VMS[0]->mem.mem, NMEM);                 /* the three headers, then an LCG over both allocations */
    uint64_t x = 119;
    for (uint32_t i = 0; i < BLK; i++) {
        x = x * 6364136223846793005u + 1442695040888963407u; FILL[AT1 + i] = (uint8_t)(x >> 56);
        x = x * 6364136223846793005u + 1442695040888963407u; FILL[AT2 + i] = (uint8_t)(x >> 56);
    }
}

int main(void)
{
    printf("a verb whose operands overlap (contract C7)\n");
    open_vms();
    mac(128, 64, 64); mac(64, 64, 64); mac(64, 32, 32); mac(4, 3, 5);
    elementwise(8000); elementwise(4000); elementwise(33); elementwise(3);
    scan(&SCANI, TA_I64, 1000, 500, 8); scan(&SCANI, TA_I32, 3, 41, 4);
    Kind *all[] = { &MAC, &ELEM, &SCANI, NULL };
#ifdef TRINE_FLOAT
    scan(&SCANF, TA_F64, 1000, 500, 8); scan(&SCANF, TA_F64, 3, 41, 8);
    all[3] = &SCANF;
#endif
#ifndef TRINE_DISPATCH_CHAOS                             /* chaos asks no threshold */
    static const struct { const char *name; uint16_t kind; } T[] = {
        { "MAC (up to 524288)", TV_MAC }, { "ELEMENTWISE (up to 8000)", TV_ELEMENTWISE },
        { "SCAN (up to 500000)", TV_SCAN }
    };
    for (int i = 0; i < 3; i++) {
        printf("  split from quantity (at 2, 4, 12 workers): %-24s", T[i].name);
        for (int v = 2; v < NVM; v++) printf(" %u", trine_pool_threshold(POOLS[v], T[i].kind));
        printf("\n");
    }
#endif
    int checks = 0, fails = 0;
    for (int i = 0; i < 4 && all[i]; i++) {
        printf("  %-16s %3d cases; failed:", all[i]->name, all[i]->cases);
        for (int j = 0; j < NCHECK; j++) {
            printf(" %s %d/%d", CHECK[j], all[i]->bad[j], all[i]->n[j]);
            checks += all[i]->n[j]; fails += all[i]->bad[j];
        }
        printf("\n");
    }
    for (int v = 0; v < NVM; v++) { trine_vm_free(VMS[v]); trine_pool_destroy(POOLS[v]); }
    trine_image_free(IMG);
    printf("valias: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}

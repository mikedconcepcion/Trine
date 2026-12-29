/* MEASUREMENT ONLY: slots by web, planned and not compiled. */
#ifndef JIT_DOOR_COST
#define JIT_DOOR_COST 4u
#endif
#ifndef JIT_GUARD_COST
#define JIT_GUARD_COST 1u
#endif
#include <stdio.h>

typedef struct { uint32_t reg, first, n, at; uint64_t gain, cost, cost4, key; uint8_t sel; } Web;

static uint32_t web_find(uint32_t *par, uint32_t x)
{
    while (par[x] != x) { par[x] = par[par[x]]; x = par[x]; }
    return x;
}
static int web_cmp(const void *a, const void *b)      /* the larger key first; ties: the lower register, then word */
{
    const Web *x = *(const Web *const *)a, *y = *(const Web *const *)b;
    if (x->key != y->key) return x->key > y->key ? -1 : 1;
    if (x->reg != y->reg) return x->reg < y->reg ? -1 : 1;
    return x->first < y->first ? -1 : x->first > y->first;
}
/* give the webs in ord[] slots in turn: each the first of nslot whose words it shares with no web placed before */
static void web_place(Web **ord, int no, const uint32_t *mem, size_t n, int nslot, uint8_t bit)
{
    size_t nb = (n + 63) / 64;
    uint64_t *occ = calloc((size_t)(nslot > 0 ? nslot : 1) * nb, sizeof *occ);
    if (!occ) return;
    for (int k = 0; k < no; k++) {
        Web *w = ord[k];
        if (nslot <= 0) { w->sel |= bit; continue; }             /* a slot for every web */
        for (int s = 0; s < nslot; s++) {
            uint64_t *o = occ + (size_t)s * nb; int free_ = 1;
            for (uint32_t j = 0; j < w->n && free_; j++)
                if (o[mem[w->at + j] / 64] >> (mem[w->at + j] % 64) & 1u) free_ = 0;
            if (!free_) continue;
            for (uint32_t j = 0; j < w->n; j++) o[mem[w->at + j] / 64] |= (uint64_t)1 << (mem[w->at + j] % 64);
            w->sel |= bit;
            break;
        }
    }
    free(occ);
}

static int web_store(uint8_t op)     /* writes memory: after it no check made before is known to hold */
{
    return op == OP_ST8 || op == OP_ST16 || op == OP_ST32 || op == OP_ST64 || (x_width(op) && !x_load(op))
        || op == OP_COPY || op == OP_VSEL64 || op == OP_VSELF || op == OP_VMAP64 || op == OP_VZIP64
        || op == OP_VGROUP || op == OP_VSEL32 || op == OP_VI2F32 || op == OP_VDOT2N;
}
/* Plans E1 and E2: we[i] and we[n + i] are the registers whose liveness check is known at word i. A site a slot
 * serves today makes no check, so it adds nothing. */
static void web_avail(const TrineImage *img, uint32_t lo, uint32_t hi, const uint8_t *is_target, const int *slot_of,
                      RegionPlan *p)
{
    size_t n = (size_t)(hi - lo);
    uint64_t *we = calloc(2 * n + 1, sizeof *we), *out = calloc(n + 1, sizeof *out), *tmp = calloc(n + 1, sizeof *tmp);
    uint8_t  *hard = calloc(n + 1, 1), *btgt = calloc(n + 1, 1);
    if (!we || !out || !tmp || !hard || !btgt) { free(we); goto out; }
#define WGEN(W, OP, M) do { (M) = ref_mask(W); \
        if ((OP) == OP_LD64 || (OP) == OP_ST64 || x_width(OP)) { \
            unsigned r_ = ((OP) == OP_LD64 || x_load(OP)) ? T_B(W) : T_A(W); \
            if (slot_of[r_] >= 0) (M) &= ~(1ull << r_); } } while (0)
#define WXFER(I, IN, OUT) do { uint32_t w_ = img->code[lo + (I)]; uint8_t op_ = T_OP(w_); uint64_t g_; \
        WGEN(w_, op_, g_); (OUT) = (IN) | g_; \
        if (guard_end(op_) || web_store(op_)) (OUT) = 0; \
        if (writes_reg(w_) >= 0) (OUT) &= ~(1ull << writes_reg(w_)); \
        if (writes_reg2(w_) >= 0) (OUT) &= ~(1ull << writes_reg2(w_)); } while (0)
    for (uint32_t i = 0; i < n; i++) {                              /* the ways in */
        uint32_t w = img->code[lo + i];
        uint8_t op = T_OP(w);
        if (is_branch(op) || op == OP_CALL || op == OP_TAIL) {
            uint32_t t = t_target(w, lo + i);
            if (t >= lo && t < hi) { if (is_branch(op)) btgt[t - lo] = 1; else hard[t - lo] = 1; }
        }
    }
    for (uint32_t i = 0; i < n; i++) if (is_target[lo + i] && !btgt[i]) hard[i] = 1;
    hard[0] = 1;
    uint64_t run = 0;                                               /* E1: one pass */
    for (uint32_t i = 0; i < n; i++) {
        if (is_target[lo + i] || i == 0 || T_OP(img->code[lo + i - 1]) == OP_JMP) run = 0;
        we[i] = run;
        WXFER(i, we[i], run);
    }
    uint64_t *in = we + n;                                          /* E2: to a fixed point, from everything known */
    for (uint32_t i = 0; i < n; i++) in[i] = hard[i] ? 0 : ~0ull;
    for (int changed = 1; changed; ) {
        changed = 0;
        for (uint32_t i = 0; i < n; i++) { WXFER(i, in[i], out[i]); tmp[i] = ~0ull; }
        for (uint32_t i = 0; i < n; i++) {
            uint32_t w = img->code[lo + i];
            uint8_t op = T_OP(w);
            if (op != OP_JMP && i + 1 < n) tmp[i + 1] &= out[i];
            if (is_branch(op)) {
                uint32_t t = t_target(w, lo + i);
                if (t >= lo && t < hi) tmp[t - lo] &= out[i];
            }
        }
        for (uint32_t i = 0; i < n; i++) {
            uint64_t m = hard[i] ? 0 : tmp[i];
            if (m != in[i]) { in[i] = m; changed = 1; }
        }
    }
    p->we = we;
#undef WGEN
#undef WXFER
out:
    free(out); free(tmp); free(hard); free(btgt);
}

static void web_plan(const TrineImage *img, uint32_t lo, uint32_t hi, const uint8_t *is_target,
                     const uint32_t *loop_end, const uint32_t *uses, const uint8_t *rgref,
                     const uint8_t *gsite, const uint8_t *gcov, const uint64_t *rank, RegionPlan *p)
{
    size_t n = (size_t)(hi - lo);
    uint64_t cand = 0, rgm = 0;
    for (unsigned r = 0; r < TRINE_NREG; r++) {
        if (uses[r]) cand |= 1ull << r;
        if (rgref[r]) rgm |= 1ull << r;
    }
    if (!cand || !n) return;
#define WGS(R,I) gsite[(size_t)(R) * n + (I)]
#define WGC(R,I) gcov [(size_t)(R) * n + (I)]
#define WID(R,I) wid  [(size_t)(R) * n + (I)]
    uint64_t *na = calloc(n + 1, sizeof *na), *wt = calloc(n + 1, sizeof *wt);
    int32_t  *dd = calloc(n + 2, sizeof *dd), *wid = malloc(n * TRINE_NREG * sizeof *wid);
    int32_t  *rid = malloc(n * sizeof *rid);
    uint32_t *par = malloc(n * sizeof *par), *mem = NULL;
    uint8_t  *wv = calloc(n * TRINE_NREG, 1), *wg = calloc(3 * WEB_NPLAN * n, 1);
    Web *webs = NULL, **ord = NULL; int nw = 0, capw = 0;
    if (!na || !wt || !dd || !wid || !rid || !par || !wv || !wg) goto out;
    for (size_t k = 0; k < n * TRINE_NREG; k++) wid[k] = -1;

    for (uint32_t i = 0; i < n; i++)                                /* the weights: 16^depth, to 4 */
        if (loop_end[i]) { dd[i]++; dd[loop_end[i] - lo + 1]--; }
    int32_t depth = 0;
    for (uint32_t i = 0; i < n; i++) { depth += dd[i]; wt[i] = (uint64_t)1 << (4 * (depth < 4 ? depth : 4)); }

    for (int changed = 1; changed; ) {                              /* the need walk, as the cost model's */
        changed = 0;
        for (uint32_t i = (uint32_t)n; i-- > 0; ) {
            uint32_t w = img->code[lo + i];
            uint8_t op = T_OP(w);
            uint64_t m = ref_mask(w) & cand;
            if (!guard_end(op)) {
                int d = writes_reg(w);
                uint64_t kill = d >= 0 ? rgm & (1ull << d) : 0;
                if (op != OP_JMP && i + 1 < n) m |= na[i + 1] & ~kill;
                if (is_branch(op)) {
                    uint32_t t = t_target(w, lo + i);
                    if (t >= lo && t < hi) m |= na[t - lo];
                }
            }
            if (m != na[i]) { na[i] = m; changed = 1; }
        }
    }

    for (unsigned r = 0; r < TRINE_NREG; r++) {                     /* the webs, a register at a time */
        if (!(cand >> r & 1u)) continue;
#define WMEM(I) ((na[I] >> r & 1u) && WGC(r, I))
        for (uint32_t i = 0; i < n; i++) { par[i] = i; rid[i] = -1; }
        for (uint32_t i = 0; i < n; i++) {
            if (!WMEM(i)) continue;
            uint32_t w = img->code[lo + i];
            uint8_t op = T_OP(w);
            if (guard_end(op)) continue;
            int killed = writes_reg(w) == (int)r && (rgm >> r & 1u);
            if (op != OP_JMP && i + 1 < n && WMEM(i + 1) && !killed) par[web_find(par, i)] = web_find(par, i + 1);
            if (is_branch(op)) {
                uint32_t t = t_target(w, lo + i);
                if (t >= lo && t < hi && WMEM(t - lo)) par[web_find(par, i)] = web_find(par, t - lo);
            }
        }
        for (uint32_t i = 0; i < n; i++) {
            if (!WMEM(i)) continue;
            uint32_t root = web_find(par, i);
            if (rid[root] < 0) {
                if (nw == capw) {
                    int nc = capw ? 2 * capw : 256;
                    Web *nx = realloc(webs, (size_t)nc * sizeof *nx);
                    if (!nx) goto out;
                    webs = nx; capw = nc;
                }
                webs[nw] = (Web){ .reg = r, .first = i };
                rid[root] = nw++;
            }
            WID(r, i) = rid[root];
            webs[rid[root]].n++;
        }
#undef WMEM
    }
    if (!nw) goto out;
    size_t total = 0;                                               /* each web's words, in one array */
    for (int k = 0; k < nw; k++) { webs[k].at = (uint32_t)total; total += webs[k].n; webs[k].n = 0; }
    mem = malloc((total ? total : 1) * sizeof *mem);
    ord = malloc((size_t)nw * sizeof *ord);
    if (!mem || !ord) goto out;
    for (unsigned r = 0; r < TRINE_NREG; r++)
        for (uint32_t i = 0; (cand >> r & 1u) && i < n; i++)
            if (WID(r, i) >= 0) { Web *w = &webs[WID(r, i)]; mem[w->at + w->n++] = i; }

#define WCOST(MASK, SITE, C, W) do { for (uint64_t x_ = (MASK) & cand; x_; x_ &= x_ - 1) { \
        unsigned r_ = (unsigned)__builtin_ctzll(x_); \
        if (WID(r_, SITE) >= 0) { webs[WID(r_, SITE)].cost += (C) * (W); \
                                  webs[WID(r_, SITE)].cost4 += JIT_DOOR_COST * (W); } } } while (0)
    for (uint32_t i = 0; i < n; i++) {                              /* what each web saves and costs */
        uint32_t w = img->code[lo + i];
        uint8_t op = T_OP(w);
        if (op == OP_LD64 || op == OP_ST64 || x_width(op)) {
            unsigned rr = (op == OP_LD64 || x_load(op)) ? T_B(w) : T_A(w);
            if (WID(rr, i) >= 0) webs[WID(rr, i)].gain += wt[i];
        }
        if (i == 0) WCOST(na[0], 0, JIT_DOOR_COST, wt[0]);
        else if (is_target[lo + i]) {
            uint8_t po = T_OP(img->code[lo + i - 1]);
            if (po == OP_CALL || po == OP_CALLX || po == OP_HOST) WCOST(na[i], i, JIT_DOOR_COST, wt[i]);
        }
        if (op == OP_CALL) {
            uint32_t t = t_target(w, lo + i);
            if (t >= lo && t < hi) WCOST(na[t - lo], t - lo, JIT_DOOR_COST, wt[i]);
        }
        if (guard_after(op) && i + 1 < n) WCOST(na[i + 1], i + 1, JIT_DOOR_COST, wt[i]);
        int d = guard_after(op) ? -1 : writes_reg(w);
        if (d >= 0 && (rgm >> d & 1u) && i + 1 < n) WCOST(na[i + 1] & (1ull << d), i + 1, JIT_GUARD_COST, wt[i]);
        for (unsigned r = 0; r < TRINE_NREG; r++)                   /* a pre-header runs one loop out */
            if ((cand >> r & 1u) && WGS(r, i) && (na[i] >> r & 1u))
                WCOST(1ull << r, i, JIT_GUARD_COST, wt[i] >> 4 ? wt[i] >> 4 : 1);
    }
#undef WCOST

    int no = 0;                                                     /* plan A: by the register's rank */
    for (int k = 0; k < nw; k++) if (rank[webs[k].reg]) { webs[k].key = rank[webs[k].reg]; ord[no++] = &webs[k]; }
    qsort(ord, (size_t)no, sizeof *ord, web_cmp);
    web_place(ord, no, mem, n, JIT_NCACHE, 1);
    no = 0;                                                         /* plans B and C: by what the web saves */
    for (int k = 0; k < nw; k++)
        if (webs[k].gain > webs[k].cost) { webs[k].key = webs[k].gain - webs[k].cost; ord[no++] = &webs[k]; }
    qsort(ord, (size_t)no, sizeof *ord, web_cmp);
    web_place(ord, no, mem, n, JIT_NCACHE, 2);
    web_place(ord, no, mem, n, 0, 4);
    no = 0;
    for (int k = 0; k < nw; k++)
        if (webs[k].gain > webs[k].cost4) { webs[k].key = webs[k].gain - webs[k].cost4; ord[no++] = &webs[k]; }
    qsort(ord, (size_t)no, sizeof *ord, web_cmp);
    web_place(ord, no, mem, n, JIT_NCACHE, 8);

    int cnt[WEB_NPLAN] = { 0 };
    for (int k = 0; k < nw; k++) {
        for (int v = 0; v < WEB_NPLAN; v++) cnt[v] += webs[k].sel >> v & 1;
        for (uint32_t j = 0; j < webs[k].n; j++) wv[(size_t)webs[k].reg * n + mem[webs[k].at + j]] = webs[k].sel;
    }
    for (uint32_t i = 0; i < n; i++) {                              /* the guards each plan would run */
        uint32_t w = img->code[lo + i];
        int d = guard_after(T_OP(w)) ? -1 : writes_reg(w);
        for (int v = 0; v < WEB_NPLAN; v++) {
            for (unsigned r = 0; r < TRINE_NREG; r++) {
                if (!(wv[(size_t)r * n + i] >> v & 1u)) continue;
                if (WGS(r, i)) wg[(size_t)(WEB_NPLAN + v) * n + i]++;      /* at this word's pre-header */
                else           wg[(size_t)v * n + i]++;                    /* at this word's door */
            }
            if (d >= 0 && (rgm >> d & 1u) && i + 1 < n && (wv[(size_t)d * n + i + 1] >> v & 1u))
                wg[(size_t)(2 * WEB_NPLAN + v) * n + i] = 1;               /* after this word's write */
        }
    }
    if (getenv("TRINE_WEBDUMP")) {
        fprintf(stderr, "web-plan %u %u webs %d A %d B %d C %d D %d\n", lo, hi, nw, cnt[0], cnt[1], cnt[2], cnt[3]);
        for (int k = 0; getenv("TRINE_WEBDUMP")[0] == '2' && k < nw; k++)
            fprintf(stderr, "web r%u at %u words %u gain %llu cost %llu cost4 %llu plans %u\n", webs[k].reg,
                    lo + webs[k].first, webs[k].n, (unsigned long long)webs[k].gain,
                    (unsigned long long)webs[k].cost, (unsigned long long)webs[k].cost4, webs[k].sel);
    }
    p->wv = wv; p->wg = wg; wv = NULL; wg = NULL;
out:
    free(na); free(wt); free(dd); free(wid); free(rid); free(par); free(mem); free(webs); free(ord);
    free(wv); free(wg);
#undef WGS
#undef WGC
#undef WID
}

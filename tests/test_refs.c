/* references over time.
 *
 * - Free blocks are reused oldest-first, per size class.
 * - The bounds, pinned: a stale pool reference passes again only once its block
 *   has been freed 65,535 times, and a stale arena reference after 65,535
 *   resets. Oldest-first stretches the first: in a free/allocate loop with n
 *   blocks of the class free, a block is freed once every n turns, so a stale
 *   reference to it passes again at turn n * 65,534 + 1 instead of 65,535.
 * - trine_vm_resets counts the guest's resets and the host's.
 * - Offsets from 2^31 are reserved for borrowed memory: every access there
 *   traps span today, and trap 22 is `readonly`. */
#include "../src/trine_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, fails = 0;

static void check(const char *what, int ok)
{
    checks++;
    if (!ok) fails++;
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
}

static int deref(TrineMem *m, int64_t ref)
{
    uint8_t *p;
    return trine_deref(m, ref, 0, 1, &p);
}

static void order(void)
{
    TrineMem m;
    trine_mem_init(&m, 4096);
    int64_t a, b, c, x, y, z, w, big, big2;
    trine_alloc_pool(&m, 16, &a);
    trine_alloc_pool(&m, 16, &b);
    trine_alloc_pool(&m, 32, &big);
    trine_alloc_pool(&m, 16, &c);
    trine_free_ref(&m, a);
    trine_free_ref(&m, big);
    trine_free_ref(&m, b);
    trine_free_ref(&m, c);
    trine_alloc_pool(&m, 16, &x);
    trine_alloc_pool(&m, 16, &y);
    trine_alloc_pool(&m, 16, &z);
    check("three blocks freed a, b, c come back a, b, c (c, b, a)",
          TR_OFF(x) == TR_OFF(a) && TR_OFF(y) == TR_OFF(b) && TR_OFF(z) == TR_OFF(c));
    check("each with its generation bumped once, to 2",
          TR_GEN(x) == 2 && TR_GEN(y) == 2 && TR_GEN(z) == 2);
    trine_alloc_pool(&m, 16, &w);
    check("the class's ring is then empty: fresh memory, below c", TR_OFF(w) < TR_OFF(c));
    trine_alloc_pool(&m, 32, &big2);
    check("another class keeps its own ring: the 32-byte block comes back",
          TR_OFF(big2) == TR_OFF(big) && TR_GEN(big2) == 2);
    trine_mem_free(&m);
}

/* The turn at which a stale reference to the block freed LAST passes again,
 * with n blocks free and every turn allocating one and freeing it. */
static long revived_at(int n)
{
    TrineMem m;
    trine_mem_init(&m, 4096);
    int64_t r[8];
    for (int i = 0; i < n; i++) trine_alloc_pool(&m, 16, &r[i]);
    for (int i = 0; i < n; i++) trine_free_ref(&m, r[i]);
    int64_t stale = r[n - 1];                    /* generation 1, its block now 2 */
    long turn = 0;
    for (long t = 1; t <= 600000 && !turn; t++) {
        int64_t q;
        if (trine_alloc_pool(&m, 16, &q)) break;
        if (deref(&m, stale) == 0) turn = t;
        trine_free_ref(&m, q);
    }
    trine_mem_free(&m);
    return turn;
}

static void pool_bound(void)
{
    long t1 = revived_at(1), t2 = revived_at(2), t4 = revived_at(4);
    char what[160];
    snprintf(what, sizeof what, "one block free: a stale reference passes again at turn 65,535, "
             "its 65,535th free (got %ld)", t1);
    check(what, t1 == 65535);
    snprintf(what, sizeof what, "two blocks free: at turn 2 * 65,534 + 1 = 131,069 "
             "(got %ld; 65,535)", t2);
    check(what, t2 == 131069);
    snprintf(what, sizeof what, "four blocks free: at turn 4 * 65,534 + 1 = 262,137 (got %ld)", t4);
    check(what, t4 == 262137);
}

static TrineImage *image(const char *src)
{
    uint8_t *b; size_t nb; char err[256]; TrineImage *img = NULL;
    if (trine_assemble(src, strlen(src), &b, &nb, err, sizeof err)) return NULL;
    if (trine_image_load(&img, b, nb, err, sizeof err)) img = NULL;
    free(b);
    return img;
}

static void resets(void)
{
    TrineImage *img = image(".mem 4096\nreset\nreset\nreset\nhalt\n");
    TrineVM *vm = NULL;
    if (!img || trine_vm_new(&vm, img, NULL, NULL, NULL)) {
        check("a VM to count resets on", 0);
        return;
    }
    check("a new VM has run no reset", trine_vm_resets(vm) == 0);
    int t = trine_vm_call(vm, trine_image_entry(img), 0);
    check("three guest resets count 3", t == TRAP_NONE && trine_vm_resets(vm) == 3);
    trine_vm_reset(vm);
    check("and the host's counts too: 4", trine_vm_resets(vm) == 4);

    int64_t ref;
    uint8_t bytes[16] = {1, 2, 3};
    trine_host_put(vm, bytes, 16, &ref);
    void *p; uint32_t len;
    for (int i = 0; i < 65534; i++) trine_vm_reset(vm);
    check("an arena reference is refused (epoch) 65,534 resets later",
          trine_host_get(vm, ref, &p, &len) == TRAP_EPOCH);
    trine_vm_reset(vm);
    check("and passes again at the 65,535th, the epoch it carries come round",
          trine_host_get(vm, ref, &p, &len) == 0 && trine_vm_resets(vm) == 4 + 65535);

    trine_vm_free(vm);
    trine_image_free(img);
}

static void reserved(void)
{
    TrineMem m;
    trine_mem_init(&m, 4096);
    int64_t r = TR_MAKE(TRINE_BORROWED_BASE + 8u, 16, 1);
    uint8_t *p;
    check("a reference at 2^31 + 8 traps span on access", trine_deref(&m, r, 0, 8, &p) == TRAP_SPAN);
    check("and on free", trine_free_ref(&m, r) == TRAP_SPAN);
    trine_mem_free(&m);
    check("trap 21 is still interrupt, and 22 is readonly, the last",
          TRAP_INTERRUPT == 21 && TRAP_READONLY == 22 && TRAP__COUNT == 23 &&
          strcmp(trine_trap_name(TRAP_READONLY), "readonly") == 0);
    check("a VM's own memory stays below the borrowed range", TRINE_MAX_MEM <= TRINE_BORROWED_BASE);
}

int main(void)
{
    printf("references\n");
    order();
    pool_bound();
    resets();
    reserved();
    printf("refs: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}

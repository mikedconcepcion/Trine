/* One region. The arena grows up from offset 0 and the pool grows down from
 * the top; they trap on collision. Growing toward each other in ONE region is
 * what makes `reset` safe: it rewinds only the arena cursor, so it can never
 * hand back memory a live pool object occupies.
 *
 * Offset 0 is never a valid payload — every payload needs 8 header bytes
 * before it — so 0 doubles as the null reference and as the free-list
 * terminator, with no sentinel value to get wrong. */
#include "trine_int.h"
#include <stdlib.h>

int trine_mem_init(TrineMem *m, uint32_t n_mem)
{
    memset(m, 0, sizeof *m);
    if (n_mem < 64u || n_mem > TRINE_MAX_MEM) return 1;
    m->mem = calloc(1, n_mem);
    if (!m->mem) return 1;
    m->n_mem = n_mem;
    m->limit = (uint64_t)n_mem - TRINE_HDR_SZ;
    m->arena_cur = 0;
    m->pool_cur  = n_mem;
    m->epoch[TRINE_DISC_POOL]  = TRINE_POOL_EPOCH;
    m->epoch[TRINE_DISC_ARENA] = 1;
    return 0;
}

/* the save area for a VM of `depth` frames, zeroed; NULL if it cannot be had. */
TrineSave *trine_save_new(uint32_t depth)
{
    return calloc(1, sizeof(TrineSave) + ((size_t)depth + 1) * sizeof(uint16_t));
}

void trine_mem_free(TrineMem *m)
{
    if (!m) return;
    free(m->mem);
    free(m->save);                 /* NULL unless a run saved */
    free(m->dref);                 /* NULL unless data placed */
    memset(m, 0, sizeof *m);
}

static void hdr_write(TrineMem *m, uint32_t base, uint64_t h)
{ memcpy(m->mem + base, &h, sizeof h); }

static uint64_t hdr_read(const TrineMem *m, uint32_t base)
{ uint64_t h; memcpy(&h, m->mem + base, sizeof h); return h; }

/* a pool block the allocator may touch. Free-list links live in the freed payloads, in guest memory, and a
 * guest can write them through a forged reference; it can forge a whole header too. So nothing the allocator
 * reads from guest memory is trusted to stay in it: every block it is about to write, whether named by a
 * reference being freed or popped off a free list, must lie in the pool's part of guest memory, 8-aligned,
 * with room for its size class. */
static int pool_block_ok(const TrineMem *m, uint32_t base, uint32_t cap)
{
    return (base & 7u) == 0 && base >= m->pool_cur &&
           (uint64_t)base + TRINE_HDR_SZ + cap <= m->n_mem;
}

/* payload capacity is rounded up to 8 so the next header stays 8-aligned */
static uint32_t round8(uint32_t v) { return (v + 7u) & ~7u; }

/* a free block's link, the first four bytes of its payload. */
static uint32_t link_get(const TrineMem *m, uint32_t base)
{ uint32_t v; memcpy(&v, m->mem + base + TRINE_HDR_SZ, sizeof v); return v; }

static void link_set(TrineMem *m, uint32_t base, uint32_t v)
{ memcpy(m->mem + base + TRINE_HDR_SZ, &v, sizeof v); }

/* ---- initialisation: no allocation ever returns bytes it did not write ----
 * What it gave was SOMEBODY ELSE'S DATA: the previous epoch's, after a `reset`, or a freed object's, out of
 * the pool's free list. The pool's free-list link lives in the payload itself, so a fresh allocation could
 * read a raw region offset. */
static void zero_fresh(TrineMem *m, uint32_t at, uint32_t n)
{
#ifndef TRINE_NO_ZEROING
    if (at >= m->arena_hi) return;              /* never written: still zero */
    uint32_t end = at + n;
    if (end > m->arena_hi) end = m->arena_hi;   /* zero only the dirty part  */
    memset(m->mem + at, 0, end - at);
#else
    /* Never shipped — with it off, the initialisation tests fail, which is the point. */
    (void)m; (void)at; (void)n;
#endif
}

int trine_alloc_arena(TrineMem *m, uint32_t size, int64_t *out_ref)
{
    if (size == 0 || size > TRINE_MAX_OBJ) return TRAP_ALLOC;
    uint64_t need = (uint64_t)TRINE_HDR_SZ + round8(size);
    if ((uint64_t)m->arena_cur + need > m->pool_cur) return TRAP_ALLOC;

    uint32_t base = m->arena_cur;
    m->arena_cur = (uint32_t)(base + need);
    /* the payload's whole words, its padding too (no reference spans the padding, so no program sees it).
     * arena_cur and arena_hi stay multiples of 8, so compiled code zeroes 8 bytes a store and no byte tail: the same
     * memory both ways. */
    zero_fresh(m, base + TRINE_HDR_SZ, (uint32_t)round8(size));
    if (m->arena_cur > m->arena_hi) m->arena_hi = m->arena_cur;
    uint32_t ep = m->epoch[TRINE_DISC_ARENA];
    hdr_write(m, base, TH_MAKE(ep, ep, size, TRINE_DISC_ARENA));
    /* Fresh arena memory is not zeroed on every allocation: the region starts
     * zeroed and a reset does not hand back bytes whose old contents could
     * matter, because every reference to them fails the epoch check. What a
     * program CAN read is its own uninitialised allocation — that is the one
     * §2 property (initialisation) still open, and it is recorded as such
     * rather than half-fixed here. */
    *out_ref = TR_MAKE(base + TRINE_HDR_SZ, size, ep);
    return 0;
}

int trine_alloc_pool(TrineMem *m, uint32_t size, int64_t *out_ref)
{
    if (size == 0 || size > TRINE_MAX_OBJ) return TRAP_ALLOC;
    /* Size classes in 16-byte granules. The smallest class is 16 payload
     * bytes so a freed object always has room for the free-list link in its
     * own payload — no side structure, and no minimum-size special case at
     * the call site. */
    uint32_t cls = (size + TRINE_POOL_GRAN - 1u) / TRINE_POOL_GRAN - 1u;
    uint32_t cap = (cls + 1u) * TRINE_POOL_GRAN;
    uint32_t base;
    uint32_t gen;

    /* the OLDEST free block, so a block waits as long as the list
     * is long before it is reused, and its generation wraps that much later.
     * Newest-first reused one block over and over: free and allocate 65,535
     * times and a stale reference to it passed its check again. */
    uint32_t tail = m->free_tail[cls];
    if (tail != 0) {
        base = link_get(m, tail);              /* the tail was checked when freed */
        if (!pool_block_ok(m, base, cap)) {    /* a poisoned list: never write there */
            m->free_tail[cls] = 0;
            return TRAP_ALLOC;
        }
        if (base == tail) m->free_tail[cls] = 0;   /* it was the only one */
        else link_set(m, tail, link_get(m, base));
        gen = TH_GEN(hdr_read(m, base));      /* already bumped by free     */
        /* A free-list block is dirty by definition, and its first four
         * payload bytes are the LINK — so without this a fresh allocation
         * could read a raw region offset out of the allocator's own
         * bookkeeping. Not routed through zero_fresh(): the watermark
         * describes the arena, and this block is above it. */
#if !defined(TRINE_NO_ZEROING) && !defined(TRINE_JIT_CTL_SHARED_NOZERO)   /* K48: CONTROL ONLY, both engines */
        memset(m->mem + base + TRINE_HDR_SZ, 0, round8(size));   /* whole words, as compiled code */
#endif
    } else {
        uint64_t need = (uint64_t)TRINE_HDR_SZ + cap;
        if ((uint64_t)m->pool_cur < need
            || (uint64_t)m->pool_cur - need < m->arena_cur) return TRAP_ALLOC;
        m->pool_cur = (uint32_t)(m->pool_cur - need);
        base = m->pool_cur;
        gen = 1;
        /* never written by the pool, but perhaps by the arena before a reset: arena_hi can lie above the
         * new block. Without this a pool object returned an earlier arena epoch's bytes (1.0.0's fault). */
#ifndef TRINE_JIT_CTL_SHARED_NOZERO    /* K48: CONTROL ONLY when defined, in both engines: 1.0.0 again */
        zero_fresh(m, base + TRINE_HDR_SZ, round8(size));
#endif
    }
    hdr_write(m, base, TH_MAKE(gen, TRINE_POOL_EPOCH, size, TRINE_DISC_POOL));
    *out_ref = TR_MAKE(base + TRINE_HDR_SZ, size, gen);
    return 0;
}

/* A pool object (the pool's epoch, so `reset` never touches it) with the static bit set (so `free` refuses
 * it), filled from the image. */
int trine_alloc_static(TrineMem *m, const uint8_t *bytes, uint32_t size,
                       int64_t *out_ref)
{
    int64_t ref;
    int rc = trine_alloc_pool(m, size, &ref);
    if (rc) return rc;
    uint32_t base = TR_OFF(ref) - TRINE_HDR_SZ;
    hdr_write(m, base, hdr_read(m, base) | TH_STATIC);
    memcpy(m->mem + TR_OFF(ref), bytes, size);
    *out_ref = ref;
    return 0;
}

int trine_free_ref(TrineMem *m, int64_t ref)
{
    uint32_t off = TR_OFF(ref);
    uint32_t len = TR_LEN(ref);
    /* Same region bound the deref uses, for the same reason: a forged
     * reference must not be able to steer a header write. */
    if ((uint64_t)(uint32_t)(off - TRINE_HDR_SZ) + len > m->limit)
        return trine_lent_ok(m, off, len) ? TRAP_READONLY : TRAP_SPAN;
    /* no object has length 0 (sizes are 1..65534), and a length-0
     * reference is what reached the size-class arithmetic below with size 0
     * and underflowed it into a write outside the region. Refused first. */
    if (len == 0) return TRAP_SPAN;
    uint32_t base = off - TRINE_HDR_SZ;
    uint64_t h = hdr_read(m, base);

    if (TH_GEN(h) != TR_GEN(ref)) return TRAP_GEN;   /* stale or double free */
    /* The same epoch check every access makes (it was missing here): a
     * zeroed header, memory nothing was allocated in, has epoch 0, which no
     * live object carries. */
    if (TH_EPOCH(h) != m->epoch[TH_DISC(h)]) return TRAP_EPOCH;
    if (TH_DISC(h) != TRINE_DISC_POOL) return TRAP_FREE;  /* arena: use reset */
    if (h & TH_STATIC) return TRAP_FREE;       /* a data item lives forever */
    /* Freeing a SLICE would return the wrong base to the free list, so a
     * reference whose span is not the whole object is refused. Recomputing the
     * base by rounding would silently accept a
     * reference that no longer denotes the allocation. */
    if (len != TH_SIZE(h)) return TRAP_FREE;

#ifndef TRINE_JIT_CTL_SHARED_NOGEN     /* K49: CONTROL ONLY when defined, in both engines */
    uint32_t gen = (TH_GEN(h) + 1u) & 0xFFFFu;
#else
    uint32_t gen = TH_GEN(h);
#endif
    if (gen == 0) gen = 1;      /* 0 is reserved so a zeroed header is never
                                 * a valid generation */
    uint32_t cls = (TH_SIZE(h) + TRINE_POOL_GRAN - 1u) / TRINE_POOL_GRAN - 1u;
    /* the link written below needs the class's room, not just the
     * reference's span: a forged one-byte header at the top of memory put it
     * three bytes past the region. */
    if (!pool_block_ok(m, base, (cls + 1u) * TRINE_POOL_GRAN)) return TRAP_FREE;
    hdr_write(m, base, TH_MAKE(gen, TRINE_POOL_EPOCH, TH_SIZE(h), TRINE_DISC_POOL));
    /* joins the ring after the newest, pointing at the oldest. */
    uint32_t tail = m->free_tail[cls];
    if (tail == 0) link_set(m, base, base);
    else { link_set(m, base, link_get(m, tail)); link_set(m, tail, base); }
    m->free_tail[cls] = base;
    return 0;
}

void trine_reset(TrineMem *m)
{
    m->arena_cur = 0;
    m->resets++;                /* what trine_vm_resets reports */
    uint32_t e = m->epoch[TRINE_DISC_ARENA] + 1u;
    /* Wrap skips 0 because no live epoch may be 0: a zeroed header must fail the epoch check, and an arena
     * object's generation IS its epoch, where 0 is reserved. */
    m->epoch[TRINE_DISC_ARENA] = (e & 0xFFFFu) ? (e & 0xFFFFu) : 1u;
}

/* ---- host data ---------------------------------------------------------
 * See trine.h. These are the supported way for a host to move bytes across the
 * boundary; the unsupported way is forging a reference, which produces one with
 * the wrong generation or epoch and silently defeats every check above. */
int trine_host_put(TrineVM *vm, const void *data, uint32_t len, int64_t *out_ref)
{
    if (!vm || !out_ref || len == 0) return TRAP_ALLOC;
    int64_t ref;
    int t = trine_alloc_arena(&vm->mem, len, &ref);
    if (t) return t;
    /* Through the ordinary deref, so a host copy is bounded by the same span
     * check a guest store would be -- not by trusting the length twice. */
    uint8_t *p;
    if ((t = trine_deref(&vm->mem, ref, 0, len, &p))) return t;
    if (data) memcpy(p, data, len);
    *out_ref = ref;
    return 0;
}

/* see trine_int.h. The checks in deref's order, on the lent bytes: the range, readonly for a write (unless
 * the lend is writable), the span, then the header's generation and epoch. */
#if defined(__GNUC__)
__attribute__((cold, noinline))
#endif
int trine_deref_lent(const TrineMem *m, int64_t ref, uint64_t imm, uint32_t width, uint8_t **out, int write)
{
    uint32_t off = TR_OFF(ref), len = TR_LEN(ref);
    if (!trine_lent_ok(m, off, len)) return TRAP_SPAN;
#ifndef TRINE_LEND_CTL_WRITABLE   /* CONTROL ONLY when defined: writes reach lent bytes; test_lend must fail */
    if (write && !m->lent_wend) return TRAP_READONLY;
#else
    (void)write;
#endif
    if (imm + width > len) return TRAP_SPAN;
    const uint8_t *p = m->lent + (off - TRINE_BORROWED_BASE);
    uint64_t h;
    memcpy(&h, p - TRINE_HDR_SZ, sizeof h);
    if (TH_GEN(h) != TR_GEN(ref)) return TRAP_GEN;
    if (TH_EPOCH(h) != m->epoch[TH_DISC(h)]) return TRAP_EPOCH;
    *out = (uint8_t *)(uintptr_t)(p + imm);   /* written through only for a writable lend */
    return 0;
}

static int host_get(const TrineVM *vm, int64_t ref, void **out, uint32_t *out_len, int write)
{
    if (!vm || !out) return TRAP_SPAN;
    uint32_t len = TR_LEN(ref);
    uint8_t *p;
    int t = trine_deref_rw(&vm->mem, ref, 0, len, &p, write);
    if (t) return t;
    *out = p;
    if (out_len) *out_len = len;
    return 0;
}

int trine_host_get(const TrineVM *vm, int64_t ref, void **out, uint32_t *out_len)
{
    return host_get(vm, ref, out, out_len, 0);
}

/* the check a store makes, for a host that writes through the pointer. A reference into
 * a read-only lend is TRAP_READONLY here, where trine_host_get resolves it. */
int trine_host_get_w(TrineVM *vm, int64_t ref, void **out, uint32_t *out_len)
{
#ifndef TRINE_HOSTW_CTL_READ   /* CONTROL ONLY when defined: the load's check; test_lendhost must fail */
    return host_get(vm, ref, out, out_len, 1);
#else
    return host_get(vm, ref, out, out_len, 0);
#endif
}

/* The JIT: the checked memory templates, the cache slots and their guards, the stores' checks. */
#include "jit_x64.h"

#ifdef TJIT_X64

/* LIFE: the header's load, the generation and the epoch compares. SPAN: the bound of a fixed offset. INDEX:
 * the bound of a computed offset (emit_xbound, emit_xbound_hoisted). TRINE_JIT_UNSAFE_BENCH is all three. The
 * region compare stays in every one: it is also how lent memory is found. */
#ifdef TRINE_JIT_UNSAFE_BENCH
#define TRINE_JIT_UNSAFE_LIFE
#define TRINE_JIT_UNSAFE_SPAN
#define TRINE_JIT_UNSAFE_INDEX
#endif

/* ---- b: the checked memory templates ----
 * The SAME four compares trine_deref runs, emitted inline. There is no unchecked native path and no "trusted"
 * fast lane. */

/* a region check (jbe over) whose failure takes the lent detour above. Out of line only: every check in a
 * region goes there, and every deref is in a region. */
static void check_region(Emit *e, unsigned lent, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    int before = e->tc ? e->ntc : 0;
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);
    if (e->tc && e->ntc > before) e->tc[e->ntc - 1].lent = (uint8_t)lent;
}

/* The deref check, inline: the SAME four compares trine_deref runs.
 *
 *   in   RAX = reference, R11 = byte offset (unsigned)
 *   out  R9  = final address
 *   clobbers RAX(kept), RCX, RDX, R8, R9, R10, R11
 *
 * R10 holds `off` from start to finish; the generation and epoch comparisons
 * use RCX/RDX precisely so it survives — an earlier draft reused R10 for the
 * generation and would have addressed memory with it. */
/* `spanned` when emit_xbound ran just before. R8 then already holds len, and its two compares (k <= len,
 * len - k >= width) imply this check's k + width <= len, so the extraction and the compare are left out. */
void emit_deref_s(Emit *e, uint32_t width, int write, int spanned, uint32_t pc, uint32_t blk,
                         size_t *efix, int *nefix)
{
    e8(e,0x41); e8(e,0x89); e8(e,0xC2);              /* mov r10d, eax       */
    if (!spanned) {
        e8(e,0x49); e8(e,0x89); e8(e,0xC0);              /* mov r8, rax         */
        e8(e,0x49); e8(e,0xC1); e8(e,0xE8); e8(e,32);    /* shr r8, 32          */
        e8(e,0x45); e8(e,0x0F); e8(e,0xB7); e8(e,0xC0);  /* movzx r8d, r8w      */
    }

    /* region — this is the compare that bounds a FORGED reference against real
     * memory; the span check below uses `len` from the reference itself. */
    e8(e,0x45); e8(e,0x8D); e8(e,0x4A); e8(e,0xF8);  /* lea r9d,[r10-8]     */
    e8(e,0x4D); e8(e,0x01); e8(e,0xC1);              /* add r9, r8          */
    e8(e,0x4C); e8(e,0x3B); e8(e,0x4F); e8(e,JC_LIMIT); /* cmp r9,[rdi+8]   */
    check_region(e, write ? LENT_WRITE : LENT_READ, pc, blk, efix, nefix);

#ifndef TRINE_JIT_UNSAFE_SPAN   /* MEASUREMENT ONLY when defined (the top of this file says what) */
    /* span */
    if (!spanned) {
        e8(e,0x4D); e8(e,0x89); e8(e,0xD9);              /* mov r9, r11         */
        e8(e,0x49); e8(e,0x83); e8(e,0xC1); e8(e,width); /* add r9, width       */
        e8(e,0x4D); e8(e,0x39); e8(e,0xC1);              /* cmp r9, r8          */
        check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);   /* jbe over       */
    }
#else
    (void)width;
#endif

    /* header load */
    e8(e,0x4C); e8(e,0x8B); e8(e,0x4F); e8(e,JC_MEM);/* mov r9, [rdi+0]     */
#ifndef TRINE_JIT_UNSAFE_LIFE   /* MEASUREMENT ONLY when defined */
    e8(e,0x4F); e8(e,0x8B); e8(e,0x44); e8(e,0x11); e8(e,0xF8);
                                                      /* mov r8,[r9+r10-8]  */
    /* generation (compared at 16 bits, no zero-extension) */
    e8(e,0x48); e8(e,0x89); e8(e,0xC2);              /* mov rdx, rax        */
    e8(e,0x48); e8(e,0xC1); e8(e,0xEA); e8(e,48);    /* shr rdx, 48         */
    EB(e, 0x66,0x44,0x39,0xC2);                      /* cmp dx, r8w         */
    check_or_trap(e, 0x84, TRAP_GEN, pc, blk, efix, nefix);    /* je over        */

    /* epoch — branchless index into ctx->epoch[disc] (a 32-bit shift leaves bits 16-31 alone) */
    EB(e, 0x44,0x89,0xC1);                           /* mov ecx, r8d        */
    EB(e, 0xC1,0xE9,16);                             /* shr ecx, 16         */
    e8(e,0x4C); e8(e,0x89); e8(e,0xC2);              /* mov rdx, r8         */
    e8(e,0x48); e8(e,0xC1); e8(e,0xEA); e8(e,48);    /* shr rdx, 48         */
    e8(e,0x83); e8(e,0xE2); e8(e,0x01);              /* and edx, 1          */
    e8(e,0x3B); e8(e,0x4C); e8(e,0x97); e8(e,JC_EPOCH); /* cmp ecx,[rdi+rdx*4+16] */
    check_or_trap(e, 0x84, TRAP_EPOCH, pc, blk, efix, nefix);  /* je over        */
#endif

    /* address = mem + off + offset */
    e8(e,0x4D); e8(e,0x01); e8(e,0xD1);              /* add r9, r10         */
    e8(e,0x4D); e8(e,0x01); e8(e,0xD9);              /* add r9, r11         */
}
void emit_deref(Emit *e, uint32_t width, int write, uint32_t pc, uint32_t blk,
                       size_t *efix, int *nefix)
{ emit_deref_s(e, width, write, 0, pc, blk, efix, nefix); }

/* one of copy's two references, checked as the interpreter does: ldx's two-compare span test at width
 * n, then the region, the generation and the epoch (trine_deref's own `k + n <= len` is implied by the first).
 *
 *   in   RAX = reference, R11 = offset k (unsigned), RDX = n
 *   out  the address (memory + off + k) in R9 (out_rax = 0, a read) or RAX (1, a write; 2, a read);
 *        RDX kept, and R9 when out_rax
 *   clobbers RAX, RCX, R8, R10 */
void emit_copy_ref(Emit *e, int out_rax, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    EB(e, 0x48,0x89,0xC1,                   /* mov rcx, rax        */
          0x48,0xC1,0xE9,32,                /* shr rcx, 32         */
          0x0F,0xB7,0xC9);                  /* movzx ecx, cx   len */
#ifndef TRINE_JIT_UNSAFE_SPAN               /* MEASUREMENT ONLY when defined */
    EB(e, 0x49,0x39,0xCB);                  /* cmp r11, rcx        */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);   /* jbe over: k <= len */
    EB(e, 0x49,0x89,0xC8,                   /* mov r8, rcx         */
          0x4D,0x29,0xD8,                   /* sub r8, r11         */
          0x49,0x39,0xD0);                  /* cmp r8, rdx         */
    check_or_trap(e, 0x83, TRAP_SPAN, pc, blk, efix, nefix);   /* jae over: len - k >= n */
#endif
    EB(e, 0x41,0x89,0xC2,                   /* mov r10d, eax   off */
          0x45,0x8D,0x42,0xF8,              /* lea r8d,[r10-8]     */
          0x49,0x01,0xC8,                   /* add r8, rcx         */
          0x4C,0x3B,0x47,JC_LIMIT);         /* cmp r8,[rdi+8]      */
    check_region(e, LENT_COPY | (out_rax == 1 ? LENT_WRITE : LENT_READ), pc, blk, efix, nefix);   /* jbe over: region */
#ifndef TRINE_JIT_UNSAFE_LIFE               /* MEASUREMENT ONLY when defined */
    EB(e, 0x4C,0x8B,0x47,JC_MEM,            /* mov r8, [rdi+0]     */
          0x4F,0x8B,0x44,0x10,0xF8,         /* mov r8,[r8+r10-8]: header */
          0x48,0x89,0xC1,                   /* mov rcx, rax        */
          0x48,0xC1,0xE9,48,                /* shr rcx, 48         */
          0x66,0x44,0x39,0xC1);             /* cmp cx, r8w         */
    check_or_trap(e, 0x84, TRAP_GEN, pc, blk, efix, nefix);    /* je over: generation */
    EB(e, 0x4C,0x89,0xC0,                   /* mov rax, r8         */
          0x48,0xC1,0xE8,48,                /* shr rax, 48         */
          0x83,0xE0,0x01,                   /* and eax, 1     disc */
          0x4C,0x89,0xC1,                   /* mov rcx, r8         */
          0x48,0xC1,0xE9,16,                /* shr rcx, 16         */
          0x0F,0xB7,0xC9,                   /* movzx ecx, cx       */
          0x3B,0x4C,0x87,JC_EPOCH);         /* cmp ecx,[rdi+rax*4+16] */
    check_or_trap(e, 0x84, TRAP_EPOCH, pc, blk, efix, nefix);  /* je over: epoch */
#endif
    if (out_rax)
        EB(e, 0x48,0x8B,0x47,JC_MEM,        /* mov rax, [rdi+0]    */
              0x4C,0x01,0xD0,               /* add rax, r10        */
              0x4C,0x01,0xD8);              /* add rax, r11        */
    else
        EB(e, 0x4C,0x8B,0x4F,JC_MEM,        /* mov r9, [rdi+0]     */
              0x4D,0x01,0xD1,               /* add r9, r10         */
              0x4D,0x01,0xD9);              /* add r9, r11         */
}

/* ---- c: the register-offset bound ----
 * ldx/stx add ONE check the immediate forms do not need, because the offset is
 * a runtime value and cannot be proved at load: */
void emit_xbound(Emit *e, uint32_t width, uint32_t pc, uint32_t blk,
                        size_t *efix, int *nefix)
{
    e8(e,0x49); e8(e,0x89); e8(e,0xC0);              /* mov r8, rax         */
    e8(e,0x49); e8(e,0xC1); e8(e,0xE8); e8(e,32);    /* shr r8, 32          */
    e8(e,0x45); e8(e,0x0F); e8(e,0xB7); e8(e,0xC0);  /* movzx r8d, r8w  len */
#ifdef TRINE_JIT_UNSAFE_INDEX   /* MEASUREMENT ONLY: no bound; R8 keeps len for the region compare */
    (void)width; (void)pc; (void)blk; (void)efix; (void)nefix;
    return;
#endif
    e8(e,0x4D); e8(e,0x39); e8(e,0xC3);              /* cmp r11, r8         */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);   /* jbe over  */
#ifndef TRINE_JIT_CTL_TIGHT_NOBOUND   /* CONTROL ONLY when defined: the tail compare left out (the only one) */
    e8(e,0x4D); e8(e,0x89); e8(e,0xC1);              /* mov r9, r8          */
    e8(e,0x4D); e8(e,0x29); e8(e,0xD9);              /* sub r9, r11         */
    e8(e,0x49); e8(e,0x83); e8(e,0xF9); e8(e,width); /* cmp r9, width       */
    check_or_trap(e, 0x83, TRAP_SPAN, pc, blk, efix, nefix);   /* jae over  */
#else
    (void)width;
#endif
}

/* The same bound, for a reference whose four compares are already hoisted to
 * the door. The reference is re-read only for its `len`: that is one L1 hit on
 * the hot register file, against the ~25 instructions the full check costs.
 *
 *   out  RDX = k (the index, for the addressed mov the caller emits)
 *   clobbers RAX, RDX */
void emit_xbound_hoisted(Emit *e, unsigned ref, unsigned idx,
                                uint32_t width, uint32_t pc, uint32_t blk,
                                size_t *efix, int *nefix)
{
    ld_to(e, 2, idx);                                /* mov rdx, k          */
#ifdef TRINE_JIT_UNSAFE_INDEX   /* MEASUREMENT ONLY: no bound, the index alone */
    (void)ref; (void)width; (void)pc; (void)blk; (void)efix; (void)nefix;
    return;
#endif
    ld_a(e, ref);                                    /* mov rax, ref        */
    e8(e,0x48); e8(e,0xC1); e8(e,0xE8); e8(e,32);    /* shr rax, 32         */
    e8(e,0x0F); e8(e,0xB7); e8(e,0xC0);              /* movzx eax, ax   len */
    e8(e,0x48); e8(e,0x39); e8(e,0xC2);              /* cmp rdx, rax        */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);   /* jbe over  */
    e8(e,0x48); e8(e,0x29); e8(e,0xD0);              /* sub rax, rdx        */
    e8(e,0x48); e8(e,0x83); e8(e,0xF8); e8(e,width); /* cmp rax, width      */
    check_or_trap(e, 0x83, TRAP_SPAN, pc, blk, efix, nefix);   /* jae over  */
}

/* ---- hoisting: the check as a DEOPTIMISATION GUARD ----
 * In a loop over one reference, `off`, `len`, the header, the generation and the epoch are all loop-invariant
 * — only the byte offset moves. */

/* mov rax, [R12/13/14 + disp32]  and  mov [R12/13/14 + disp32], rax */
void cache_ld(Emit *e, int slot, uint32_t disp)
{
    e8(e,0x49); e8(e,0x8B);
    if (slot == 0) { e8(e,0x84); e8(e,0x24); }
    else if (slot == 1) e8(e,0x85);
    else e8(e,0x86);
    e32(e,disp);
}
void cache_st(Emit *e, int slot, uint32_t disp)
{
    e8(e,0x49); e8(e,0x89);
    if (slot == 0) { e8(e,0x84); e8(e,0x24); }
    else if (slot == 1) e8(e,0x85);
    else e8(e,0x86);
    e32(e,disp);
}
/* The indexed forms, for ldx/stx once the reference itself is hoisted:
 * [R12/13/14 + rdx] with rax as the register operand. R13 needs mod=01 with a
 * zero disp8, because mod=00 with base=101 encodes disp32-no-base.
 *
 * Loads sign-extend into rax (movsx r64,r/m8 and r/m16, movsxd r64,r/m32) and stores write al/ax/eax — the
 * semantics ld.N and st.N define, so the interpreter and this template agree by construction. At width 8 the
 * bytes are exactly the pre-Phase-22 ones. */
static void xsib(Emit *e, int slot)
{
    if (slot == 0)      { e8(e,0x04); e8(e,0x14); }
    else if (slot == 1) { e8(e,0x44); e8(e,0x15); e8(e,0x00); }
    else                { e8(e,0x04); e8(e,0x16); }
}
void cache_ldx(Emit *e, int slot, uint32_t width)
{
    switch (width) {
    case 1:  e8(e,0x49); e8(e,0x0F); e8(e,0xBE); break;  /* movsx  rax, byte  */
    case 2:  e8(e,0x49); e8(e,0x0F); e8(e,0xBF); break;  /* movsx  rax, word  */
    case 4:  e8(e,0x49); e8(e,0x63);             break;  /* movsxd rax, dword */
    default: e8(e,0x49); e8(e,0x8B);             break;  /* mov    rax, qword */
    }
    xsib(e, slot);
}
void cache_stx(Emit *e, int slot, uint32_t width)
{
    switch (width) {
    case 1:  e8(e,0x41); e8(e,0x88);             break;  /* mov [..], al      */
    case 2:  e8(e,0x66); e8(e,0x41); e8(e,0x89); break;  /* mov [..], ax      */
    case 4:  e8(e,0x41); e8(e,0x89);             break;  /* mov [..], eax     */
    default: e8(e,0x49); e8(e,0x89);             break;  /* mov [..], rax     */
    }
    xsib(e, slot);
}
/* rax = [r9] (sign-extended) and [r9] = rax, at a width — the unhoisted
 * templates' final access, after emit_deref has left the address in r9. */
void r9_ld(Emit *e, uint32_t width)
{
    switch (width) {
    case 1:  e8(e,0x49); e8(e,0x0F); e8(e,0xBE); e8(e,0x01); break;
    case 2:  e8(e,0x49); e8(e,0x0F); e8(e,0xBF); e8(e,0x01); break;
    case 4:  e8(e,0x49); e8(e,0x63); e8(e,0x01);             break;
    default: e8(e,0x49); e8(e,0x8B); e8(e,0x01);             break;
    }
}
void r9_st(Emit *e, uint32_t width)
{
    switch (width) {
    case 1:  e8(e,0x41); e8(e,0x88); e8(e,0x01);             break;
    case 2:  e8(e,0x66); e8(e,0x41); e8(e,0x89); e8(e,0x01); break;
    case 4:  e8(e,0x41); e8(e,0x89); e8(e,0x01);             break;
    default: e8(e,0x49); e8(e,0x89); e8(e,0x01);             break;
    }
}

/* mov R12/13/14, r9 */
static void cache_set(Emit *e, int slot)
{ e8(e,0x4D); e8(e,0x89); e8(e, slot == 0 ? 0xCC : slot == 1 ? 0xCD : 0xCE); }

#ifdef TRINE_JIT_COUNT_GUARD   /* MEASUREMENT ONLY: jit_x64.h says what is counted and printed */
#include <stdio.h>
typedef struct GuardSite { struct GuardSite *next; uint32_t pc, reg, span; uint64_t n[4], shortest; } GuardSite;
static GuardSite *g_sites;            /* never freed: the compiled code holds their addresses */
static uint64_t *g_count, *g_short;   /* for the bail being emitted: its counter; a span failure's shortest object */
static void guard_report(void)
{
    for (GuardSite *g = g_sites; g; g = g->next) {
        if (!(g->n[0] | g->n[1] | g->n[2] | g->n[3])) continue;
        fprintf(stderr, "guard-fail %u %u %u %llu %llu ", g->pc, g->reg, g->span,
                (unsigned long long)g->n[0], (unsigned long long)g->n[1]);
        if (g->n[1]) fprintf(stderr, "%llu", (unsigned long long)g->shortest); else fputs("-", stderr);
        fprintf(stderr, " %llu %llu\n", (unsigned long long)g->n[2], (unsigned long long)g->n[3]);
    }
}
static GuardSite *guard_site(uint32_t pc, unsigned reg, uint32_t span)
{
    GuardSite *g = g_sites;
    while (g && !(g->pc == pc && g->reg == reg && g->span == span)) g = g->next;
    if (g || !(g = calloc(1, sizeof *g))) return g;
    if (!g_sites) atexit(guard_report);
    g->pc = pc; g->reg = reg; g->span = span; g->shortest = UINT64_MAX; g->next = g_sites; g_sites = g;
    return g;
}
/* The next guard_or_bail books its failure under reason K: 0 region, 1 span, 2 generation, 3 epoch. */
#ifdef TRINE_JIT_COUNT_GUARD_SWAP
#define GUARD_REASON(G, K) do { g_count = (G) ? &(G)->n[(K) == 1 ? 2 : (K)] : NULL; g_short = NULL; } while (0)
#else
#define GUARD_REASON(G, K) do { g_count = (G) ? &(G)->n[K] : NULL; \
                                g_short = (G) && (K) == 1 ? &(G)->shortest : NULL; } while (0)
#endif
#else
#define GUARD_REASON(G, K) ((void)0)
#endif

/* One guard comparison: branch OVER an inline BAIL block.
 *
 * The bail does NOT set ctx->trap. It returns the entry pc with R15 still zero
 * (the prologue just cleared it and no body instruction has run), so the
 * interpreter resumes at exactly the point the region was entered, having
 * counted nothing — and then reproduces whatever the guard was worried about,
 * at the right instruction, with the right step count.
 *
 * where entry_pc is a door of the region and the region has a twin (jit.c), the failure goes on there instead,
 * at entry_pc's door: the same place, in code that guards nothing. The driver aims the jump. */
static void guard_or_bail(Emit *e, unsigned cc_over, uint32_t entry_pc,
                          size_t *efix, int *nefix)
{
    e8(e,0x0F); e8(e,cc_over); size_t over = e->n; e32(e,0);
#ifdef TRINE_JIT_COUNT_GUARD   /* MEASUREMENT ONLY: rcx is free at a guard's bail; r8 = a span failure's length */
    if (g_count) {
        EB(e, 0x48,0xB9); e64(e, (uint64_t)(uintptr_t)g_count);          /* mov rcx, counter */
        EB(e, 0x48,0xFF,0x01);                                           /* inc qword [rcx]  */
        if (g_short) {
            EB(e, 0x48,0xB9); e64(e, (uint64_t)(uintptr_t)g_short);                      /* mov rcx, shortest */
            EB(e, 0x4C,0x3B,0x01, 0x73,0x03, 0x4C,0x89,0x01);                            /* cmp r8,[rcx]; jae +3; mov [rcx],r8 */
        }
        g_count = g_short = NULL;
    }
#endif
    bail_to(e, entry_pc, efix, nefix);                      /* the twin at entry_pc, or the interpreter */
    if (e->n <= e->cap) {
        int32_t rel = (int32_t)(e->n - (over + 4));
        memcpy(e->b + over, &rel, 4);
    }
}

/* The hoisted check. It reads the register file directly, never an allocated machine register: it runs at a
 * loop's pre-header BEFORE that loop's loads (part 3), in entry stubs, and at same-region calls, none of which is
 * inside an allocated loop, so the file is current. Same four compares as emit_deref, but the span test is
 * against the WIDEST access made with this reference in the region rather than
 * one instruction's offset — if the object covers that, it covers all of them.
 * On success the payload base (mem + off) is parked in a cache register and
 * every access in the body becomes a single addressed mov. */
static void emit_guard(Emit *e, unsigned reg, uint32_t span, int slot, int stored,
                       uint32_t entry_pc, size_t *efix, int *nefix)
{
    LIFE_COUNT(e, 2);                                /* MEASUREMENT ONLY: nothing in the product */
#ifdef TRINE_JIT_COUNT_GUARD
    GuardSite *gs = guard_site(entry_pc, reg, span);
#endif
    e8(e,0x48); e8(e,0x8B); e8(e,0x83); e32(e,RBX_DISP(reg)); /* mov rax,[rbx+reg] */
    e8(e,0x41); e8(e,0x89); e8(e,0xC2);              /* mov r10d, eax       */
    e8(e,0x49); e8(e,0x89); e8(e,0xC0);              /* mov r8, rax         */
    e8(e,0x49); e8(e,0xC1); e8(e,0xE8); e8(e,32);    /* shr r8, 32          */
    e8(e,0x45); e8(e,0x0F); e8(e,0xB7); e8(e,0xC0);  /* movzx r8d, r8w      */

    /* region */
    e8(e,0x45); e8(e,0x8D); e8(e,0x4A); e8(e,0xF8);  /* lea r9d,[r10-8]     */
    e8(e,0x4D); e8(e,0x01); e8(e,0xC1);              /* add r9, r8          */
    e8(e,0x4C); e8(e,0x3B); e8(e,0x4F); e8(e,JC_LIMIT); /* cmp r9,[rdi+8]   */
    {
        /* a reference the region only reads may name lent bytes (trap_exits' detour, inline here: a guard runs once
         * per loop entry). */
        e8(e,0x0F); e8(e,0x86); size_t ok = e->n; e32(e,0);          /* jbe: own memory */
        EB(e, 0x45,0x8D,0x8A,0xF8,0xFF,0xFF,0x7F,                    /* lea r9d,[r10+0x7FFFFFF8] */
              0x4D,0x01,0xC1,                                        /* add r9, r8      */
              0x4C,0x3B,0x4F,stored ? JC_LENT_WEND : JC_LENT_END);   /* cmp r9,[rdi+88 or +104] */
        GUARD_REASON(gs, 0);
        guard_or_bail(e, 0x82, entry_pc, efix, nefix);               /* jb over: lent   */
        EB(e, 0x4C,0x03,0x57,JC_LDELTA);                             /* add r10,[rdi+96] */
        patch_here(e, ok);
    }

#ifndef TRINE_JIT_UNSAFE_SPAN   /* MEASUREMENT ONLY when defined */
    /* span: len >= widest */
    e8(e,0x49); e8(e,0x81); e8(e,0xF8); e32(e,span); /* cmp r8, span        */
    GUARD_REASON(gs, 1);
    guard_or_bail(e, 0x83, entry_pc, efix, nefix);            /* jae over    */
#else
    (void)span;
#endif

    /* header */
    e8(e,0x4C); e8(e,0x8B); e8(e,0x4F); e8(e,JC_MEM);/* mov r9, [rdi+0]     */
#ifndef TRINE_JIT_UNSAFE_LIFE   /* MEASUREMENT ONLY when defined */
    e8(e,0x4F); e8(e,0x8B); e8(e,0x44); e8(e,0x11); e8(e,0xF8);
                                                     /* mov r8,[r9+r10-8]   */
    /* generation */
    e8(e,0x41); e8(e,0x0F); e8(e,0xB7); e8(e,0xC8);  /* movzx ecx, r8w      */
    e8(e,0x48); e8(e,0x89); e8(e,0xC2);              /* mov rdx, rax        */
    e8(e,0x48); e8(e,0xC1); e8(e,0xEA); e8(e,48);    /* shr rdx, 48         */
    e8(e,0x39); e8(e,0xD1);                          /* cmp ecx, edx        */
    GUARD_REASON(gs, 2);
    guard_or_bail(e, 0x84, entry_pc, efix, nefix);            /* je over     */

    /* epoch */
    e8(e,0x4C); e8(e,0x89); e8(e,0xC1);              /* mov rcx, r8         */
    e8(e,0x48); e8(e,0xC1); e8(e,0xE9); e8(e,16);    /* shr rcx, 16         */
    e8(e,0x0F); e8(e,0xB7); e8(e,0xC9);              /* movzx ecx, cx       */
    e8(e,0x4C); e8(e,0x89); e8(e,0xC2);              /* mov rdx, r8         */
    e8(e,0x48); e8(e,0xC1); e8(e,0xEA); e8(e,48);    /* shr rdx, 48         */
    e8(e,0x83); e8(e,0xE2); e8(e,0x01);              /* and edx, 1          */
    e8(e,0x3B); e8(e,0x4C); e8(e,0x97); e8(e,JC_EPOCH); /* cmp ecx,[rdi+rdx*4+16] */
    GUARD_REASON(gs, 3);
    guard_or_bail(e, 0x84, entry_pc, efix, nefix);            /* je over     */
#endif

    e8(e,0x4D); e8(e,0x01); e8(e,0xD1);              /* add r9, r10         */
    cache_set(e, slot);
}

/* bail if a store through one cached reference could reach the
 * other's header. `xr` was just guarded and `yr` is already live; a store
 * through either stays inside [off, off + len) of that reference (fixed offsets
 * are bounded by the guard, indexed ones by the per-access check), and a header
 * is the 8 bytes below `off`. Both offsets are >= 8: their guards checked. */
static void emit_alias_guard(Emit *e, unsigned xr, unsigned yr, int x_stored, int y_stored,
                             uint32_t entry_pc, size_t *efix, int *nefix)
{
    e8(e,0x48); e8(e,0x8B); e8(e,0x83); e32(e,RBX_DISP(xr)); /* mov rax,[rbx+x] */
    e8(e,0x41); e8(e,0x89); e8(e,0xC2);              /* mov r10d, eax: X.off */
    e8(e,0x49); e8(e,0x89); e8(e,0xC0);              /* mov r8, rax          */
    e8(e,0x49); e8(e,0xC1); e8(e,0xE8); e8(e,32);    /* shr r8, 32           */
    e8(e,0x45); e8(e,0x0F); e8(e,0xB7); e8(e,0xC0);  /* movzx r8d, r8w: X.len */
    e8(e,0x48); e8(e,0x8B); e8(e,0x83); e32(e,RBX_DISP(yr)); /* mov rax,[rbx+y] */
    e8(e,0x41); e8(e,0x89); e8(e,0xC3);              /* mov r11d, eax: Y.off */
    e8(e,0x48); e8(e,0x89); e8(e,0xC2);              /* mov rdx, rax         */
    e8(e,0x48); e8(e,0xC1); e8(e,0xEA); e8(e,32);    /* shr rdx, 32          */
    e8(e,0x0F); e8(e,0xB7); e8(e,0xD2);              /* movzx edx, dx: Y.len */
    for (int side = 0; side < 2; side++) {
        /* side 0: X's header inside Y's span (Y stored through);
         * side 1: Y's header inside X's span (X stored through).
         * Overlap iff low.off < high.off && high.off - 8 < low.off + low.len. */
        if (side == 0 ? !y_stored : !x_stored) continue;
        if (side == 0) { e8(e,0x4D); e8(e,0x39); e8(e,0xD3); }       /* cmp r11, r10 */
        else           { e8(e,0x4D); e8(e,0x39); e8(e,0xDA); }       /* cmp r10, r11 */
        e8(e,0x0F); e8(e,0x83); size_t skip = e->n; e32(e,0);         /* jae: no overlap */
        if (side == 0) {
            e8(e,0x49); e8(e,0x8D); e8(e,0x0C); e8(e,0x13);           /* lea rcx,[r11+rdx] */
            e8(e,0x49); e8(e,0x8D); e8(e,0x42); e8(e,0xF8);           /* lea rax,[r10-8]   */
        } else {
            e8(e,0x4B); e8(e,0x8D); e8(e,0x0C); e8(e,0x02);           /* lea rcx,[r10+r8]  */
            e8(e,0x49); e8(e,0x8D); e8(e,0x43); e8(e,0xF8);           /* lea rax,[r11-8]   */
        }
        e8(e,0x48); e8(e,0x39); e8(e,0xC8);                           /* cmp rax, rcx      */
        guard_or_bail(e, 0x83, entry_pc, efix, nefix);                /* jae over: clear   */
        if (e->n <= e->cap) {
            int32_t rel = (int32_t)(e->n - (skip + 4));
            memcpy(e->b + skip, &rel, 4);
        }
    }
}

/* A guard, then its alias checks against every slot in `live` (a bitmask of slots whose cached base is already
 * established here). `stored` has a bit for each slot whose reference is stored through in the region. `wneed`
 * has one for each slot a hoisted store through which can be reached from here before the next check of it;
 * only those must name memory a store may write (own memory or a writable lend). A read-only lend read here,
 * and written through elsewhere in the region, left the region at every door. */
void emit_guard_set(Emit *e, const CacheSlot *cache, int k, uint32_t live, uint32_t stored, uint32_t wneed,
                           uint32_t entry_pc, size_t *efix, int *nefix)
{
#ifdef TRINE_JIT_CTL_LEND_NOWNEED   /* CONTROL ONLY when defined: no guard asks for writable memory */
    wneed = 0;
#endif
    PROF_MARK(e, entry_pc, 'G');
    emit_guard(e, cache[k].reg, cache[k].span, k, (int)(wneed >> k & 1u), entry_pc, efix, nefix);
    for (int j = 0; j < JIT_NCACHE; j++)
        if (j != k && (live >> j & 1u) && ((stored >> k | stored >> j) & 1u))
            emit_alias_guard(e, cache[k].reg, cache[j].reg, (int)(stored >> k & 1u),
                             (int)(stored >> j & 1u), entry_pc, efix, nefix);
    PROF_END(e);
}

/* Expects rdx = the frame index; restores what that frame saved and clears its record. Preserves rcx and rdx;
 * uses rax and r8-r11. */
/* The restore itself: eax = the frame's range word, not 0; r8 = the save area. */
static void restore_work(Emit *e)
{
    e8(e,0x66); e8(e,0x41); e8(e,0xC7); e8(e,0x84); e8(e,0x50); e32(e,SAVE_RANGE);
    e8(e,0x00); e8(e,0x00);          /* mov word [r8+rdx*2+range], 0 */
    e8(e,0x44); e8(e,0x0F); e8(e,0xB6); e8(e,0xC8);  /* movzx r9d, al  (a) */
    e8(e,0xC1); e8(e,0xE8); e8(e,0x08);              /* shr eax, 8     (n) */
    e8(e,0x45); e8(e,0x8B); e8(e,0x10);              /* mov r10d, [r8] (sp)*/
    e8(e,0x41); e8(e,0x29); e8(e,0xC2);              /* sub r10d, eax      */
    e8(e,0x45); e8(e,0x89); e8(e,0x10);              /* mov [r8], r10d     */
    e8(e,0x4E); e8(e,0x8D); e8(e,0x0C); e8(e,0xCB);  /* lea r9,[rbx+r9*8]  */
    e8(e,0x4F); e8(e,0x8D); e8(e,0x94); e8(e,0xD0); e32(e,SAVE_VAL);
                                     /* lea r10,[r8+r10*8+val]     */
    size_t loop = e->n;
    e8(e,0x4D); e8(e,0x8B); e8(e,0x1A);              /* mov r11, [r10]     */
    e8(e,0x4D); e8(e,0x89); e8(e,0x19);              /* mov [r9], r11      */
    e8(e,0x49); e8(e,0x83); e8(e,0xC2); e8(e,0x08);  /* add r10, 8         */
    e8(e,0x49); e8(e,0x83); e8(e,0xC1); e8(e,0x08);  /* add r9, 8          */
    e8(e,0xFF); e8(e,0xC8);                          /* dec eax            */
    e8(e,0x0F); e8(e,0x85); e32(e,(uint32_t)(int32_t)(loop - (e->n + 4)));
                                                     /* jnz loop           */
}

void emit_restore(Emit *e)
{
    e8(e,0x4C); e8(e,0x8B); e8(e,0x47); e8(e,JC_SAVE); /* mov r8,[rdi+save] */
    e8(e,0x4D); e8(e,0x85); e8(e,0xC0);              /* test r8, r8        */
    e8(e,0x0F); e8(e,0x84); size_t nr1 = e->n; e32(e,0); /* jz none        */
    e8(e,0x41); e8(e,0x0F); e8(e,0xB7); e8(e,0x84); e8(e,0x50); e32(e,SAVE_RANGE);
                                     /* movzx eax, word [r8+rdx*2+range] */
    e8(e,0x85); e8(e,0xC0);                          /* test eax, eax      */
    e8(e,0x0F); e8(e,0x84); size_t nr2 = e->n; e32(e,0); /* jz none        */
    restore_work(e);
    if (e->n <= e->cap) {
        int32_t rel = (int32_t)(e->n - (nr1 + 4)); memcpy(e->b + nr1, &rel, 4);
        rel = (int32_t)(e->n - (nr2 + 4));         memcpy(e->b + nr2, &rel, 4);
    }
}

/* the same restore for a ret, its work out of line: a frame that saved nothing, the common one, falls
 * through both tests where emit_restore jumps over the work. *cold is the rel32 of the jump taken by a frame that
 * saved; emit_restore_cold, after the region's exits, lands it on the work and jumps back to *back. Same registers
 * as emit_restore. */
void emit_restore_hot(Emit *e, size_t *cold, size_t *back)
{
    e8(e,0x4C); e8(e,0x8B); e8(e,0x47); e8(e,JC_SAVE); /* mov r8,[rdi+save] */
    e8(e,0x4D); e8(e,0x85); e8(e,0xC0);              /* test r8, r8        */
    e8(e,0x0F); e8(e,0x84); size_t nr1 = e->n; e32(e,0); /* jz none        */
    e8(e,0x41); e8(e,0x0F); e8(e,0xB7); e8(e,0x84); e8(e,0x50); e32(e,SAVE_RANGE);
                                     /* movzx eax, word [r8+rdx*2+range] */
    e8(e,0x85); e8(e,0xC0);                          /* test eax, eax      */
    e8(e,0x0F); e8(e,0x85); *cold = e->n; e32(e,0);  /* jnz the work, out of line */
    *back = e->n;
    if (e->n <= e->cap) { int32_t rel = (int32_t)(e->n - (nr1 + 4)); memcpy(e->b + nr1, &rel, 4); }
}

void emit_restore_cold(Emit *e, size_t cold, size_t back)
{
    if (e->n <= e->cap) { int32_t rel = (int32_t)(e->n - (cold + 4)); memcpy(e->b + cold, &rel, 4); }
    restore_work(e);
    e8(e,0xE9); e32(e,(uint32_t)(int32_t)(back - (e->n + 4)));   /* jmp back */
}

/* after a check inside an allocated loop, the loop's registers it clobbered (rcx, rdx, r8-r11), from the
 * file. The check's caller wrote the loop back first, so the file is current. */
void ra_reload(Emit *e, const RegMap *m)
{
    for (unsigned r = 0; r < TRINE_NREG; r++)
        if ((m->live >> r & 1u) && (RA_DEREF >> (unsigned)m->m[r] & 1u)) ld_file(e, (unsigned)m->m[r], r);
}

/* the store rule's replacement. After a store through a reference that is NOT cached (R9 = the address,
 * `width` bytes), leave for the interpreter at pc (the next instruction) if the bytes touch the header of a slot in
 * `live`: the 8 bytes below its base. Overlap if and only if address + width + 7 - base, unsigned, is below
 * width + 7. A hit is a bail (code 0), out of line, counting `blk`: the interpreter's next use of that reference
 * reads the new header and traps where it would have. Clobbers RAX. */
void store_check(Emit *e, uint32_t width, uint32_t live, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    for (int k = 0; k < JIT_NCACHE; k++) {
        if (!(live >> k & 1u)) continue;
        EB(e, 0x49,0x8D,0x41,(uint8_t)(width + 7),                    /* lea rax,[r9+width+7] */
              0x4C,0x29,(uint8_t)(k == 0 ? 0xE0 : k == 1 ? 0xE8 : 0xF0), /* sub rax, R12/13/14 */
              0x48,0x83,0xF8,(uint8_t)(width + 7));                   /* cmp rax, width+7     */
        check_or_trap(e, 0x83, 0, pc, blk, efix, nefix);              /* jae: clear           */
    }
}
/* The same after copy: RAX = the destination's address, RDX = n. Clobbers RCX and R8. */
void copy_check(Emit *e, uint32_t live, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    for (int k = 0; k < JIT_NCACHE; k++) {
        if (!(live >> k & 1u)) continue;
        EB(e, 0x4C,0x8D,0x44,0x10,0x07,                               /* lea r8,[rax+rdx+7]   */
              0x4D,0x29,(uint8_t)(k == 0 ? 0xE0 : k == 1 ? 0xE8 : 0xF0), /* sub r8, R12/13/14  */
              0x48,0x8D,0x4A,0x07,                                    /* lea rcx,[rdx+7]      */
              0x49,0x39,0xC8);                                        /* cmp r8, rcx          */
        check_or_trap(e, 0x83, 0, pc, blk, efix, nefix);              /* jae: clear           */
    }
}

#endif

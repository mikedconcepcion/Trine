/* The JIT: the allocator's templates, alloc.arena, reset, alloc.pool and free. Each mirrors its function in
 * mem.c; the arena's and the pool's words are reached through the context's pointer (JC_ARENA), never a copy. */
#include "jit_x64.h"

#ifdef TJIT_X64

/* ---- alloc.arena ----
 * As trine_alloc_arena (mem.c) and the interpreter's case: a size of 0, below 0 or above 65,534 traps alloc;
 * need = 8 + the size rounded up to 8; past pool_cur traps alloc. The arena's words are reached through the
 * context's pointer (JC_ARENA), never a copy.
 *
 *   in   the size in guest register b
 *   out  RAX = the new reference
 *   clobbers RCX, RDX, R8-R11 */
void emit_alloca(Emit *e, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    ld_a(e, b);                                                     /* rax = the size          */
    EB(e, 0x48,0x8D,0x50,0xFF, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ - 1);   /* lea rdx,[rax-1]; cmp rdx, 65533 */
    check_or_trap(e, 0x86, TRAP_ALLOC, pc, blk, efix, nefix);       /* jbe over: 1..65,534     */
    EB(e, 0x4C,0x8B,0x47,JC_ARENA,                                  /* mov r8, [rdi+arena]     */
          0x45,0x8B,0x08,                                           /* mov r9d, [r8]: the base */
          0x48,0x8D,0x50,0x0F, 0x48,0x83,0xE2,0xF8,                 /* rdx = (size + 15) & -8: need */
          0x4D,0x8D,0x14,0x11,                                      /* lea r10, [r9+rdx]: the new top */
          0x45,0x8B,0x58,0x04);                                     /* mov r11d, [r8+4]: pool_cur */
#ifdef TRINE_JIT_CTL_ARENA_LIMIT   /* CONTROL ONLY when defined: an object may reach 8 bytes into the pool */
    EB(e, 0x49,0x83,0xC3,8);                                        /* add r11, 8              */
#endif
    EB(e, 0x4D,0x39,0xDA);                                          /* cmp r10, r11            */
    check_or_trap(e, 0x86, TRAP_ALLOC, pc, blk, efix, nefix);       /* jbe over                */
    EB(e, 0x45,0x89,0x10);                                          /* mov [r8], r10d          */
#ifndef TRINE_JIT_CTL_ARENA_NOZERO
    EB(e, 0x41,0x8B,0x48,0x08,                                      /* mov ecx, [r8+8]: arena_hi */
          0x49,0x8D,0x51,0x08,                                      /* lea rdx, [r9+8]: the payload */
          0x48,0x39,0xCA, 0x73);                                    /* cmp rdx, rcx; jae: clean */
    size_t clean = e->n; e8(e, 0);
    EB(e, 0x4D,0x89,0xD3,                                           /* mov r11, r10: the new top */
          0x49,0x39,0xCB, 0x4C,0x0F,0x47,0xD9,                      /* cmp r11, rcx; cmova r11, rcx: the end */
          0x48,0x8B,0x0F, 0x48,0x01,0xCA, 0x49,0x01,0xCB,           /* rcx = memory; rdx, r11 += it */
          0x48,0xC7,0x02,0,0,0,0, 0x48,0x83,0xC2,8,                 /* z: mov qword [rdx], 0; add rdx, 8 */
          0x4C,0x39,0xDA, 0x72,0xF0);                               /* cmp rdx, r11; jb z (at least one word) */
    if (e->n <= e->cap) e->b[clean] = (uint8_t)(e->n - (clean + 1));   /* jae: here */
#endif
#ifndef TRINE_JIT_CTL_ARENA_NOHI   /* CONTROL ONLY when defined: arena_hi not raised */
    EB(e, 0x41,0x8B,0x48,0x08, 0x49,0x39,0xCA, 0x76,4,              /* mov ecx,[r8+8]; cmp r10, rcx; jbe +4 */
          0x45,0x89,0x50,0x08);                                     /* mov [r8+8], r10d: arena_hi */
#endif
    EB(e, 0x8B,0x57,JC_EPOCH + 4,                                   /* mov edx, [rdi+epoch+4]: the arena's */
          0x48,0x89,0xD1, 0x48,0xC1,0xE1,16, 0x48,0x09,0xD1,        /* rcx = ep << 16 | ep     */
          0x49,0x89,0xC3, 0x49,0xC1,0xE3,32, 0x4C,0x09,0xD9,        /* rcx |= size << 32       */
          0x48,0x0F,0xBA,0xE9,48,                                   /* bts rcx, 48: the arena's */
          0x4C,0x8B,0x1F, 0x4B,0x89,0x0C,0x0B,                      /* mov r11,[rdi]; mov [r11+r9], rcx: the header */
          0x4D,0x8D,0x49,0x08, 0x48,0xC1,0xE0,32, 0x4C,0x09,0xC8,   /* rax = size << 32 | base + 8 */
          0x48,0xC1,0xE2,48, 0x48,0x09,0xD0);                       /* rax |= ep << 48         */
}

/* ---- reset ----
 * As trine_reset (mem.c): arena_cur = 0, resets + 1, the arena's epoch + 1 skipping 0, written to the VM's and to
 * the context's copy (compiled derefs and alloc.arena read that). The caller runs pc + 1's door guards after it.
 *   clobbers RAX, R8 */
void emit_reset(Emit *e)
{
    EB(e, 0x4C,0x8B,0x47,JC_ARENA,                                  /* mov r8, [rdi+arena]     */
          0x41,0xC7,0x00,0,0,0,0,                                   /* mov dword [r8], 0: arena_cur */
          0x49,0xFF,0x40,24,                                        /* inc qword [r8+24]: resets */
          0x41,0x8B,0x40,16,                                        /* mov eax, [r8+16]: the epoch */
          0xFF,0xC0, 0x0F,0xB7,0xC0, 0x85,0xC0);                    /* inc eax; movzx eax, ax; test eax, eax
                                                                     * (movzx sets no flags) */
#ifndef TRINE_JIT_CTL_RESET_WRAP0  /* CONTROL ONLY when defined: the wrap lands on 0 */
    EB(e, 0x75,5, 0xB8,1,0,0,0);                                    /* jnz +5; mov eax, 1      */
#endif
    EB(e, 0x41,0x89,0x40,16);                                       /* mov [r8+16], eax        */
#ifndef TRINE_JIT_CTL_RESET_NOCTX  /* CONTROL ONLY when defined: the context's copy left stale */
    EB(e, 0x89,0x47,JC_EPOCH + 4);                                  /* mov [rdi+epoch+4], eax  */
#endif
}

/* Rel8 and rel32 forward jumps, patched to land here. */
static void here8(Emit *e, size_t at) { if (e->n <= e->cap) e->b[at] = (uint8_t)(e->n - (at + 1)); }

/* ---- alloc.pool ----
 * As trine_alloc_pool (mem.c): the size checked whole (1..65,534, else alloc); class = (size - 1) >> 4, capacity
 * (class + 1) * 16. A free block (the class's ring tail links to the oldest) must lie in the pool's part of memory,
 * 8-aligned, with room for its class, or the ring is emptied and the allocation traps alloc; it is unlinked, keeps
 * the generation free gave it, and its payload's whole words are zeroed. Else the pool grows down (need = 8 +
 * capacity, never below the arena's top, else alloc), generation 1, and the part of the payload below arena_hi
 * (bytes the arena wrote before a reset) is zeroed: 1.0.0 returned them. Header gen | 1 << 16 | size << 32.
 *   in   the size in guest register b
 *   out  RAX = the new reference
 *   clobbers RCX, RDX, R8-R11 */
void emit_allocp(Emit *e, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    ld_a(e, b);                                                     /* rax = the size          */
    EB(e, 0x48,0x8D,0x50,0xFF, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ - 1);   /* lea rdx,[rax-1]; cmp rdx, 65533 */
    check_or_trap(e, 0x86, TRAP_ALLOC, pc, blk, efix, nefix);       /* jbe over: 1..65,534     */
    EB(e, 0x48,0xC1,0xEA,4,                                         /* shr rdx, 4: the class   */
          0x4C,0x8B,0x47,JC_ARENA,                                  /* mov r8, [rdi+arena]     */
          0x49,0x89,0xD2, 0x49,0xFF,0xC2, 0x49,0xC1,0xE2,4,         /* r10 = (class + 1) << 4: the capacity */
          0x49,0x8D,0x54,0x90,32,                                   /* lea rdx, [r8+rdx*4+32]: &free_tail[class] */
          0x44,0x8B,0x0A, 0x45,0x85,0xC9,                           /* mov r9d, [rdx]: the tail; test r9d, r9d */
          0x0F,0x84);                                               /* jz bump                 */
    size_t to_bump = e->n; e32(e, 0);
    /* ---- reuse: the oldest, link(tail) ---- */
    EB(e, 0x4C,0x8B,0x1F);                                          /* mov r11, [rdi]: memory  */
#ifndef TRINE_JIT_CTL_POOL_LIFO    /* CONTROL ONLY when defined: the newest block (the tail) taken, not the oldest */
    EB(e, 0x43,0x8B,0x4C,0x0B,8);                                   /* mov ecx, [r11+r9+8]: the base */
#else
    EB(e, 0x44,0x89,0xC9);                                          /* mov ecx, r9d            */
#endif
    EB(e, 0xF6,0xC1,7, 0x75);                                       /* test cl, 7; jnz poison  */
    size_t p1 = e->n; e8(e, 0);
    EB(e, 0x41,0x3B,0x48,4, 0x72);                                  /* cmp ecx, [r8+4]; jb poison: below pool_cur */
    size_t p2 = e->n; e8(e, 0);
    EB(e, 0x4E,0x8D,0x54,0x11,8,                                    /* lea r10, [rcx+r10+8]    */
          0x45,0x8B,0x58,0xF0, 0x4D,0x39,0xDA,                      /* mov r11d, [r8-16]: n_mem; cmp r10, r11 */
          0x0F,0x86);                                               /* jbe ok                  */
    size_t to_ok = e->n; e32(e, 0);
    here8(e, p1); here8(e, p2);
    EB(e, 0xC7,0x02,0,0,0,0, 0x39,0xC0);                            /* poison: the ring emptied; cmp eax, eax */
    check_or_trap(e, 0x85, TRAP_ALLOC, pc, blk, efix, nefix);       /* always: alloc           */
    patch_here(e, to_ok);
    EB(e, 0x44,0x39,0xC9, 0x75,8,                                   /* cmp ecx, r9d; jne unlink */
          0xC7,0x02,0,0,0,0, 0xEB,13,                               /* the only one: the ring emptied; jmp read */
          0x4C,0x8B,0x1F, 0x45,0x8B,0x54,0x0B,8,                    /* unlink: r10d = link(base) */
          0x47,0x89,0x54,0x0B,8,                                    /* link(tail) = r10d        */
          0x4C,0x8B,0x1F, 0x45,0x0F,0xB7,0x0C,0x0B);                /* read: r9d = the header's generation */
#if !defined(TRINE_JIT_CTL_POOL_NOZERO) && !defined(TRINE_JIT_CTL_SHARED_NOZERO) /* CONTROL ONLY: reused payload left */
    EB(e, 0x4C,0x8D,0x50,7, 0x49,0xC1,0xEA,3,                       /* r10 = (size + 7) >> 3: words */
          0x49,0x8D,0x54,0x0B,8,                                    /* lea rdx, [r11+rcx+8]    */
          0x48,0xC7,0x02,0,0,0,0, 0x48,0x83,0xC2,8,                 /* z: mov qword [rdx], 0; add rdx, 8 */
          0x49,0xFF,0xCA, 0x75,0xF0);                               /* dec r10; jnz z (at least one) */
#endif
    EB(e, 0xE9); size_t to_hdr = e->n; e32(e, 0);                   /* jmp header              */
    /* ---- bump: the pool grows down ---- */
    patch_here(e, to_bump);
    EB(e, 0x41,0x8B,0x48,4, 0x49,0x83,0xC2,8, 0x4C,0x29,0xD1);      /* ecx = pool_cur; r10 = need; rcx -= need */
    check_or_trap(e, 0x83, TRAP_ALLOC, pc, blk, efix, nefix);       /* jae over: pool_cur >= need */
    EB(e, 0x45,0x8B,0x18, 0x4C,0x39,0xD9);                          /* mov r11d, [r8]; cmp rcx, r11 */
    check_or_trap(e, 0x83, TRAP_ALLOC, pc, blk, efix, nefix);       /* jae over: not below the arena */
    EB(e, 0x41,0x89,0x48,4, 0x41,0xB9,1,0,0,0);                     /* pool_cur = the base; r9d = 1 */
#ifndef TRINE_JIT_CTL_SHARED_NOZERO   /* K48: CONTROL ONLY when defined, in both engines: 1.0.0 again */
    EB(e, 0x41,0x8B,0x50,8, 0x4C,0x8D,0x51,8,                       /* edx = arena_hi; r10 = the payload */
          0x49,0x39,0xD2, 0x73);                                    /* cmp r10, rdx; jae: clean */
    size_t clean = e->n; e8(e, 0);
    EB(e, 0x4C,0x8D,0x58,7, 0x49,0x83,0xE3,0xF8, 0x4D,0x01,0xD3,    /* r11 = r10 + round8(size): its end */
          0x49,0x39,0xD3, 0x4C,0x0F,0x47,0xDA,                      /* cmp r11, rdx; cmova r11, rdx */
          0x48,0x8B,0x17, 0x49,0x01,0xD2, 0x49,0x01,0xD3,           /* rdx = memory; r10, r11 += it */
          0x49,0xC7,0x02,0,0,0,0, 0x49,0x83,0xC2,8,                 /* z: mov qword [r10], 0; add r10, 8 */
          0x4D,0x39,0xDA, 0x72,0xF0);                               /* cmp r10, r11; jb z       */
    here8(e, clean);
#endif
    /* ---- the header and the reference ---- */
    patch_here(e, to_hdr);
    EB(e, 0x48,0x89,0xC2, 0x48,0xC1,0xE2,32, 0x4C,0x09,0xCA,        /* rdx = size << 32 | gen  */
          0x48,0x0F,0xBA,0xEA,16,                                   /* bts rdx, 16: the pool's epoch */
          0x4C,0x8B,0x1F, 0x49,0x89,0x14,0x0B,                      /* mov [memory + base], rdx */
          0x48,0xC1,0xE0,32, 0x4C,0x8D,0x51,8, 0x4C,0x09,0xD0,      /* rax = size << 32 | base + 8 */
          0x49,0xC1,0xE1,48, 0x4C,0x09,0xC8);                       /* rax |= gen << 48        */
}

/* ---- free ----
 * As trine_free_ref (mem.c), its traps in its order: the region bound (readonly if the reference lies in the lent
 * bytes, writable or not, else span); a length of 0, span; the header's generation, gen; its epoch against its
 * kind's, epoch; an arena object or a data item, a length other than the object's size, or a block outside the
 * pool's rules, free (14). Then the generation + 1 (skipping 0) in a new header, and the block joins its class's
 * ring after the newest, pointing at the oldest. The caller runs pc + 1's door guards after it.
 *   in   the reference in guest register a
 *   clobbers RAX, RCX, RDX, R8-R11 */
void emit_free(Emit *e, unsigned a, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    ld_a(e, a);                                                     /* rax = the reference     */
    EB(e, 0x41,0x89,0xC2,                                           /* mov r10d, eax: the offset */
          0x49,0x89,0xC0, 0x49,0xC1,0xE8,32, 0x45,0x0F,0xB7,0xC0,   /* r8 = the length         */
          0x45,0x8D,0x4A,0xF8, 0x4D,0x01,0xC1,                      /* r9 = (u32)(off - 8) + len */
          0x4C,0x3B,0x4F,JC_LIMIT, 0x0F,0x86);                      /* cmp r9, [rdi+limit]; jbe in */
    size_t in = e->n; e32(e, 0);
    EB(e, 0x45,0x8D,0x8A,0xF8,0xFF,0xFF,0x7F, 0x4D,0x01,0xC1,       /* r9 = (u32)(off - (2^31 + 8)) + len */
          0x4C,0x3B,0x4F,JC_LENT_END);                              /* cmp r9, [rdi+lent_end]  */
    check_or_trap(e, 0x82, TRAP_SPAN, pc, blk, efix, nefix);        /* jb over: in the lent bytes */
    EB(e, 0x39,0xC0);                                               /* cmp eax, eax            */
    check_or_trap(e, 0x85, TRAP_READONLY, pc, blk, efix, nefix);    /* always: readonly        */
    patch_here(e, in);
    EB(e, 0x4D,0x85,0xC0);                                          /* test r8, r8             */
    check_or_trap(e, 0x85, TRAP_SPAN, pc, blk, efix, nefix);        /* jnz over: length 0 is span */
    EB(e, 0x4C,0x8B,0x1F, 0x4B,0x8B,0x54,0x13,0xF8,                 /* rdx = the header        */
          0x48,0x89,0xC1, 0x48,0xC1,0xE9,48, 0x66,0x39,0xD1);       /* cmp the generations     */
    check_or_trap(e, 0x84, TRAP_GEN, pc, blk, efix, nefix);
    EB(e, 0x48,0x89,0xD1, 0x48,0xC1,0xE9,48, 0x83,0xE1,1,           /* rcx = the header's kind */
          0x8B,0x4C,0x8F,JC_EPOCH,                                  /* ecx = epoch[kind]       */
          0x49,0x89,0xD1, 0x49,0xC1,0xE9,16, 0x66,0x41,0x39,0xC9);  /* cmp the header's epoch, cx */
    check_or_trap(e, 0x84, TRAP_EPOCH, pc, blk, efix, nefix);
    EB(e, 0x48,0x89,0xD1, 0x48,0xC1,0xE9,48);                       /* rcx = bits 48 and up    */
#ifndef TRINE_JIT_CTL_FREE_NOSTATIC  /* CONTROL ONLY when defined: a data item (the static bit) may be freed */
    EB(e, 0xF6,0xC1,3);                                             /* test cl, 3: arena or static */
#else
    EB(e, 0xF6,0xC1,1);                                             /* test cl, 1              */
#endif
    check_or_trap(e, 0x84, TRAP_FREE, pc, blk, efix, nefix);
    EB(e, 0x48,0x89,0xD1, 0x48,0xC1,0xE9,32, 0x66,0x44,0x39,0xC1);  /* cmp the header's size, r8w */
    check_or_trap(e, 0x84, TRAP_FREE, pc, blk, efix, nefix);
#ifndef TRINE_JIT_CTL_SHARED_NOGEN    /* K49: CONTROL ONLY when defined, in both engines */
    EB(e, 0x44,0x0F,0xB7,0xCA, 0x41,0xFF,0xC1, 0x45,0x0F,0xB7,0xC9); /* r9d = (gen + 1) & 0xFFFF */
#else
    EB(e, 0x44,0x0F,0xB7,0xCA);
#endif
    EB(e, 0x45,0x85,0xC9, 0x75,6, 0x41,0xB9,1,0,0,0,                /* skipping 0              */
          0x49,0x8D,0x52,0xF8, 0xF6,0xC2,7);                        /* rdx = the base; test dl, 7 */
    check_or_trap(e, 0x84, TRAP_FREE, pc, blk, efix, nefix);        /* 8-aligned               */
    EB(e, 0x4C,0x8B,0x5F,JC_ARENA, 0x41,0x3B,0x53,4);               /* r11 = arena; cmp edx, pool_cur */
    check_or_trap(e, 0x83, TRAP_FREE, pc, blk, efix, nefix);        /* jae over: in the pool   */
    EB(e, 0x49,0x8D,0x40,0xFF, 0x48,0xC1,0xE8,4, 0x48,0x89,0xC1,    /* rcx = the class         */
          0x48,0xFF,0xC0, 0x48,0xC1,0xE0,4, 0x4C,0x01,0xD0,         /* rax = off + capacity    */
          0x45,0x8B,0x53,0xF0, 0x4C,0x39,0xD0);                     /* cmp rax, n_mem          */
    check_or_trap(e, 0x86, TRAP_FREE, pc, blk, efix, nefix);        /* jbe over: room for its class */
    EB(e, 0x4C,0x89,0xC0, 0x48,0xC1,0xE0,32, 0x4C,0x09,0xC8,        /* rax = size << 32 | new gen */
          0x48,0x0F,0xBA,0xE8,16,                                   /* bts rax, 16: the pool's epoch */
          0x4C,0x8B,0x17, 0x49,0x89,0x04,0x12,                      /* mov [memory + base], rax */
          0x49,0x8D,0x4C,0x8B,32,                                   /* rcx = &free_tail[class] */
          0x44,0x8B,0x09, 0x45,0x85,0xC9, 0x75,7,                   /* r9d = the tail; jnz: a ring */
          0x41,0x89,0x54,0x12,8, 0xEB,15,                           /* alone: link(base) = base */
          0x43,0x8B,0x44,0x0A,8, 0x41,0x89,0x44,0x12,8,             /* link(base) = link(tail) */
          0x43,0x89,0x54,0x0A,8,                                    /* link(tail) = base       */
          0x89,0x11);                                               /* free_tail[class] = base */
}

#endif

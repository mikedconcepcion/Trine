# tools/jitgen/vgroup.s: vgroup.f64's loops, the machine code both compilers hold as data.
# Assembled once by tools/jitgen/gen_vgroup.py (GNU as, Intel syntax) into src/jit_vgroup.h and
# src/jit/vgroupb.tasm; neither compiler encodes these bytes by hand, and a build needs no assembler.
# Position-independent: every jump is inside the block. SSE2 only. No call, no return: the block is entered
# at its first byte and left at its last.
#
# Two blocks: `alias` (the table's bytes against the two spans') and `rows` (the loops).
#
# alias   in   rax the table, rdx its bytes, r8 a span's bytes, xmm2 the keys, xmm3 the values
#         out  ecx = 1 if the table's bytes overlap the keys' or the values', else 0; ZF set as ecx is 0
#         clobbers r9, r10
#
# rows    in   rax the table, r9 the keys, r10 the values, rdx n, r8 the op (0..3), r11 the slots;
#              [rsp] the least key, [rsp+8] the first row's number, [rsp+16] the groups
#         out  rax the rows taken, [rsp+16] the groups, r11 the table
#         clobbers rcx, rdx, r8, r9, r10, xmm0, xmm1
#
# In `rows`: r9 the row's key, rdx the values less the keys, r11 the table, r10 the slot of the run (0: none),
# eax its rows, xmm0 its aggregate. Its frame, four pushed here below the caller's three:
        .intel_syntax noprefix
        .set LIST, 0            # the table + 16 * slots: the list of slots first met
        .set SLOTS, 8
        .set KEND, 16
        .set KSTART, 24
        .set LEAST, 32
        .set FIRST, 40
        .set GROUPS, 48
        .text

alias_begin:
        xor     ecx, ecx
        test    r8, r8
        jz      9f                              # no row: no overlap
        test    rdx, rdx
        jz      9f                              # no slot: none
        movq    r9, xmm2
        lea     r10, [r9 + r8]
        cmp     rax, r10
        jae     1f                              # the table starts at or past the keys' end
        lea     r10, [rax + rdx]
        cmp     r9, r10
        jb      8f                              # and the keys start below the table's end: they overlap
1:      movq    r9, xmm3
        lea     r10, [r9 + r8]
        cmp     rax, r10
        jae     9f
        lea     r10, [rax + rdx]
        cmp     r9, r10
        jae     9f
8:      mov     ecx, 1
9:      test    ecx, ecx
alias_end:

# the aggregate's step for a row of the run: xmm0 = xmm0 op the row's value
.macro STEP op, nan
  .if \op == 1
        addsd   xmm0, qword ptr [r9 + rdx]
        ucomisd xmm0, xmm0
        jp      \nan                            # a NaN: the canonical one (out of the adds' path)
  .elseif \op == 2
        movsd   xmm1, qword ptr [r9 + rdx]
        minsd   xmm1, xmm0                      # the value if it is below; else, and with a NaN, the aggregate
        movapd  xmm0, xmm1
  .elseif \op == 3
        movsd   xmm1, qword ptr [r9 + rdx]
        maxsd   xmm1, xmm0
        movapd  xmm0, xmm1
  .endif
.endm

.macro LOOP op
top\op:
        cmp     r9, [rsp + KEND]
        jae     done
        cvttsd2si r8, qword ptr [r9]            # the key as a 64-bit integer (a NaN, a magnitude too great: -2^63)
        xorps   xmm1, xmm1
        cvtsi2sd xmm1, r8
        movq    rcx, xmm1
        cmp     rcx, [r9]
        jne     done                            # converted back its bits differ: not a whole number
        sub     r8, [rsp + LEAST]
        cmp     r8, [rsp + SLOTS]
        jae     done                            # not a slot of the table
        shl     r8, 4
        add     r8, r11                         # the slot
        cmp     r8, r10
        jne     change\op
same\op:
        add     eax, 1
        jz      wrap\op                         # 2^32 rows: the slot reads as never met (below)
        STEP    \op, nan\op
        add     r9, 8
        jmp     top\op
change\op:
        test    r10, r10
        jz      1f
        mov     [r10], eax                      # the run that ends: its rows and its aggregate
store\op:
        movsd   [r10 + 8], xmm0
1:      mov     r10, r8
        mov     eax, [r10]
        movsd   xmm0, qword ptr [r10 + 8]
        test    eax, eax
        jnz     same\op
        mov     rcx, r9                         # a slot first met: its first row,
        sub     rcx, [rsp + KSTART]
        shr     rcx, 3
        add     rcx, [rsp + FIRST]
        mov     [r10 + 4], ecx
        mov     rcx, [rsp + GROUPS]             # its place in the list, if the list has room,
        cmp     rcx, [rsp + SLOTS]
        jae     2f
        sub     r8, r11
        shr     r8, 4
        mov     rax, [rsp + LIST]
        mov     [rax + rcx*4], r8d
        xor     eax, eax
2:      add     qword ptr [rsp + GROUPS], 1     # one group more,
  .if \op >= 2
        movsd   xmm0, qword ptr [r9 + rdx]      # and for the least and the greatest its first value as it is
  .endif
        jmp     same\op
  .if \op == 1
nan\op:
        movabs  r8, 0x7FF8000000000000
        movq    xmm0, r8
        add     r9, 8
        jmp     top\op
  .endif
wrap\op:                                        # the rows wrapped to 0: this row's step, then the run is stored and
  .if \op == 1                                  # ended, so the next row reads rows 0 from the table as the
        addsd   xmm0, qword ptr [r9 + rdx]      # interpreter does
        ucomisd xmm0, xmm0
        jnp     3f
        movabs  r8, 0x7FF8000000000000
        movq    xmm0, r8
3:
  .else
        STEP    \op, 0
  .endif
        mov     [r10], eax
        movsd   [r10 + 8], xmm0
        xor     r10d, r10d
        add     r9, 8
        jmp     top\op
.endm

rows_begin:
        push    r9                              # KSTART
        lea     rcx, [r9 + rdx*8]
        push    rcx                             # KEND
        push    r11                             # SLOTS
        shl     r11, 4
        add     r11, rax
        push    r11                             # LIST
        mov     r11, rax                        # the table
        sub     r10, r9
        mov     rdx, r10                        # the values less the keys
        xor     r10d, r10d                      # no run yet
        xor     eax, eax
        xorps   xmm0, xmm0
        cmp     r8, 1
        jb      top0
        je      top1
        cmp     r8, 3
        jb      top2
        jmp     top3
        LOOP    0
        LOOP    1
        LOOP    2
        LOOP    3
done:
        test    r10, r10
        jz      1f
        mov     [r10], eax
        movsd   [r10 + 8], xmm0
1:      mov     rax, r9
        sub     rax, [rsp + KSTART]
        shr     rax, 3                          # the rows taken
        add     rsp, 32
rows_end:

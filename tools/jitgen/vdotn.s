# tools/jitgen/vdotn.s: vdot2n.f32x16's two blocks, assembled once by gen_vdotn.py into
# src/jit_vdotn.h (the compiler in C) and src/jit/vdotnb.tasm (the compiler written in Trine): the same bytes.
# The wrapper (jit_span.c's emit_vdotn, vdotn.tasm) has checked the counts and the three references before
# either runs; between the two it traps verb-alias on the first's answer. Neither block can trap. Only a machine
# with AVX2 and FMA is given this code (jit.c's native_able); elsewhere the interpreter runs the instruction.
#
# alias   in   rax the destination's address, rdx its bytes (16n), r8 d (a row's elements),
#              xmm2 the rows' address, xmm3 y's address, xmm4 the rows' bytes (4nd)
#         out  ZF set when the destination's bytes lie apart from the rows' and from y's (a span of no bytes
#              overlaps nothing); everything it was given as it came
#         clobbers rcx, r9, r10
# rows    in   the same, and rcx n (the rows)
#         out  rax and rdx as they came; r15 more by the extra steps, (4nd + 28) / 32 = ceil(nd / 8)
#         clobbers rcx, r8-r11, ymm0-ymm5; 16 bytes of stack while it runs
# A row is vdot2.f32x16's: two sums of 8 lanes each for x.y and two for x.x, fused, 16 elements a turn; then
# T = A + B and its eight lanes added from lane 0 up; then the elements past the last 16, one at a time, a
# product and a sum each (two roundings); then each sum widened to binary64, a NaN the canonical one.
        .intel_syntax noprefix
        .text

alias_begin:
        test    rdx, rdx
        jz      9f                              # no destination bytes
        movq    r9, xmm2
        movq    r10, xmm4
        test    r10, r10
        jz      2f                              # rows of no bytes
        lea     rcx, [r9 + r10]
        cmp     rax, rcx
        jae     2f
        lea     rcx, [rax + rdx]
        cmp     r9, rcx
        jae     2f
        test    rsp, rsp                        # over the rows: ZF clear
        jmp     9f
2:      movq    r9, xmm3
        lea     r10, [r8 * 4]
        test    r10, r10
        jz      8f                              # a y of no bytes
        lea     rcx, [r9 + r10]
        cmp     rax, rcx
        jae     8f
        lea     rcx, [rax + rdx]
        cmp     r9, rcx
        jae     8f
        test    rsp, rsp                        # over y: ZF clear
        jmp     9f
8:      xor     ecx, ecx                        # apart: ZF set
9:
alias_end:

.macro  lanes dst, lo, hi, tmp
        vmovaps \dst, \lo
        vpermilps \tmp, \lo, 1
        vaddss  \dst, \dst, \tmp
        vpermilps \tmp, \lo, 2
        vaddss  \dst, \dst, \tmp
        vpermilps \tmp, \lo, 3
        vaddss  \dst, \dst, \tmp
        vaddss  \dst, \dst, \hi
        vpermilps \tmp, \hi, 1
        vaddss  \dst, \dst, \tmp
        vpermilps \tmp, \hi, 2
        vaddss  \dst, \dst, \tmp
        vpermilps \tmp, \hi, 3
        vaddss  \dst, \dst, \tmp
.endm

.macro  wide src, at
        vcvtss2sd \src, \src, \src
        vmovq   rax, \src
        vucomisd \src, \src
        jnp     6f
        movabs  rax, 0x7FF8000000000000
6:      mov     [r11 + \at], rax
.endm

rows_begin:
        movq    r9, xmm4
        add     r9, 28
        shr     r9, 5
        add     r15, r9                         # the extra steps
        test    rcx, rcx
        jz      9f
        push    rax
        push    rdx
        movq    r9, xmm2                        # the row
        movq    r10, xmm3                       # y
        mov     r11, rax                        # the row's 16 bytes
        shl     r8, 2                           # a row's bytes
1:      vxorps  ymm0, ymm0, ymm0
        vxorps  ymm1, ymm1, ymm1
        vxorps  ymm2, ymm2, ymm2
        vxorps  ymm3, ymm3, ymm3
        mov     rax, r10
        mov     rdx, r8
        and     rdx, -64
        jz      3f                              # under 16 elements
        add     rdx, r9
2:      vmovups ymm4, [r9]
        vmovups ymm5, [r9 + 32]
        vfmadd231ps ymm2, ymm4, ymm4
        vfmadd231ps ymm3, ymm5, ymm5
        vfmadd231ps ymm0, ymm4, [rax]
        vfmadd231ps ymm1, ymm5, [rax + 32]
        add     r9, 64
        add     rax, 64
        cmp     r9, rdx
        jb      2b
3:      vaddps  ymm0, ymm0, ymm1                # T
        vextractf128 xmm1, ymm0, 1
        lanes   xmm4, xmm0, xmm1, xmm5          # s
        vaddps  ymm2, ymm2, ymm3                # U
        vextractf128 xmm3, ymm2, 1
        lanes   xmm0, xmm2, xmm3, xmm1          # r
        mov     rdx, r8
        and     edx, 63
        jz      5f
        add     rdx, r9
4:      vmovss  xmm5, [r9]
        vmulss  xmm1, xmm5, [rax]
        vaddss  xmm4, xmm4, xmm1
        vmulss  xmm5, xmm5, xmm5
        vaddss  xmm0, xmm0, xmm5
        add     r9, 4
        add     rax, 4
        cmp     r9, rdx
        jb      4b
5:      wide    xmm4, 0
        wide    xmm0, 8
        add     r11, 16
        dec     rcx
        jnz     1b
        vzeroupper
        pop     rdx
        pop     rax
9:
rows_end:

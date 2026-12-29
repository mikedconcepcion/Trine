# tools/jitgen/span32.s: the loops of vmin.i32, vmax.i32, vsel.i32 and vi2f.i32, assembled once by
# gen_span32.py into src/jit_span32.h (the compiler in C) and src/jit/span32b.tasm (the compiler written in
# Trine): the same bytes. Each has a block for a machine with AVX2 (a vector loop, then the scalar loop for the
# tail) and a scalar block for one without, or under TRINE_NO_SIMD. The wrappers (jit_span.c, span32.tasm) have
# made every check before a block runs: no block can trap. Every block adds the instruction's extra steps,
# (4n + 28) / 32 = ceil(n / 8), to r15.
#
# min, max     in   r9 the first element, rdx 4n (the bytes)
#              out  rax the least or the greatest, sign-extended; of no elements INT64_MAX or INT64_MIN
#              clobbers rcx, rdx, r8, r9, ymm0-ymm3
# sel          in   r9 the first element, rdx 4n, rax the destination's address or 0, r8 lo, r11 hi (64 bits)
#              out  r10 the count, rax as it came, rdx 4 x the count (the bytes written)
#              clobbers rcx, r8, r9, r11, ymm0-ymm5; 16 bytes of stack while it runs
# i2f          in   r9 the first element, rdx 4n, rax the destination's address
#              out  rax as it came, rdx 8n (the bytes written)
#              clobbers rcx, r8, r9, r10, xmm0/ymm0, ymm1
        .intel_syntax noprefix
        .text

.macro  steps reg
        mov     \reg, rdx
        add     \reg, 28
        shr     \reg, 5
        add     r15, \reg
.endm

# ---- vmin.i32, vmax.i32 --------------------------------------------------------------------------------------
.macro  red name, vop, cmov, start, ident, avx
\name\()_begin:
        steps   r8
        movabs  rax, \ident
        test    rdx, rdx
        jz      9f
        mov     rax, \start                     # the 32-bit identity, as a 64-bit number
.if \avx
        mov     rcx, rdx
        and     rcx, -128
        jz      5f                              # under 32 elements
        add     rcx, r9
        vmovd   xmm0, eax
        vpbroadcastd ymm0, xmm0
        vmovdqa ymm1, ymm0
        vmovdqa ymm2, ymm0
        vmovdqa ymm3, ymm0
2:      \vop    ymm0, ymm0, [r9]
        \vop    ymm1, ymm1, [r9+32]
        \vop    ymm2, ymm2, [r9+64]
        \vop    ymm3, ymm3, [r9+96]
        add     r9, 128
        cmp     r9, rcx
        jb      2b
        \vop    ymm0, ymm0, ymm1
        \vop    ymm2, ymm2, ymm3
        \vop    ymm0, ymm0, ymm2
        vextracti128 xmm1, ymm0, 1
        \vop    xmm0, xmm0, xmm1
        vpshufd xmm1, xmm0, 0x4E
        \vop    xmm0, xmm0, xmm1
        vpshufd xmm1, xmm0, 0x55
        \vop    xmm0, xmm0, xmm1
        vmovd   eax, xmm0
        movsxd  rax, eax
        vzeroupper
        and     edx, 127                        # the tail's bytes
.endif
5:      lea     rcx, [r9+rdx]
\name\()_tail:
        cmp     r9, rcx
        jae     9f
6:      movsxd  r8, dword ptr [r9]
        cmp     rax, r8
        \cmov   rax, r8
        add     r9, 4
        cmp     r9, rcx
        jb      6b
9:
\name\()_end:
.endm

        red     min_avx, vpminsd, cmovg, 0x7FFFFFFF, 0x7FFFFFFFFFFFFFFF, 1
        red     max_avx, vpmaxsd, cmovl, -0x80000000, -0x8000000000000000, 1
        red     min_sc,  vpminsd, cmovg, 0x7FFFFFFF, 0x7FFFFFFFFFFFFFFF, 0
        red     max_sc,  vpmaxsd, cmovl, -0x80000000, -0x8000000000000000, 0

# ---- vsel.i32 ------------------------------------------------------------------------------------------------
# The bounds are 64-bit and the elements 32: none passes when lo is above INT32_MAX or hi below INT32_MIN; else
# lo is raised to INT32_MIN and hi lowered to INT32_MAX, and both are compared as 32-bit numbers.
.macro  sel name, avx
\name\()_begin:
        steps   rcx
        xor     r10d, r10d
        cmp     r8, 0x7FFFFFFF
        jg      9f
        cmp     r11, -0x80000000
        jl      9f
\name\()_clamp:
        mov     rcx, -0x80000000
        cmp     r8, rcx
        cmovl   r8, rcx
        mov     ecx, 0x7FFFFFFF
        cmp     r11, rcx
        cmovg   r11, rcx
        push    r11
        push    r8                              # [rsp] lo, [rsp+8] hi
        add     rdx, r9                         # the end
.if \avx
        vmovd   xmm0, r8d
        vpbroadcastd ymm0, xmm0
        vmovd   xmm1, r11d
        vpbroadcastd ymm1, xmm1
.endif
        xor     r11d, r11d                      # the index
.if \avx
2:      lea     r8, [r9+64]
        cmp     r8, rdx
        ja      5f                              # under 16 elements left
        vmovdqu ymm3, [r9]
        vpcmpgtd ymm4, ymm0, ymm3               # lo > x
        vpcmpgtd ymm5, ymm3, ymm1               # x > hi
        vpor    ymm4, ymm4, ymm5
        vmovmskps ecx, ymm4
        vmovdqu ymm3, [r9+32]
        vpcmpgtd ymm4, ymm0, ymm3
        vpcmpgtd ymm5, ymm3, ymm1
        vpor    ymm4, ymm4, ymm5
        vmovmskps r8d, ymm4
        shl     r8d, 8
        or      ecx, r8d
        xor     ecx, 0xFFFF                     # the 16 that pass
        jz      4f
        test    rax, rax
        jz      3f
7:      bsf     r8d, ecx
        add     r8, r11
        mov     [rax+r10*4], r8d
        inc     r10
        lea     r8d, [rcx-1]
        and     ecx, r8d
        jnz     7b
        jmp     4f
3:      popcnt  r8d, ecx
        add     r10, r8
4:      add     r9, 64
        add     r11, 16
        jmp     2b
5:      vzeroupper
.endif
        cmp     r9, rdx
        jae     8f
6:      movsxd  r8, dword ptr [r9]
        cmp     r8, [rsp]
        jl      1f
        cmp     r8, [rsp+8]
        jg      1f
        test    rax, rax
        jz      0f
        mov     [rax+r10*4], r11d
0:      inc     r10
1:      inc     r11
        add     r9, 4
        cmp     r9, rdx
        jb      6b
8:      add     rsp, 16
9:      lea     rdx, [r10*4]
\name\()_end:
.endm

        sel     sel_avx, 1
        sel     sel_sc, 0

# ---- vi2f.i32 ------------------------------------------------------------------------------------------------
.macro  i2f name, avx
\name\()_begin:
        steps   r8
        mov     r10, rax
        lea     rcx, [r9+rdx]                   # the source's end
.if \avx
2:      lea     r8, [r9+32]
        cmp     r8, rcx
        ja      5f                              # under 8 elements left
        vcvtdq2pd ymm0, xmmword ptr [r9]
        vcvtdq2pd ymm1, xmmword ptr [r9+16]
        vmovupd [r10], ymm0
        vmovupd [r10+32], ymm1
        add     r9, 32
        add     r10, 64
        jmp     2b
5:      vzeroupper
.endif
\name\()_tail:
        cmp     r9, rcx
        jae     9f
6:      pxor    xmm0, xmm0
        cvtsi2sd xmm0, dword ptr [r9]
        movsd   [r10], xmm0
        add     r9, 4
        add     r10, 8
        cmp     r9, rcx
        jb      6b
9:      add     rdx, rdx
\name\()_end:
.endm

        i2f     i2f_avx, 1
        i2f     i2f_sc, 0

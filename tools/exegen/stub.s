# tools/exegen/stub.s: the machine code at a Trine executable's entry. `./build.sh exegen` assembles
# it once into src/exe/stubbin.tasm (generated, checked in, as optab.tasm is): the build needs no assembler. The
# code is fixed; what depends on the layout it reads from the table at its end (t_data on), which the builder
# (src/exe/stub.tasm) writes after the code. r13 is .data's address throughout, r15 the import address table's.
#
# It takes P's memory (VirtualAlloc), copies both pools' initial bytes, and enters P: fn(regs, steps, ctx), as
# trine_jit_enter does. At each of P's stops it writes the stop (pc, trap, code, steps, 64 registers) into K's
# k_st and enters K: at its entry the first time, then after the request K last made. K's requests (host N) are
# the stub's services, with K's r1-r8 as arguments and the answer in K's r0 (spaces: 0 K's memory, 1 P's, 2
# .data):
#   3 COPY  r5 bytes from (space r1, offset r2) to (r3, r4)
#   4 the command line (GetCommandLineA) into K's memory at r2, at most r3 bytes: its full length
#   6 RESUME P with r0 = r1, at the word after its stop
#   7 CALL  import r1 (its index in imports.inc), r2-r9 its first eight arguments: the answer, and GetLastError()
#           in K's r1 (K calls the system itself; READ, WRITE and CLOCK were services here before)
#   8 BASE  the address of space r1
# When K halts the process exits with K's r1; any other stop of K's exits with 5. On a processor without what the
# compiled code uses (AVX2, FMA) it says so on standard error and exits with 1 before anything else .
        .intel_syntax noprefix
        .text
        .set CTXP, 0
        .set CTXK, 128
        .set PSTEPS, 33136
        .set PREGS, 33144
        .set KSTEPS, 33664
        .set KREGS, 33672
        .set S, 309248          # +0 the spaces' addresses (K, P, .data)  +24 P's stop  +32 K's next word
        .set CPU1, 0x18801000   # cpuid leaf 1, ecx: bits 12 (FMA), 23 (POPCNT), 27 (OSXSAVE), 28 (AVX)
        .include "imports.inc"  # the import address table, at 0x140001000: I_name, each one's offset in it
        .set ioff, 0
        .macro ioffset n
        .set I_\n, ioff
        .set ioff, ioff + 8
        .endm
        IMPORTS ioffset

start:  sub     rsp, 72                         # 32 for the callee, up to three arguments more, aligned
        movabs  r15, 0x140001000
        cmp     qword ptr [rip + t_need], 0     # what the program's compiled code uses must be here
        je      2f
        xor     eax, eax                        # first: the processor describes itself up to leaf 7
        cpuid
        cmp     eax, 7
        jb      1f
        push    1                               # (push and pop: two bytes less than mov each time)
        pop     rax
        cpuid
        not     ecx
        test    ecx, CPU1                       # FMA, POPCNT, AVX, and OSXSAVE: xgetbv may be asked
        jnz     1f
        xor     ecx, ecx
        xgetbv
        not     eax
        test    al, 6                           # the system keeps the vector registers (XMM and YMM)
        jnz     1f
        push    7
        pop     rax
        xor     ecx, ecx
        cpuid
        test    bl, 0x20                        # AVX2
        jnz     2f
1:      push    -12                             # standard error; exit 1, as trine run when it runs nothing
        pop     rcx
        call    [r15 + I_GetStdHandle]
        mov     rcx, rax
        lea     rdx, [rip + cpumsg]
        push    56                              # cpumsg's length
        pop     r8
        lea     r9, [rsp + 56]
        and     qword ptr [rsp + 32], 0
        call    [r15 + I_WriteFile]
        push    1
        pop     rcx
        call    [r15 + I_ExitProcess]
2:      mov     r13, [rip + t_data]
        xor     ecx, ecx                        # P's memory: VirtualAlloc(0, n_mem, commit | reserve, read-write)
        mov     rdx, [rip + t_pnmem]
        mov     r8d, 0x3000
        mov     r9d, 4
        call    [r15 + I_VirtualAlloc]
        test    rax, rax
        jnz     1f
        mov     ecx, 1                          # none: exit 1, as trine run when a VM is not made
        call    [r15 + I_ExitProcess]
1:      mov     [r13 + CTXP], rax
        mov     [r13 + S + 8], rax
        mov     rdi, rax                        # P's pool
        add     rdi, [rip + t_pcur]
        mov     rsi, [rip + t_ppool]
        mov     rcx, [rip + t_pn]
        rep     movsb
        mov     rax, [r13 + CTXK]               # K's memory, in .data
        mov     [r13 + S], rax
        mov     rdi, rax
        add     rdi, [rip + t_kcur]
        mov     rsi, [rip + t_kpool]
        mov     rcx, [rip + t_kn]
        rep     movsb
        mov     [r13 + S + 16], r13
        mov     rax, [rip + t_kentry]
        mov     [r13 + S + 32], rax
        mov     rax, [rip + t_pentry]

pgo:    mov     ebx, eax                        # P at word eax
        mov     rdx, [rip + t_pent]
        mov     eax, [rdx + rbx*4]
        test    eax, eax
        jz      pback
        add     rax, [rip + t_pcode]
        lea     rcx, [r13 + PREGS]
        lea     rdx, [r13 + PSTEPS]
        lea     r8, [r13 + CTXP]
        call    rax
        mov     eax, eax
        jmp     pstop
pback:  mov     qword ptr [r13 + CTXP + 24], 0  # no compiled code there: a stop with no trap
        mov     eax, ebx
pstop:  mov     [r13 + S + 24], rax             # P's stop, into K's k_st
        mov     rdi, [r13 + S]
        add     rdi, [rip + t_kst]
        mov     [rdi], rax
        mov     eax, [r13 + CTXP + 24]
        mov     [rdi + 8], rax
        mov     eax, [r13 + CTXP + 28]
        mov     [rdi + 16], rax
        add     rdi, 24
        lea     rsi, [r13 + PSTEPS]
        mov     ecx, 65
        rep     movsq
        mov     rax, [r13 + S + 32]

kgo:    mov     ebx, eax                        # K at word eax
        mov     rdx, [rip + t_kent]
        mov     eax, [rdx + rbx*4]
        test    eax, eax
        jz      kback
        add     rax, [rip + t_kcode]
        lea     rcx, [r13 + KREGS]
        lea     rdx, [r13 + KSTEPS]
        lea     r8, [r13 + CTXK]
        call    rax
        mov     ebx, eax
        mov     eax, [r13 + CTXK + 24]
        cmp     eax, 20
        jne     kdone
        mov     eax, [r13 + CTXK + 28]          # K's request
        mov     dword ptr [r13 + CTXK + 24], 0
        lea     r12, [r13 + KREGS]
        cmp     eax, 3
        je      s_copy
        cmp     eax, 4
        je      s_cmd
        cmp     eax, 6
        je      s_resume
        cmp     eax, 7
        je      s_call
        cmp     eax, 8
        je      s_base
kback:  mov     ecx, 5
        jmp     kexit
kdone:  mov     ecx, 5
        cmp     eax, 0xFFFF
        jne     kexit
        mov     ecx, [r13 + KREGS + 8]
kexit:  call    [r15 + I_ExitProcess]
        int3

s_ret:  mov     [r12], rax                      # the answer in K's r0; K again at the next word
        lea     eax, [rbx + 1]
        jmp     kgo

s_call: mov     rax, [r12 + 8]                  # import r1 with r2-r9: Win64's rcx, rdx, r8, r9, then the stack
        mov     r14, [r15 + rax*8]              # (r9, the eighth: ReadDirectoryChangesW takes eight)
        mov     rax, [r12 + 48]
        mov     [rsp + 32], rax
        mov     rax, [r12 + 56]
        mov     [rsp + 40], rax
        mov     rax, [r12 + 64]
        mov     [rsp + 48], rax
        mov     rax, [r12 + 72]
        mov     [rsp + 56], rax
        mov     rcx, [r12 + 16]
        mov     rdx, [r12 + 24]
        mov     r8, [r12 + 32]
        mov     r9, [r12 + 40]
        call    r14
        mov     [r12], rax
        call    [r15 + I_GetLastError]
        mov     eax, eax
        mov     [r12 + 8], rax
        mov     rax, [r12]
        jmp     s_ret

s_base: mov     rax, [r12 + 8]
        mov     rax, [r13 + S + rax*8]
        jmp     s_ret

s_copy: mov     rax, [r12 + 8]
        mov     rsi, [r13 + S + rax*8]
        mov     eax, [r12 + 16]
        add     rsi, rax
        mov     rax, [r12 + 24]
        mov     rdi, [r13 + S + rax*8]
        mov     eax, [r12 + 32]
        add     rdi, rax
        mov     rcx, [r12 + 40]
        rep     movsb
        xor     eax, eax
        jmp     s_ret

s_cmd:  call    [r15 + I_GetCommandLineA]
        mov     rsi, rax
        mov     rdi, rax
        xor     eax, eax
        mov     rcx, -1
        repne   scasb
        not     rcx
        dec     rcx
        mov     rax, rcx
        mov     rcx, [r12 + 24]
        cmp     rcx, rax
        cmova   rcx, rax
        mov     rdi, [r13 + S]
        mov     edx, [r12 + 16]
        add     rdi, rdx
        rep     movsb
        jmp     s_ret

s_resume:
        mov     rax, [r12 + 8]
        mov     [r13 + PREGS], rax
        mov     qword ptr [r13 + CTXP + 24], 0
        lea     eax, [rbx + 1]
        mov     [r13 + S + 32], rax
        mov     rax, [r13 + S + 24]
        inc     eax
        jmp     pgo

cpumsg: .ascii  "trine: this program needs a processor with AVX2 and FMA\n"
        .if . - cpumsg - 56
        .error "cpumsg is not 56 bytes"
        .endif
        .balign 8
t_data:   .quad 0       # .data's address
t_pnmem:  .quad 0       # P's memory's size
t_pcur:   .quad 0       # P's pool's cursor, its initial bytes' address and count
t_ppool:  .quad 0
t_pn:     .quad 0
t_kcur:   .quad 0       # K's
t_kpool:  .quad 0
t_kn:     .quad 0
t_kentry: .quad 0       # K's entry word, P's
t_pentry: .quad 0
t_pent:   .quad 0       # P's entry table's address, its code's less 1
t_pcode:  .quad 0
t_kent:   .quad 0       # K's
t_kcode:  .quad 0
t_kst:    .quad 0       # k_st's offset in K's memory
t_need:   .quad 0       # 1 if P uses an instruction compiled with AVX2 or FMA
          .org start + 1024     # the room pe.tasm and elf.tasm keep for all this: more does not assemble

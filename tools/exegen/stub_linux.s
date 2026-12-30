# tools/exegen/stub_linux.s: the machine code at a Trine executable's entry on Linux, a static ELF at
# 0x140000000. `./build.sh exegen` assembles it into src/exe/stubelf.tasm, as stub.s into stubbin.tasm; the same
# table follows it, and it does what stub.s does with system calls instead of kernel32, calling compiled code with
# the System V convention (rdi, rsi, rdx). K's requests are stub.s's, with these differences:
#   4 the arguments after the program's name, each followed by a 0 byte (K splits them there): the total length
#   7 CALL  system call r1 with r2-r7 as its arguments: the answer (-errno on failure)
# P's memory is mmap's (exit 1 without it); the process ends with exit_group.
        .intel_syntax noprefix
        .text
        .set CTXP, 0
        .set CTXK, 128
        .set PSTEPS, 33136
        .set PREGS, 33144
        .set KSTEPS, 33664
        .set KREGS, 33672
        .set S, 309248          # +0 the spaces' addresses (K, P, .data)  +24 P's stop  +32 K's next word
                                # +40 the stack at the entry: argc, then argv
        .set CPU1, 0x18801000   # cpuid leaf 1, ecx: bits 12 (FMA), 23 (POPCNT), 27 (OSXSAVE), 28 (AVX)

start:  mov     r14, rsp
        and     rsp, -16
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
1:      mov     edi, 2                          # standard error; exit 1, as trine run when it runs nothing
        lea     rsi, [rip + cpumsg]
        mov     edx, 56                         # cpumsg's length
        mov     eax, 1
        syscall
        mov     edi, 1
        mov     eax, 231
        syscall
2:      mov     r13, [rip + t_data]
        mov     [r13 + S + 40], r14
        xor     edi, edi                        # P's memory: mmap(0, n_mem, read | write, private | anonymous)
        mov     rsi, [rip + t_pnmem]
        mov     edx, 3
        mov     r10d, 0x22
        mov     r8, -1
        xor     r9d, r9d
        mov     eax, 9
        syscall
        cmp     rax, -4096
        jb      1f
        mov     edi, 1                          # none: exit 1, as trine run when a VM is not made
        mov     eax, 231
        syscall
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
        lea     rdi, [r13 + PREGS]
        lea     rsi, [r13 + PSTEPS]
        lea     rdx, [r13 + CTXP]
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
        lea     rdi, [r13 + KREGS]
        lea     rsi, [r13 + KSTEPS]
        lea     rdx, [r13 + CTXK]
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
        je      s_args
        cmp     eax, 6
        je      s_resume
        cmp     eax, 7
        je      s_call
        cmp     eax, 8
        je      s_base
kback:  mov     edi, 5
        jmp     kexit
kdone:  mov     edi, 5
        cmp     eax, 0xFFFF
        jne     kexit
        mov     edi, [r13 + KREGS + 8]
kexit:  mov     eax, 231
        syscall
        int3

s_ret:  mov     [r12], rax                      # the answer in K's r0; K again at the next word
        lea     eax, [rbx + 1]
        jmp     kgo

s_call: mov     rax, [r12 + 8]                  # system call r1 with r2-r7: rdi, rsi, rdx, r10, r8, r9
        mov     rdi, [r12 + 16]
        mov     rsi, [r12 + 24]
        mov     rdx, [r12 + 32]
        mov     r10, [r12 + 40]
        mov     r8, [r12 + 48]
        mov     r9, [r12 + 56]
        syscall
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

s_args: mov     r8, [r13 + S + 40]
        mov     r9, [r8]                        # argc
        lea     r10, [r8 + 16]                  # argv + 1
        mov     rdi, [r13 + S]
        mov     edx, [r12 + 16]
        add     rdi, rdx
        mov     r11, [r12 + 24]                 # the room
        xor     eax, eax                        # the total
        dec     r9
1:      test    r9, r9
        jle     s_ret
        mov     rsi, [r10]
        add     r10, 8
        dec     r9
2:      mov     cl, [rsi]
        inc     rsi
        inc     rax
        cmp     rax, r11
        ja      3f
        mov     [rdi], cl
        inc     rdi
3:      test    cl, cl
        jnz     2b
        jmp     1b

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
t_data:   .quad 0       # the same table as stub.s's
t_pnmem:  .quad 0
t_pcur:   .quad 0
t_ppool:  .quad 0
t_pn:     .quad 0
t_kcur:   .quad 0
t_kpool:  .quad 0
t_kn:     .quad 0
t_kentry: .quad 0
t_pentry: .quad 0
t_pent:   .quad 0
t_pcode:  .quad 0
t_kent:   .quad 0
t_kcode:  .quad 0
t_kst:    .quad 0
t_need:   .quad 0       # 1 if P uses an instruction compiled with AVX2 or FMA
          .org start + 1024     # the room pe.tasm and elf.tasm keep for all this: more does not assemble

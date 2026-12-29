# tools/jitgen/ahead.s: the machine code of `ahead rA, rB, rC`, assembled once by gen_ahead.py into
# src/jit_ahead.h (the compiler in C) and src/jit/aheadb.tasm (the compiler written in Trine): the same bytes.
#
#   in        rax  the place: rA's offset field (its low 32 bits, zero-extended) plus R[rB], a 64-bit number
#             rcx  R[rC], the bytes asked for, read unsigned
#             rdi  the context: +0 the VM's memory, +8 its limit, +88 the lent bytes' end, +96 the lent delta
#   out       nothing: no register of the program, no memory, no trap
#   clobbers  rax, rcx, rdx
#
# The lines that hold the bytes from the place on are asked for with prefetcht0: 4,096 bytes at most, and only
# lines of the VM's own memory (the place below the limit; the end cut to the limit) or of the bytes lent to
# it (the place less 2^31 below their end; the end cut to it). A place in neither asks for nothing: a request
# for any address would let a program time the host's address space. Nothing is read, so nothing waits or
# faults. The VM's own memory takes one jump besides the loop's.
        .intel_syntax noprefix
        .text
ahead_begin:
        mov     edx, 4096
        cmp     rcx, rdx
        cmova   rcx, rdx                # at most 4,096 bytes (a negative count is a large one)
        add     rcx, rax                # the end
        mov     rdx, [rdi+8]
        cmp     rax, rdx
        jae     lent                    # not the VM's own
        cmp     rcx, rdx
        cmova   rcx, rdx                # the end cut to the limit
go:     mov     rdx, [rdi]
        add     rcx, rdx
        add     rax, rdx
        and     rax, -64                # the first line's own start
        cmp     rax, rcx
        jae     done                    # no bytes
line:   prefetcht0 [rax]
        add     rax, 64
        cmp     rax, rcx
        jb      line
        jmp     done
lent:   mov     edx, 0x80000000         # lent bytes are named from 2^31 on
        sub     rax, rdx
        sub     rcx, rdx
        mov     rdx, [rdi+88]
        cmp     rax, rdx
        jae     done                    # neither own nor lent
        cmp     rcx, rdx
        cmova   rcx, rdx                # the end cut to the lent bytes' end
        mov     rdx, [rdi+96]           # the delta a lent read adds: lent - memory - 2^31
        add     rax, rdx
        add     rcx, rdx
        mov     edx, 0x80000000
        add     rax, rdx
        add     rcx, rdx
        jmp     go
done:
ahead_end:

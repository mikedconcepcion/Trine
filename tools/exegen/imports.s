# tools/exegen/imports.s: a Trine executable's imports, laid out by GNU as from imports.inc, at RVA
# 0x1000 (the start of .rdata): the address table first (so it is at 0x140001000 for any count), the directory
# (KERNEL32.dll, then the empty entry that ends it), the lookup table, the hint-names, the DLL's name. Every
# address is an RVA computed here; nothing is relocated. ./build.sh exegen writes src/exe/peimp.tasm from it.
        .include "imports.inc"
        .text
        .macro rva n
        .quad hn_\n - base + 0x1000
        .endm
        .macro hint n
hn_\n:  .short 0
        .ascii "\n"
        .byte 0
        .balign 2
        .endm
base:
iat:    IMPORTS rva
        .quad 0
idir:   .long ilt - base + 0x1000, 0, 0, dll - base + 0x1000, iat - base + 0x1000
        .long 0, 0, 0, 0, 0
ilt:    IMPORTS rva
        .quad 0
        IMPORTS hint
dll:    .ascii "KERNEL32.dll"
        .byte 0
        .balign 8
        .fill   (16 - (. - base) % 16) % 16, 1, 0x90    # to 16, as MinGW's assembler fills a section and others do not

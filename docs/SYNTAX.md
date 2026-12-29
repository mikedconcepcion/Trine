# Trine assembly: the one-page card

For anyone, human or agent, writing `.tasm`. Full semantics: [`SPEC.md`](../SPEC.md) §4. Verb layouts: `docs/VERBS.md`. Traps: `docs/TRAPS.md`.

## Run it

```
trine asm prog.tasm -o prog.tbin
trine run prog.tbin --dump --max-steps 1000000   # set --max-steps: the default is no limit
trine run prog.tbin --dump --jit                 # compiled; same output, steps included
trine run prog.tbin --dump --depth 100000        # a deeper call stack: 1,024 frames by default
trine run prog.tbin --dump --replies 5,6         # answer each `host` stop with the next value in r0
trine run prog.tbin --grant stdout -- a b        # the standard host: grants, then program arguments
trine run prog.tbin --grant stdin --record r.log # ... and save the run; --replay r.log reproduces it
trine run prog.tbin --grant dir:data:rw          # files below ./data, read and write (handle 3)
trine dis prog.tbin                              # disassemble
trine reach prog.tbin                            # every host request it can make, and the grants for each
trine caps                                       # what this engine has (jit, float, simd)
```

A number after an option (`--max-steps`, `--depth`, `--workers`, `--repeat`) is a whole number, read as C reads
one: `1000000`, `0x10` (16), `010` (8, octal). Anything else (`abc`, `1e6`, `-1`, a value out of the option's
range) is refused with a message and status 1, and nothing runs. `trine run` ends with status 0, 2
on a trap, 3 when a replay diverges, and 1 when it could not start or could not write its dump or its record.

`--dump` prints `trap N name` (plus `code K` after `trap K` or `host K`), `pc`, `steps`, then every **nonzero** register in
signed decimal. References print as raw numbers, so clear them before `halt` when the output must not depend on
memory layout.

## Lines

- `[label:] mnemonic op, op, op ; comment`, one instruction per line. Only `;` starts a comment (`#` does not).
- Labels: letters, digits, `_`, `.`; not starting with a digit. A label may stand alone on its line or share one
  with an instruction.
- **A name is at most 63 bytes:** a label, a data item, and what `.entry`, `.func` and `.export` name. A longer one
  is an error at the line that defines or names it (`name longer than 63 bytes`).
- Mnemonics and the `r` prefix are case-insensitive (`LI R1, 5` works). Directives are lower case.
- Registers `r0`..`r63`, 64-bit, all ordinary, and **shared by every function**.
- Integers: decimal, `0x` hex, optional `-` or `+`. **A leading `0` means octal**: `010` is 8 and `08` is an error.
  **Hex is a 64-bit pattern**: `0x8000000000000000` and above are negative (`0xFFFFFFFFFFFFFFFF` is -1), so
  `ldc r1, 0xcbf29ce484222325` works; decimal is signed (-2^63..2^63-1).
  No character literals, no expressions (`2+3`), no label arithmetic. Text goes in a data item (below).
- At most 4 operands; at most 511 characters per line. A NUL byte anywhere in the source is an error
  (`NUL byte in the source`), in a comment too.
- `.mem N` sets guest memory in bytes (multiple of 8, 64..2147483648; default 65536; 33554432 at most in 1.0).
  `.entry label` sets where execution starts (default: the first instruction).
- **Data items** (each one object, 1..65534 bytes, placed before the program starts, never freed):
  `.data name` starts one; fill it with `.ascii "text"` (escapes `\n \t \r \0 \\ \" \xNN`; a `;` inside a
  string is text), `.byte`, `.i16`, `.i32`, `.i64` (comma-separated, little-endian) and `.zero N`, as many
  lines as you like: each appends to the most recent `.data` item. Get its reference with
  `ldd rA, name`. For example, `.ascii "say \"hi\", C:\\x\n"` holds 15 bytes: a quote, a backslash and a newline
  are one byte each.
- **Function table:** `.func label` adds an entry, in order; `li rA, @label` loads its index for `callx`/`tailx`.
- **Exports:** `.export label` names a function a host can call: `trine run --entry label`, or
  `trine_image_lookup` from C. A branch reaches 131,071 words either way; the assembler refuses one farther,
  and a far call goes through `.func` and `callx`.

## Instructions

| group | mnemonics and operands | notes |
|---|---|---|
| control | `halt` · `trap K` · `jmp T` · `jz rA, T` · `jnz rA, T` · `call T` · `ret` | `T` is a label or a word index; `K` is 0..262143. `call` saves only the return address; at most 1024 frames |
| host | `host K` | ask the host for something (`K` 0..262143, request in `r1` by convention); the program stops until the host answers, usually in `r0`, and continues at the next line. With no host (no `--replies`, no `--grant`) the run ends there with trap 20. The standard host's services: `1` READ (`r1` handle 0, `r2` buffer, `r3` max), `2` WRITE (handle 1 or 2), `3` ARGC, `4` ARG (`r1` index), `5` CLOCK (`r1` 0 monotonic, 1 wall), `6` RANDOM, `7` OPEN (`r1` a granted directory, 3 for the first; `r2`/`r3` the path; `r4` 0 read, 1 write, 2 a listing), `8` CLOSE, `9` SIZE, `10` WAIT (`r1` a list of handles, `r2` how many, `r3` ms or -1; the position of the first ready one), `11` WATCH (`r1` a granted directory; READ it for the paths that may have changed). READ on standard input returns what has arrived. A negative `r0` is an error, -1 meaning not granted (SPEC §11) |
| indirect | `callx rA` · `tailx rA` | call or tail-call function-table entry `rA`; a bad index traps `func` |
| frames | `save rA, rB` · `tail T` | `save`: the current function keeps the caller's `rA..rB`; its `ret` puts them back. One `save` per call; `rA <= rB`. `tail T`: end this call as `ret` would, then jump to `T` (no new frame) |
| constants | `mov rA, rB` · `li rA, imm` · `ldc rA, value` · `ldd rA, item` | `li`: -131072..131071, or `@label` for a table index. `ldc`: any 64-bit value (-2^63..2^63-1). `ldd`: a data item's reference |
| arithmetic | `add sub mul div mod and or xor shl shr sar rA, rB, rC` · `neg rA, rB` · `not rA, rB` · `addi rA, rB, imm` | wrap on overflow. `div`/`mod` truncate toward zero. Shift amounts are masked to 6 bits (`shl` by 64 = by 0); `shr` zero-fills, `sar` sign-fills. `addi`: -2048..2047; no other immediate forms |
| compare | `eq ne lt le gt ge rA, rB, rC` · `ltu leu rA, rB, rC` | `rA` = 0 or 1. `lt`..`ge` signed; `ltu`/`leu` unsigned (swap the operands for unsigned `>`, `>=`) |
| load/store, fixed offset | `ld.8/16/32/64 rA, rRef, off` · `st.8/16/32/64 rRef, rV, off` | `off` is 0..4095 bytes. Loads sign-extend, stores truncate |
| load/store, dynamic | `ldx.8/16/32/64 rA, rRef, rK` · `stx.8/16/32/64 rRef, rV, rK` | `rK` is a **byte** offset (element `i` of an int64 array is `i*8`). No zero-extending load: `and` with a mask |
| objects | `alloc.arena rA, rN` · `alloc.pool rA, rN` · `free rRef` · `reset` · `slice rA, rRef, rN` · `rlen rA, rRef` · `copy rDst, rSrc, rN` | sizes 1..65534 bytes, zeroed. Arena objects die together at `reset`; pool objects one at a time with `free`. `slice` = view of the first `rN` bytes, shrink only. `copy` (1.1) moves `rN` bytes from `rSrc` at offset `r(Src+1)` to `rDst` at offset `r(Dst+1)`, overlap allowed; `rDst` and `rSrc` must not be `r63` |
| span reductions | `vsum.i64 vmin.i64 vmax.i64 vmin.f64 vmax.f64 rA, rRef, rN` | (1.1) `rA` = the sum (wrapping), least or greatest of `rN` 8-byte elements of `rRef` from byte offset `r(Ref+1)`; the `.f64` forms in IEEE 754 totalOrder, bits unchanged, on every engine. `rN` at most 8,191; `rRef` must not be `r63` |
| dot products | `vdot.f32 vdot.f32x16 vdot2.f32 vdot2.f32x16 rA, rX, rY` | (1.1, float engines) `rA` holds n; it gets the dot product of n binary32 elements of `rX` from byte offset `r(X+1)` and of `rY` from `r(Y+1)`, as binary64. `.f32` sums in order; `.f32x16` in 16 fused lanes (SPEC §4.12). `vdot2` also writes x·x to `r(A+1)`. n at most 16,383; `rX`, `rY` (and `vdot2`'s `rA`) must not be `r63` |
| selection | `vsel.i64 vsel.f64 rDst, rSrc, rN` | (1.1) of n = `rN` 8-byte elements of `rSrc` from byte offset `r(Src+1)`, those whose value (`.i64`) or totalOrder key (`.f64`) lies in `[r(N+1), r(N+2)]`, signed: their indices, as 4-byte integers, to `rDst` from `r(Dst+1)`, and `rN` = their count. `rDst` = 0: the count only. n at most 8,191; `rDst`, `rSrc` must not be `r63`, `rN` not `r62` or `r63` (SPEC §4.13) |
| elementwise | `vmap.i64 vzip.i64 rDst, rSrc, rN` | (1.1) over n = `rN` 8-byte elements, op = `r(N+1)` (0 add, 1 sub, 2 mul, 3 min, 4 max, 5 and, 6 or, 7 xor; wrapping, signed): `vmap` writes each of `rSrc`'s (from `r(Src+1)`) `op r(N+2)` to `rDst` from `r(Dst+1)`; `vzip` sets each of `rDst`'s to itself `op` `rSrc`'s. In place (the same bytes) is allowed. n at most 8,191; `rDst`, `rSrc` must not be `r63`, `vmap`'s `rN` not `r62` or `r63`, `vzip`'s not `r63` (SPEC §4.14) |
| grouping | `vgroup.f64 rTab, rKeys, rN` | (1.1, float engines) each operand names four registers: `rTab` the table, its byte offset, its slots and the groups so far; `rKeys` the keys and their offset, then the values and theirs (binary64); `rN` the count n, the op (0 count, 1 sum, 2 least, 3 greatest), the least key and the first row's number. Each row whose key is a whole number with a slot (key less the least) in the table is counted into that slot, 16 bytes (rows, first row, aggregate), and a slot first met is listed after the slots; it ends at the first row that fails. `rN` = the rows taken, `r(Tab+3)` = the groups (SPEC §4.15) |
| asking ahead | `ahead rRef, rOff, rN` | (1.1) asks, without waiting, for the memory of `rN` bytes (4,096 at most) from byte `rOff` of `rRef`: a hint before a read that would wait. It changes nothing and never traps, whatever the three hold (SPEC §4.16) |
| 4-byte scans | `vmin.i32 vmax.i32 rA, rSrc, rN` `vsel.i32 rDst, rSrc, rN` `vi2f.i32 rDst, rSrc, rN` | (1.1) over n = `rN` 4-byte signed elements (16,383 at most): the least or the greatest, sign-extended; `vsel.i64`'s selection, its bounds in `r(N+1)` and `r(N+2)` still 64-bit numbers; and (float engines, 8,191 at most) n doubles converted from them. `rSrc` and `rDst` name a reference and its byte offset |
| dot products of rows | `vdot2n.f32x16 rDst, rRows, rY` | (1.1, float engines) for each of `r(Y+3)` rows of `r(Y+2)` binary32, one after another in `rRows`: the two results of `vdot2.f32x16` for the row and y, 16 bytes a row into `rDst`. `rDst`, `rRows` and `rY` name a reference and its byte offset; 16,383 elements in all; none of the three past `r60` |
| verbs | `vop rDesc` | bulk, parallel, deterministic work; see below |
| float | `fadd fsub fmul fdiv flt fle feq rA, rB, rC` · `fneg i2f f2i fsqrt s2f f2s rA, rB` | only on engines built with `build.sh float` (`trine caps`). Values are binary64 bit patterns in ordinary registers; a float constant enters with `ldc` of its bits |

## Memory in five lines

- `alloc.*` returns a reference: a 64-bit value `off:32 | len:16 | gen:16`. Any integer can be presented as one,
  but every access checks bounds, generation and arena epoch, so a bad one traps instead of reading.
- Arena objects come from the bottom of memory (the first is at offset 8), pool objects from the top.
- Data bigger than 65,534 bytes is several objects, for example a vector of chunk references.
- Memory is little-endian; unaligned access is allowed.
- There is no null: a reference of 0 traps `span`.

## Verbs

`vop rD` runs a 64-byte descriptor (write it with `st.16`/`st.32`/`st.64` into a 64-byte arena object):

| offset | +0 | +2 | +4 | +8 | +16 | +24 | +32 | +40 | +48 | +56 |
|---|---|---|---|---|---|---|---|---|---|---|
| field | kind u16 | acc u16 | quantity u32 | ref0 (destination) | ref1 | ref2 | p0 | p1 | p2 | 0 |

`acc`: 1 = i32 (MAC), 2 = i64, 3 = f64 (float engines only).

| kind | does |
|---|---|
| 1 ELEMENTWISE | `dst[i] += src[i] * p0`; quantity = elements |
| 2 MAC | `C[i32] += A[i8] × B[i8]`; p0, p1, p2 = M, K, N; quantity = M×K×N |
| 3 SCAN | count and sum of `v > p0` over chunked rows |
| 4 FSCAN | filtered scan over up to 8 columns |
| 5 GROUP | count and sum per key, at most 256 groups |
| 6 GATHER | sum of `data[idx[i]]` |
| 7 FUSE | a chain of 1..8 stages in one pass |

Kind 0 is invalid on purpose, a destination overlapping a source traps `verb-alias`, and every operand gets the
ordinary checks. Per-kind layouts are in `docs/VERBS.md`.

## Traps

A trap ends the program and reports its number, name and `pc`. Nothing catches it. The exception is 20 `host`, which
is a request: the host answers and the program continues.

| | | | |
|---|---|---|---|
| 0 `none` · `halt` | 1 `user` · `trap K` | 2 `div-by-zero` | 3 `div-overflow` · `INT64_MIN / -1` |
| 4 `call-depth` | 5 `ret-empty` · retired: a top-level `ret` now ends the run | 6 `pc-overrun` · ran off the end; finish with `halt` or `ret` | 7 `step-budget` |
| 8 `bad-opcode` | 9 `span` · out of bounds, or a 0 or forged reference | 10 `gen` · use after free, double free | 11 `epoch` · arena object used after `reset`, or a forged reference into fresh memory |
| 12 `alloc` · out of memory, or size not 1..65534 | 13 `slice` · would grow | 14 `free` · of an arena object or a slice | 15 `verb` · bad descriptor |
| 16 `verb-alias` | 17 `float-domain` · `f2i` of NaN or out of range | 18 `save` · second `save` in a call, or 16,384 saved words | 19 `func` · `callx`/`tailx` index outside the table |
| 20 `host` · a request; the host may resume | | | |

## Pitfalls

- A constant past `li`'s range needs `ldc`; the assembler error says so.
- `ldx`/`stx` offsets are bytes, not elements.
- Registers are global, so a `call` clobbers whatever the callee writes. Keep the caller's values with one
  `save rA, rB` **before the function writes them**: a `save` after `li r3, 2` keeps the 2. The convention (frozen,
  SPEC §4.6): `r0` result, `r1`-`r7` arguments (a callee may change them), `r8`-`r15` callee-saved
  (`save r8, r15` first), `r16`+ scratch. Keep arguments outside the saved range, or a `tail` call's restore overwrites them.
- A leading zero makes a literal octal.
- Shifts and comparisons take registers only; `lt`..`ge` are signed, `ltu`/`leu` unsigned.
- Data items are writable and survive `reset`, but `free` on one traps; copy into an arena object if you need a
  scratch version you can throw away.

## A recursive function

The calling convention, worked (checked: `tests/conformance/syntax_card_function`, `fact(10)` = 3628800):

```
; fact(r1) -> r0. r8 is callee-saved, so save it before writing it.
fact:   save r8, r8
        mov  r8, r1            ; n survives the inner call in r8
        li   r16, 2            ; r16+ are scratch
        lt   r16, r1, r16
        jnz  r16, base         ; n < 2
        addi r1, r1, -1
        call fact              ; r0 = (n-1)!
        mul  r0, r0, r8
        ret                    ; puts the caller's r8 back
base:   li   r0, 1
        ret
```

## Example

Checked: `r20` = 385, `r12` = 26984, 151 steps, interpreted and `--jit`.

```
; sum of squares 1..10 through an int64 array, then "hi" as bytes
.mem 4096
        li   r1, 80              ; 10 elements x 8 bytes
        alloc.arena r2, r1       ; r2 = reference to a zeroed 80-byte object
        li   r3, 0               ; i
        li   r4, 10              ; n
        li   r5, 3               ; shift for x8 (shifts take a register)
fill:   addi r6, r3, 1           ; v = i + 1
        mul  r6, r6, r6          ; v = v * v
        shl  r7, r3, r5          ; k = i * 8   (ldx/stx take a BYTE offset)
        stx.64 r2, r6, r7        ; mem[r2 + k] = v
        addi r3, r3, 1
        lt   r8, r3, r4
        jnz  r8, fill
        call sum                 ; registers are shared: sum reads r2, r4, r5
        li   r1, 2
        alloc.arena r9, r1       ; a 2-byte "string"
        li   r10, 104            ; 'h'  (no character literals)
        li   r11, 0
        stx.8 r9, r10, r11
        li   r10, 105            ; 'i'
        li   r11, 1
        stx.8 r9, r10, r11
        ld.16 r12, r9, 0         ; both bytes, little-endian: 105*256 + 104
        li   r2, 0               ; clear references so the dump is layout-free
        li   r9, 0
        halt
sum:    li   r20, 0              ; acc
        li   r21, 0              ; i
sloop:  shl  r22, r21, r5
        ldx.64 r23, r2, r22
        add  r20, r20, r23
        addi r21, r21, 1
        lt   r24, r21, r4
        jnz  r24, sloop
        ret
```

# Trine specification — 1.0

**Version 1.1.2, 2026-12-30. Normative.** This document says what a Trine engine does: the machine, its
instructions, its memory, its traps and its step count; the image it loads; the API a host embeds it through; and
the requests the standard host answers. Every fact here that the code also states, from each opcode's number to each trap's name and each limit,
is checked against the code by `tests/spec_check.sh`, which runs with the test suite. 

---

## 0. Scope, documents and stability

**Normative documents.** This file; `docs/IMAGE.md`, the image format; `docs/VERBS.md`, the verb descriptor and
its kinds; `src/trine.h`, the embedding API; `host/stdhost.h`, the standard host's API. Where one of them and an
informative document disagree, the normative one is right and the other is a bug. **Informative:**
`docs/TRAPS.md`, `docs/EMBEDDING.md`, `docs/SYNTAX.md` (the assembler).

**Not specified:** speed; the JIT's code; which strategy Dispatch picks for a verb; the CLI's flags and text,
except where §11 names them; the assembler's error messages.

**Versions,** each changing only for its own reason:

| name | value | changes when |
|---|---|---|
| `TRINE_RELEASE` | `1.1.2` | any release |
| `TRINE_API` | 1 | a call's meaning changes, or one is removed |
| `TRINE_IMAGE_VERSION` | 4 | an image stops loading |
| the run log's version | 2 | a log stops replaying (§11.7) |

**What 1.0 freezes.** From 1.0.0, these change only by addition within 1.x; anything else waits for 2.0, unless
it reopens the freeze (below). `src/trine_int.h` is never part of the contract:
- every opcode's number, form and meaning (§4);
- every trap's number and meaning (Appendix B), and the order in which a memory access checks (§2);
- the step count of every instruction (§4.8);
- the image format, version 4 (§7);
- the reference format and the reuse bound (§2, §3.1);
- the calling convention (§4.6);
- the embedding API, generation 1 (§8);
- the standard host's request numbers, errors, services and log format (§11);
- the determinism contract (§9).

**Additions a 1.x engine may make:** an instruction at an unassigned opcode; a trap after 22; a verb kind after 7,
or an accumulator type after 5; a section type after 4 (§7); a call in `trine.h`, or a field at the end of
`TrineOptions`; a standard request number up to 4095; a higher `TRINE_MAX_MEM`, `TRINE_MAX_CODE` or
`TRINE_MAX_DEPTH` (Appendix A).
An engine that lacks an addition refuses at load an image that uses a new instruction or a required section, or
asks for more than its limits; traps `verb` on a verb kind it does not know; and answers a request it does not
know `UNSUPPORTED`.

**Reopening the freeze.** Code that does not do what these documents say has a bug, and fixing it reopens
nothing. The documents themselves change other than by addition only for a compelling reason, and only when no
addition would do:
- **security:** a guest can reach past what it was given, as `SECURITY.md` defines it;
- **determinism:** a rule as written lets two conforming builds give different bytes or step counts for one run;
- **an error in the specification:** the normative documents contradict each other or themselves. The fix keeps
  whichever reading changes fewer existing images and hosts.

Speed, convenience and taste never reopen it. A reopening is recorded before it ships: the defect, why no addition
fixes it, a test that fails without the change, and what an image author or embedder must do. It ships in a
minor release, never a patch; any version in the table above whose reason applies changes with it; and the
CHANGELOG lists it under **Reopened**.

**Reserved now, so 1.0 can freeze them:** trap 21 (`interrupt`) and trap 22 (`readonly`); offsets from 2^31
(borrowed memory, §3.1); section types 2 to 4 (§7). Since 1.1, offsets from 2^31 name memory a host lends, and
trap 22 is raised there (§3.1).

---

## 1. The machine

- **Registers:** 64 of 64 bits, `r0` to `r63`, holding integers in two's complement. A float is a binary64 bit
  pattern in an ordinary register (§4.9). A new VM's registers are 0, and they keep their values between calls.
- **Code:** `n_code` 32-bit words. `pc` is a word index. Past the last word is the sentinel: reaching it traps
  `pc-overrun` (6).
- **The call stack:** 1,024 return addresses (`TRINE_CALL_DEPTH`), unless the host gives the VM another depth, 1 to
  1,048,576 (`TRINE_MAX_DEPTH`, §8). The save area: 16,384 words across all live frames (`TRINE_SAVE_WORDS`, §4.2).
  Both start empty at every `trine_vm_call`.
- **Memory:** one region of `n_mem` bytes, the image's figure or more if the host asks (§8), at most 2 GiB
  (`TRINE_MAX_MEM`). It starts zeroed. A program reaches it only through references (§2). Multi-byte values are
  little-endian, and an unaligned access is as defined as an aligned one.
- **A run** starts at an instruction, with a step budget (§4.8), and ends at one of:
  - `halt`, or a `ret` with the call stack empty (§4.7): trap 0, `none`;
  - a host request, `host K` (§4.5): trap 20;
  - a budget stop (§4.8): trap 7;
  - any other trap.

  The last two of these the host may resume past; the others end the run for good.
- **A trap is a result,** never a crash: a code (Appendix B), the `pc` of the instruction that raised it, and
  `trap_arg`, which is `K` for `trap K` and `host K`, the steps needed for a budget stop, and 0 otherwise. The
  instruction that traps writes no register and, if it is a memory access, no memory. A verb that traps has
  written nothing (§5). Steps: §4.8.
- **Floats are a capability:** an engine reports whether it has them (`trine caps`), and one without them refuses
  an image that uses them, at load.

## 2. The reference (normative, Tier 1)

    bits  0..31   off    offset of the object's PAYLOAD in memory (not of its header)
    bits 32..47   len    the span, in bytes, 0..65534   (0xFFFF reserved)
    bits 48..63   gen    the generation it was made with

A reference is an ordinary 64-bit integer. A program may compute any value and use it as one; the checks below
decide what an access through it may touch.

**Every access checks, in this order,** and traps at the first that fails:

1. **region:** `off - 8 + len <= n_mem - 8`, computed without wrapping. A reference whose span leaves memory, or
   whose `off` is below 8 (the null reference, 0, among them), traps `span` (9) — unless (since 1.1) it lies in
   memory the host lends (§3.1): `[off - 2^31 - 8, off - 2^31 + len)` inside the lent bytes. There a `free`
   traps `readonly` (22), and so does a write (`st`, `stx`, `copy`'s destination, a verb's destination) unless
   the lend is writable (since 1.1); a read, or a write to a writable lend, goes on to the checks
   below, against the header in the lent bytes.
2. **span:** the access lies inside `[0, len)`. For an immediate offset `K` and width `W`: `K + W <= len`. For
   a register offset `k` (`ldx`, `stx`), checked before the region: `k` is read unsigned, and
   `k > len || len - k < W` traps `span`, so a negative index is a huge one.
3. **generation:** the header's generation equals `gen`, or the access traps `gen` (10).
4. **epoch:** the header's epoch is the current one for its kind of object (pool objects have a fixed epoch;
   arena objects the arena's), or the access traps `epoch` (11).

The header is the 8 bytes below the payload: generation (bits 0-15), epoch (16-31), the size asked for (32-47),
the kind, pool or arena (bit 48), and static (bit 49). It lies outside every span an allocation returns, and
`slice` only shrinks a span (§4), so no reference a program derives from one it was given covers a header.
The length is not checked against the header's size (§3.1).

The ordering is part of the contract: a stale reference used out of its span traps `span`, not `gen`.

## 3. Memory

**One region, two kinds of object.** The arena grows up from offset 0 and the pool down from the top; an
allocation that would make them meet traps `alloc` (12). An allocation that traps changes nothing: the size is
checked whole, all 64 bits, before either end moves. Every allocation returns zeroed bytes. Every object has
an 8-byte header below its payload.

| | `alloc.arena rA, rB` | `alloc.pool rA, rB` |
|---|---|---|
| size `rB` | 1 to 65,534 bytes, else `alloc` | the same |
| room taken | 8 + the size rounded up to 8 | 8 + the size rounded up to 16 (its size class) |
| reuse | none until `reset` | the class's free blocks, oldest first (§3.1) |
| generation | the arena's epoch at allocation | 1 when fresh; a reused block keeps the one `free` gave it |
| ends | at `reset`, all at once, in O(1) | at `free`, one by one |

**`free rA`**, on a reference to a whole pool object, gives the block back to its class and advances its
generation by one, skipping 0. It traps, checking in this order: `span` if the region check fails or the length
is 0; `gen` if the generation does not match (a stale or double free); `epoch` if the epoch does not; `free` (14)
for an arena object, a data item, a reference narrower than its object, or a block outside the pool's part of
memory (a program that corrupted its own free list).

**`reset`** ends every arena object: the arena's epoch advances by one, skipping 0, and the arena starts again
at offset 0. A reference to an arena object made before then traps `epoch`. Pool objects and data items survive.

**Data items** (image version 3 and later) are placed in the pool, as static objects, before the first instruction
of the first run. They survive `reset`, and `free` on one traps `free`. Their placement is proved at load to fit.

**Host data:** `trine_host_put` makes an arena object, so it lives until the next `reset` (§8).

### 3.1 References over time — NORMATIVE

- **The reuse bound.** A generation is 16 bits and never 0, so it takes 65,535 values. A stale pool reference
  fails its generation check until its block has been freed 65,535 times since the reference was taken; a stale
  arena reference fails its epoch check until 65,535 resets since its allocation. After that it may pass again.
- **Free blocks are reused oldest-first**, per size class. A block freed while n others of its class are free
  waits until those n have been reused. So in a loop that allocates and frees with n blocks of the class free, a
  stale reference to one passes again at turn n × 65,534 + 1, not 65,535 as when the newest was reused first.
- **The host counts resets**: `trine_vm_resets` is every reset since the VM was created, the guest's and the
  host's. A host that holds references across resets, or answers more than 65,535 requests with one VM and a
  reset per request, retires the references, or the VM, before the count has moved 65,535.
- **A reference's length is not checked against its object's size.** A reference widened by hand reaches past
  its object, within the VM's own memory, the same interpreted and compiled (`forged_widened_ref`). A check
  would not stop a forger, so none is made: a header the program writes into its own memory passes any check of a reference against its header. References catch
  mistakes; the VM is the boundary.
- **Borrowed memory** (reserved in 1.0; since 1.1). Offsets from 2^31 name memory a VM borrows
  read-only from its host, one copy shared by many VMs. `trine_vm_lend(vm, bytes, n)` lends `n` bytes (8 to
  `TRINE_LEND_MAX`, 2^31 - 65,536); offset `2^31 + p` is byte `p` of them. The host lays out ordinary objects
  there (an 8-byte header from `trine_lend_header`, then the payload) and hands the guest references from
  `trine_lend_ref`. Reads there succeed wherever a read does (`ld`, `ldx`, `copy`'s source, a verb's sources,
  chunk tables and descriptor), with the span, generation and epoch checks of §1; a store, a `free`, `copy`'s
  destination or a verb destination there traps 22, `readonly`. With nothing lent, or outside the lent bytes,
  the access traps `span`, as in 1.0. Trine never writes read-only lent bytes; the host keeps them unchanged
  while any VM that borrows them runs. A VM's own memory stays below 2^31 (`TRINE_MAX_MEM` is 2 GiB since 1.1:
  own memory ends where the lent bytes start).
  `trine_vm_lend_rw(vm, bytes, n)` lends the same range WRITABLE to one VM: stores, `copy`'s
  destination and verb destinations there write the host's bytes, with the same span, generation and epoch
  checks; `free` still traps `readonly`, since the lent bytes are the host's to lay out. While a VM borrows bytes
  writable, no other VM borrows them and the host does not touch them; lending them read-only afterwards makes
  every write trap `readonly` again.
- Conformance: `tests/test_refs.c`; `init_pool_reuse`, `trap_pool_poisoned_list`, `forged_widened_ref`,
  `jit_forged_fake_header`, `jit_forged_*_after_loop`, `jit_forged_alloc_arena`, `jit_forged_alloc_pool`; borrowed
  memory, `tests/test_lend.c`.

## 4. Instructions

**Encoding.** A 32-bit little-endian word: `op` in bits 0-7, then fields by form. Register fields are 6 bits: `a`
in bits 8-13, `b` 14-19, `c` 20-25.

| form | fields | immediate |
|---|---|---|
| none | `op` | — |
| R | `a` | — |
| RR | `a`, `b` | — |
| RRR | `a`, `b`, `c` | — (bits 26-31 are 0) |
| RI | `a`, `I` in bits 14-31 | signed, −131,072 to 131,071 |
| RRI | `a`, `b`, `I` in bits 20-31 | signed, −2,048 to 2,047 |
| MEM | `a`, `b`, `K` in bits 20-31 | **unsigned**, 0 to 4,095 |
| target | `T` in bits 14-31 | signed, relative: the target is this word's index plus `T` |
| a, target | `a`, `T` in bits 14-31 | the same |
| const, data | `a`, `K` in bits 14-31 | unsigned index |
| imm | `K` in bits 14-31 | unsigned, 0 to 262,143 |

Bits a form does not use are 0, proved at load, so spare encoding space stays spare. An opcode with no row
below is refused at load.

**Every instruction.** Each costs one step, except those whose cost grows with their length (§4.8): `vop`, `copy`
(§4.10), the span reductions (§4.11), the dot products (§4.12), `vsel` (§4.13), `vmap` and `vzip` (§4.14), and
`vgroup` (§4.15), the scans over 4-byte elements (§4.17) and `vdot2n.f32x16` (§4.18). `ahead` (§4.16) costs one
step whatever it asks for.
Arithmetic wraps in two's complement unless a trap is named; comparisons write 1 or 0.

| op | instruction | form | effect | traps |
|---|---|---|---|---|
| 0x00 | `halt` | none | end the run: trap 0 here | — |
| 0x01 | `trap` | imm | stop with trap 1 (`user`), `trap_arg` = `K` | user |
| 0x02 | `jmp` | target | `pc = T` | — |
| 0x03 | `jz` | a, target | `pc = T` if `rA == 0` | — |
| 0x04 | `jnz` | a, target | `pc = T` if `rA != 0` | — |
| 0x05 | `call` | target | push `pc + 1`, `pc = T` | call-depth |
| 0x06 | `ret` | none | restore this frame's save (§4.2), pop `pc`; an empty stack ends the run (§4.7) | — |
| 0x07 | `host` | imm | stop with trap 20, `trap_arg` = `K` (§4.5) | host |
| 0x10 | `mov` | RR | `rA = rB` | — |
| 0x11 | `li` | RI | `rA = I` | — |
| 0x12 | `ldc` | const | `rA` = constant `K` | — |
| 0x20 | `add` | RRR | `rA = rB + rC` | — |
| 0x21 | `sub` | RRR | `rA = rB - rC` | — |
| 0x22 | `mul` | RRR | `rA = rB × rC`, the low 64 bits | — |
| 0x23 | `div` | RRR | `rA = rB / rC`, truncated toward zero | div-by-zero, div-overflow (`INT64_MIN / -1`) |
| 0x24 | `mod` | RRR | `rA` = the remainder of that division, with the sign of `rB` | div-by-zero, div-overflow |
| 0x25 | `neg` | RR | `rA = -rB` | — |
| 0x26 | `and` | RRR | `rA = rB & rC` | — |
| 0x27 | `or` | RRR | `rA = rB \| rC` | — |
| 0x28 | `xor` | RRR | `rA = rB ^ rC` | — |
| 0x29 | `not` | RR | `rA = ~rB` | — |
| 0x2A | `shl` | RRR | `rA = rB << (rC & 63)` | — |
| 0x2B | `shr` | RRR | `rA = rB >> (rC & 63)`, filling with 0 | — |
| 0x2C | `sar` | RRR | `rA = rB >> (rC & 63)`, filling with the sign | — |
| 0x2D | `addi` | RRI | `rA = rB + I` | — |
| 0x30 | `eq` | RRR | `rA = rB == rC` | — |
| 0x31 | `ne` | RRR | `rA = rB != rC` | — |
| 0x32 | `lt` | RRR | `rA = rB < rC`, signed | — |
| 0x33 | `le` | RRR | `rA = rB <= rC`, signed | — |
| 0x34 | `gt` | RRR | `rA = rB > rC`, signed | — |
| 0x35 | `ge` | RRR | `rA = rB >= rC`, signed | — |
| 0x40 | `ld.8` | MEM | `rA` = the byte at `K` in reference `rB`, sign-extended | span, gen, epoch |
| 0x41 | `ld.16` | MEM | the same, 16 bits | span, gen, epoch |
| 0x42 | `ld.32` | MEM | the same, 32 bits | span, gen, epoch |
| 0x43 | `ld.64` | MEM | the same, 64 bits | span, gen, epoch |
| 0x44 | `st.8` | MEM | the low byte of `rB` to `K` in reference `rA` | span, gen, epoch |
| 0x45 | `st.16` | MEM | the same, 16 bits | span, gen, epoch |
| 0x46 | `st.32` | MEM | the same, 32 bits | span, gen, epoch |
| 0x47 | `st.64` | MEM | the same, 64 bits | span, gen, epoch |
| 0x48 | `slice` | RRR | `rA` = `rB` with its length set to `rC` | slice, if `rC < 0` or `rC` exceeds `rB`'s length |
| 0x49 | `copy` | RRR | `R[rC]` bytes from `rB` at `R[rB+1]` to `rA` at `R[rA+1]`, as if through a temporary (§4.10) | span, gen, epoch |
| 0x4A | `rlen` | RR | `rA` = `rB`'s length; nothing is checked | — |
| 0x4B | `alloc.arena` | RR | `rA` = a new arena object of `rB` bytes (§3) | alloc |
| 0x4C | `alloc.pool` | RR | `rA` = a new pool object of `rB` bytes (§3) | alloc |
| 0x4D | `free` | R | free the pool object `rA` (§3) | span, gen, epoch, free |
| 0x4E | `reset` | none | end every arena object (§3) | — |
| 0x50 | `ldx.64` | RRR | `rA` = the 64 bits at `rC` in reference `rB` | span, gen, epoch |
| 0x51 | `stx.64` | RRR | `rB` to `rC` in reference `rA` | span, gen, epoch |
| 0x52 | `vop` | R | run the verb whose descriptor `rA` references (§5) | verb, verb-alias, span, gen, epoch, step-budget |
| 0x53 | `ldx.8` | RRR | as `ldx.64`, 8 bits, sign-extended (§4.1) | span, gen, epoch |
| 0x54 | `ldx.16` | RRR | the same, 16 bits | span, gen, epoch |
| 0x55 | `ldx.32` | RRR | the same, 32 bits | span, gen, epoch |
| 0x56 | `stx.8` | RRR | as `stx.64`, the low 8 bits | span, gen, epoch |
| 0x57 | `stx.16` | RRR | the same, 16 bits | span, gen, epoch |
| 0x58 | `stx.32` | RRR | the same, 32 bits | span, gen, epoch |
| 0x59 | `save` | RR | this frame keeps `rA` to `rB` (§4.2) | save |
| 0x5A | `tail` | target | end this frame as `ret` would, then `pc = T` (§4.3) | — |
| 0x5B | `ltu` | RRR | `rA = rB < rC`, unsigned | — |
| 0x5C | `leu` | RRR | `rA = rB <= rC`, unsigned | — |
| 0x5D | `ldd` | data | `rA` = the reference to data item `K` (§4.4) | — |
| 0x5E | `callx` | R | `call` function-table entry `rA` (§4.4) | func, call-depth |
| 0x5F | `tailx` | R | `tail` to function-table entry `rA` | func |
| 0x60 | `fadd` | RRR | `rA = rB + rC`, binary64 (§4.9) | — |
| 0x61 | `fsub` | RRR | `rA = rB - rC` | — |
| 0x62 | `fmul` | RRR | `rA = rB × rC` | — |
| 0x63 | `fdiv` | RRR | `rA = rB / rC`; by zero gives ±inf, or NaN for 0/0 | — |
| 0x64 | `fneg` | RR | `rA` = `rB` with its sign bit flipped | — |
| 0x65 | `i2f` | RR | `rA` = `rB` as binary64, rounded to nearest even | — |
| 0x66 | `f2i` | RR | `rA` = `rB` truncated toward zero | float-domain, for a NaN or a value outside i64 |
| 0x67 | `flt` | RRR | `rA = rB < rC`; a NaN compares false | — |
| 0x68 | `fle` | RRR | `rA = rB <= rC` | — |
| 0x69 | `feq` | RRR | `rA = rB == rC`; a NaN is not equal even to itself | — |
| 0x6A | `fsqrt` | RR | `rA` = the square root of `rB`, correctly rounded; −0 gives −0, a negative or NaN gives NaN (1.1) | — |
| 0x6B | `s2f` | RR | `rA` = the low 32 bits of `rB` as binary32, widened exactly (1.1) | — |
| 0x6C | `f2s` | RR | `rA` = `rB` rounded to binary32, ties to even, its 32 bits zero-extended; a NaN gives `0x7FC00000` (1.1) | — |
| 0x70 | `vsum.i64` | RRR | `rA` = the sum, wrapping, of `R[rC]` 8-byte elements of `rB` from `R[rB+1]` (§4.11, 1.1) | span, gen, epoch |
| 0x71 | `vmin.i64` | RRR | `rA` = the least of them, signed (§4.11, 1.1) | span, gen, epoch |
| 0x72 | `vmax.i64` | RRR | `rA` = the greatest of them, signed (§4.11, 1.1) | span, gen, epoch |
| 0x73 | `vmin.f64` | RRR | `rA` = the least of them in IEEE 754 totalOrder, its bits unchanged (§4.11, 1.1) | span, gen, epoch |
| 0x74 | `vmax.f64` | RRR | `rA` = the greatest of them in totalOrder, its bits unchanged (§4.11, 1.1) | span, gen, epoch |
| 0x75 | `vdot.f32` | RRR | `rA` = the dot product, in order, of `R[rA]` binary32 elements of the spans `(rB, rB+1)` and `(rC, rC+1)` (§4.12, 1.1, float) | span, gen, epoch |
| 0x76 | `vdot.f32x16` | RRR | the same in §4.12's 16-lane order, fused (§4.12, 1.1, float) | span, gen, epoch |
| 0x77 | `vdot2.f32` | RRR | `vdot.f32`, and `rA+1` = the first span's own dot product (§4.12, 1.1, float) | span, gen, epoch |
| 0x78 | `vdot2.f32x16` | RRR | `vdot.f32x16`, and `rA+1` = the first span's own (§4.12, 1.1, float) | span, gen, epoch |
| 0x79 | `vsel.i64` | RRR | the indices of the `R[rC]` 8-byte elements of `(rB, rB+1)` in `[R[rC+1], R[rC+2]]`, signed, to `(rA, rA+1)`; `rC` = their count (§4.13, 1.1) | span, gen, epoch, verb-alias |
| 0x7A | `vsel.f64` | RRR | the same, each element's totalOrder key in the range (§4.13, 1.1) | span, gen, epoch, verb-alias |
| 0x7B | `vmap.i64` | RRR | the `R[rC]` 8-byte elements of `(rB, rB+1)`, each `op R[rC+2]` with op = `R[rC+1]` (0 add ... 7 xor), to `(rA, rA+1)` (§4.14, 1.1) | span, gen, epoch, verb, verb-alias |
| 0x7C | `vzip.i64` | RRR | each of the `R[rC]` 8-byte elements of `(rA, rA+1)` = itself `op` the same element of `(rB, rB+1)`, op = `R[rC+1]` (§4.14, 1.1) | span, gen, epoch, verb, verb-alias |
| 0x7D | `vgroup.f64` | RRR | the `R[rC]` rows of keys `(rB, rB+1)` and values `(rB+2, rB+3)` counted and accumulated (op = `R[rC+1]`: 0 count, 1 sum, 2 least, 3 greatest) into the table `(rA, rA+1)` of `R[rA+2]` slots, by key less `R[rC+2]`; `R[rC]` = the rows taken, `R[rA+3]` = the groups (float engines; §4.15, 1.1) | span, gen, epoch, verb, verb-alias |
| 0x7E | `ahead` | RRR | asks, without waiting, for the memory of `R[rC]` bytes from byte `R[rB]` of the reference `R[rA]`; no register, no memory and no trap, whatever they hold (§4.16, 1.1) | — |
| 0x7F | `vmin.i32` | RRR | `rA` = the least of the `R[rC]` 4-byte signed elements from byte `R[rB+1]` of the reference `R[rB]`, sign-extended; of none, `0x7FFFFFFFFFFFFFFF` (§4.17, 1.1) | span, gen, epoch |
| 0x80 | `vmax.i32` | RRR | `rA` = the greatest of them; of none, `0x8000000000000000` (§4.17, 1.1) | span, gen, epoch |
| 0x81 | `vsel.i32` | RRR | `vsel.i64` over 4-byte signed elements: the indices of those in `[R[rC+1], R[rC+2]]` (64-bit bounds) to `(rA, rA+1)`; `rC` = their count (§4.17, 1.1) | span, gen, epoch, verb-alias |
| 0x82 | `vi2f.i32` | RRR | the `R[rC]` doubles at `(rA, rA+1)` = the `R[rC]` 4-byte signed elements of `(rB, rB+1)`, converted (§4.17, 1.1, float) | span, gen, epoch, verb-alias |
| 0x83 | `vdot2n.f32x16` | RRR | for each of `R[rC+3]` rows of `R[rC+2]` binary32 at `(rB, rB+1)`: the two results of `vdot2.f32x16` for the row and the span `(rC, rC+1)`, 16 bytes a row at `(rA, rA+1)` (§4.18, 1.1, float) | span, gen, epoch, verb-alias |

`gtu` and `geu` are `ltu` and `leu` with the operands swapped. There are no zero-extending loads: zero extension
is one `and` with a mask.

### 4.1 Narrow dynamic access — NORMATIVE

| mnemonic | form | semantics |
|---|---|---|
| `ldx.8/16/32 rA, rB, rC` | RRR | `rA = mem[ref rB + R[rC]]`, **sign-extended** (as `ld.N`) |
| `stx.8/16/32 rA, rB, rC` | RRR | `mem[ref rA + R[rC]] = rB`, truncated (as `st.N`) |

- **Same bound as `ldx.64`, at the access's own width W.** `R[rC]` is read unsigned, and `k > len || len − k < W`
  traps `span` before the deref; then the ordinary checks (§2). Two compares, never `k + W > len`, which wraps.
- **Byte order: guest memory is little-endian.** A byte read at `k` of a 64-bit value stored at `k` is its low
  byte.
- **Unaligned access is defined**, as for every memory instruction.

### 4.2 Callee-saved registers — NORMATIVE

| mnemonic | form | semantics |
|---|---|---|
| `save rA, rB` | RR | the current frame keeps `rA..rB`; that frame's `ret` restores them, then pops |

- `a <= b`, proved at load. One save per frame: a second traps `save` (18).
- The save area is `TRINE_SAVE_WORDS` = 16,384 words across all live frames; a save that would exceed it traps
  `save`. A constant of the specification, not of the machine.
- A frame that saved nothing restores nothing. A save at the top level is legal; a top-level `ret` restores it
  (§4.7), and nothing else does. Every `trine_vm_call` starts with no saved ranges.
- Registers keep one meaning in every frame: `save` copies, it does not rename.

### 4.3 Tail calls and unsigned compares — NORMATIVE

| mnemonic | form | semantics |
|---|---|---|
| `tail T` | target | end the current frame as `ret` does (restore and clear what it saved), then jump to `T`; the return address is unchanged |
| `ltu rA, rB, rC` / `leu rA, rB, rC` | RRR | unsigned `<` / `<=`, result 0 or 1 |

- `tail` never traps and pushes nothing; its target is proved at load like any other.

### 4.4 Data items and the function table — NORMATIVE

| mnemonic | form | semantics |
|---|---|---|
| `ldd rA, k` | a + imm18 | the reference to data item `k` (`k < n_items`, proved at load) |
| `callx rA` / `tailx rA` | R | `call` / `tail` to function-table entry `R[rA]`; an index not `< n_funcs` (read unsigned) traps `func` (19) |

- Each data item is a static pool object (§3); it is checked like any other object.
- Function-table entries are proved `< n_code` at load; a function pointer is an index, never an address.

### 4.5 Host requests — NORMATIVE

| mnemonic | form | semantics |
|---|---|---|
| `host K` | imm18 | stop with trap `host` (20) reporting `K`; `trine_vm_resume` continues at the next instruction |

- Resume keeps the call stack and the save area; it is refused (`TRINE_REFUSED`, no state change) unless the VM
  stopped at a `host` instruction of the same image, or at a budget stop (§4.8).
- `host` retires one step; steps accumulate across stops, so recorded replies replay exactly. The engine does not
  interpret `K`: the meaning of a request belongs to the host (§11 for the standard host).

### 4.6 The calling convention — NORMATIVE, frozen

The engine enforces none of this. Registers are global, and `call` saves only the return address. It is the
contract that lets separately written functions call each other: hand-written, agent-written or compiled.

| registers | role | who keeps them |
|---|---|---|
| `r0` | the result | the callee writes it |
| `r1`-`r7` | arguments, in order | the callee may change them |
| `r8`-`r15` | callee-saved | a function that writes any of them saves them with one `save` before its first write |
| `r16`-`r63` | scratch | nobody: a caller that needs a value across a call keeps it in its own `r8`-`r15` or in memory |

- **More results** than `r0` go through memory, or through `r1`-`r7` by that function's own documented contract.
- **A tail call's arguments** must lie outside the range the current frame saved, because `tail` restores before it
  jumps.
- **A function pointer** is a function-table index, passed and returned like any integer.
- **Host requests** follow the same shape: arguments in `r1`-`r7` (scalars or references to request objects), the
  reply in `r0`, and `K` names the service (§4.5).
- **A host calling in** with `trine_vm_call` passes arguments in `r1`-`r7` and reads the result from `r0`. The
  function it calls may end with `ret`, like any other (§4.7).
- **Stability:** changing any row of this table breaks every program written to it. A change needs a new version
  of this section and a migration note.

### 4.7 Returning to the host — NORMATIVE

- A `ret` that finds the call stack empty first restores what frame 0 saved (§4.2), then ends the run exactly as
  `halt` does: trap 0 (`none`) at that `ret`'s pc, one step retired. The frame the host entered has returned, and
  the host is its caller.
- Trap 5 (`ret-empty`) is never raised; its number stays, so the others keep theirs.
- `resume` after a top-level `ret` is refused, as after `halt`.

### 4.8 Steps and budgets — NORMATIVE

- **A step** is one instruction, except a verb (`vop`), which costs `1 + ceil(quantity / 8)`, its descriptor's
  quantity (validated per kind: elements, MACs, predicate evaluations, gathers); a `copy` of n bytes, which
  costs `1 + ceil(n / 64)` (§4.10); and a span reduction, a dot product, a selection (`vsel`), an elementwise
  instruction (`vmap`, `vzip`) or a grouping (`vgroup`) of n elements, which costs `1 + ceil(n / 8)` (§4.11 to
  §4.15), as a scan over n 4-byte elements does (§4.17); the dot products of n rows of d elements cost
  `1 + ceil(n·d / 8)` (§4.18). A budget therefore bounds work, not only instructions.
- **An instruction that traps costs one step:** it consumed its slot and produced no result. A verb that traps
  costs one step too.
- **A budget stops before an instruction it cannot cover**, with trap 7 (`step-budget`) at that instruction, not
  run and not counted. `trap_arg` is what it needs: 1, or the instruction's whole cost.
- **A budget stop resumes** (`trine_vm_resume`) at the instruction it did not run, with the call stack and saves
  intact; that may be the sentinel past the last word, which then traps `pc-overrun`. A host resuming with less
  than `trap_arg` stops again with nothing retired.
- **A budget of 0 means none.** Steps accumulate over a VM's life (`trine_vm_steps`); each call or resume has its
  own budget.
- **The JIT honours budgets exactly:** the same stop, the same count, with it on or off.
- **Trap 21, `interrupt`, is reserved**: a host asking a running VM to stop from another thread. Resumable, never
  changing a result. Not raised until the call that raises it exists.

### 4.9 Floating point — optional

- An engine built with floats (`build.sh float`) runs `0x60`-`0x6C` and the dot products `0x75`-`0x78` (§4.12); one
  built without them refuses, at load, an image that contains them, naming the instruction. `trine caps` says which.
- **binary32 (1.1):** `s2f` and `f2s` read and round to 32-bit floats. A binary32 `+ - × ÷` or square
  root is the binary64 operation on the widened values followed by `f2s`, exactly: binary64 has more than
  2 × 24 + 2 bits, so rounding twice gives the binary32 result.
- Values are binary64 bit patterns in the ordinary registers: no float register file, no tagging, so `mov`,
  `ld.64` and `st.64` need no float forms.
- The same answer on every machine: **every NaN an instruction or a verb computes is the canonical
  `0x7FF8000000000000`** (a float `SCAN`'s sum included). Three instructions compute nothing and pass bits on:
  `fneg` flips the sign bit of what it is given, a NaN too, and `vmin.f64` and `vmax.f64` answer one of their
  elements with its bits unchanged (`float_nan_except`; the others are `float_nan_all`). Nothing is fused
  into a multiply-add unless the instruction says so (`vdot.f32x16` and `vdot2.f32x16`, §4.12); rounding is to nearest even, and no instruction changes it.
- `f2i` of a NaN or of a value outside i64 traps `float-domain` (17), because hardware disagrees there. Float
  division by zero does not trap: IEEE gives it an answer.

### 4.10 Copying — NORMATIVE (an addition in 1.1)

| mnemonic | form | semantics |
|---|---|---|
| `copy rA, rB, rC` | RRR | `R[rC]` bytes from reference `R[rB]` at offset `R[rB+1]` to reference `R[rA]` at offset `R[rA+1]` |

- **As if through a temporary:** overlapping ranges in one object are defined (memmove). No register is written.
- **Pairs:** `rA` and `rB` each name a pair, a reference and its offset, so both must be at most `r62`; the
  assembler and the loader refuse `r63`.
- **Checks,** in this order, trapping at the first that fails and writing nothing: the source, then the
  destination. Each gets §4.1's two-compare test at width n (the offset and n are read unsigned: `k > len ||
  len - k < n` traps `span`), then §2's checks. A copy of 0 bytes still checks both references.
- **Steps:** `1 + ceil(n / 64)`; an n above 65,534 costs 1 and traps `span`. A budget that cannot cover all of
  it stops before it (§4.8).
- **An engine without it** (1.0) refuses at load an image that contains it.

### 4.11 Span reductions — NORMATIVE (an addition in 1.1)

`vsum.i64`, `vmin.i64`, `vmax.i64`, `vmin.f64` and `vmax.f64`, each `op rA, rB, rC`: `rA` = the reduction of the
n = `R[rC]` elements, 8 bytes each and little-endian, of reference `R[rB]` from byte offset `R[rB+1]` (any offset;
no alignment).

- **Results:** the sum wraps mod 2^64; the least and greatest are signed. The `.f64` forms order by IEEE 754's
  totalOrder (-NaN by payload < -inf < ... < -0 < +0 < ... < +inf < +NaN by payload), the signed order of the key
  `x ^ ((x >> 63) >>> 1)`, and return the chosen element's bits unchanged; they do no float arithmetic, so every
  engine runs them. With n = 0: `vsum.i64` 0, `vmin.i64` and `vmin.f64` `0x7FFFFFFFFFFFFFFF`, `vmax.i64`
  `0x8000000000000000`, `vmax.f64` `0xFFFFFFFFFFFFFFFF`.
- **Pair:** `rB` names a reference and its offset, so it must be at most `r62`; the assembler and the loader refuse
  `r63`.
- **Checks,** in this order, trapping at the first that fails and writing nothing: an n above 8,191 traps `span`;
  then §4.1's two-compare test at width 8n (`k > len || len - k < 8n` traps `span`), then §2's checks. An n of 0
  still checks the reference.
- **Steps:** `1 + ceil(n / 8)`; an n above 8,191 costs 1 and traps. A budget that cannot cover all of it stops
  before it (§4.8).
- **Any grouping gives the same bits,** so an engine may use any vector width: §5.1's lane rule is for float sums.
- **An engine without them** (1.0) refuses at load an image that contains one.

### 4.12 Dot products — NORMATIVE (an addition in 1.1, float engines)

`vdot.f32`, `vdot.f32x16`, `vdot2.f32` and `vdot2.f32x16`, each `op rA, rB, rC`: the dot product of two spans of n
binary32 elements (4 bytes each, little-endian, any offset): x from reference `R[rB]` at byte offset `R[rB+1]`, y
from `R[rC]` at `R[rC+1]`. **`R[rA]` holds n on entry**; after, `rA` holds x·y, and the `vdot2` forms write `rA+1`
= x·x as well. A result is the binary32 sum widened to binary64, exactly; a NaN is `0x7FF8000000000000`.

- **The orders** (`rnd` rounds to binary32, to nearest even; `fma(a, b, c)` rounds `a × b + c` once):
  - `.f32`: `s = +0`; then `s = rnd(s + rnd(x[i] × y[i]))` for i = 0 to n − 1. Nothing is fused.
  - `.f32x16`: sixteen accumulators `A[0..7]` and `B[0..7]` from +0; for each full block of 16 elements from j,
    lane l = 0 to 7: `A[l] = fma(x[j+l], y[j+l], A[l])` and `B[l] = fma(x[j+8+l], y[j+8+l], B[l])`. Then
    `T[l] = rnd(A[l] + B[l])`; `s = T[0] + T[1] + ... + T[7]`, left to right, each sum rounded; then the remaining
    `n mod 16` elements as `.f32` from s.
  - x·y and y·x are the same bits (multiply and fused multiply-add commute). A machine without a fused
    multiply-add must still give `fma`'s single rounding (an exact emulation, as the reference interpreter's).
- **Pairs:** `rB` and `rC` each name a reference and its offset, so both must be at most `r62`; so must the
  `vdot2` forms' `rA`. The assembler and the loader refuse `r63` there.
- **Checks,** in this order, trapping at the first that fails and writing nothing (`rA` keeps n): an n above 16,383
  (as unsigned) traps `span`; then x, then y, each by §4.1's two-compare test at width 4n (`k > len || len - k <
  4n` traps `span`) and §2's checks. An n of 0 still checks both references, and gives +0 (and +0).
- **The inputs are read before any result is written,** so `rA+1` may be one of the instruction's own registers.
- **Steps:** `1 + ceil(n / 8)`, paired or not; an n above 16,383 costs 1 and traps. A budget that cannot cover all
  of it stops before it (§4.8).
- **An engine without them** (1.0, or one built without floats) refuses at load an image that contains
  one, naming it.

### 4.13 Selection — NORMATIVE (an addition in 1.1)

`vsel.i64` and `vsel.f64`, each `op rA, rB, rC`: of the n = `R[rC]` elements, 8 bytes each and little-endian, of
reference `R[rB]` from byte offset `R[rB+1]` (any offset), element i **passes** when `R[rC+1] <= key(i) <=
R[rC+2]`, signed. `key(i)` is the element (`.i64`) or its totalOrder key `x ^ ((x >> 63) >>> 1)` (`.f64`, §4.11's).
The indices of the passing elements, ascending, are written as 4-byte little-endian integers to reference `R[rA]`
from byte offset `R[rA+1]` (any offset), and `rC` = their count. **`R[rA]` = 0 asks for the count only:** nothing is
written, and the destination is not checked.

- **IEEE 754's compares are ranges of keys,** since totalOrder is the signed order of the key: `x > t` is
  `[key(t) + 1, key(+inf)]`, `x >= t` is `[key(t), key(+inf)]`, and `<` and `<=` the same from `key(-inf)`; `x == t`
  is `[key(t), key(t)]`, and for t = ±0 `[key(-0), key(+0)]` = `[-1, 0]` (as `>` from +0 and `<` from -0). A NaN's
  key lies outside every range that ends at an infinity's, so no such range selects one. `!=` is two ranges. No
  float arithmetic: every engine runs both forms.
- **The destination's bytes past the count are unchanged.** A range whose low bound is above its high selects none.
- **Operands:** `rA` and `rB` name a reference and its offset (at most `r62`), `rC` the count and the two bounds
  (at most `r61`); the assembler and the loader refuse the rest.
- **Checks,** in this order, trapping at the first that fails and writing nothing (`rC` keeps n): an n above 8,191
  traps `span`; then the source by §4.1's two-compare test at width 8n and §2's checks; then, unless `R[rA]` = 0, the
  destination the same way at width 4n (and writable, as a store's); then, if the two byte ranges overlap,
  `verb-alias`. An n of 0 still checks both references.
- **Steps:** `1 + ceil(n / 8)`, as §4.11's; an n above 8,191 costs 1 and traps. A budget that cannot cover all of it
  stops before it (§4.8).
- **An engine without them** (1.0) refuses at load an image that contains one.

### 4.14 Elementwise — NORMATIVE (an addition in 1.1)

`vmap.i64` and `vzip.i64`, each `op rA, rB, rC`, run over n = `R[rC]` elements, 8 bytes each and little-endian: s(i)
of reference `R[rB]` from byte offset `R[rB+1]`, d(i) of reference `R[rA]` from byte offset `R[rA+1]` (any offsets).
With op = `R[rC+1]`, **`vmap.i64`** writes d(i) = s(i) op `R[rC+2]`, and **`vzip.i64`** d(i) = d(i) op s(i).

- **The operations:** 0 add, 1 sub (the left operand less the right: s(i) - x, d(i) - s(i)), 2 mul (the low 64 bits
  of the product), all three wrapping; 3 min and 4 max, signed; 5 and, 6 or, 7 xor. No other value is one: an op
  above 7, read unsigned (so any negative one), traps `verb`.
- **In place is allowed:** the destination may be the source's very bytes (the same object and offset); each element
  is read before it is written. Any other overlap traps `verb-alias`. The bytes past the n elements are unchanged.
- **Operands:** `rA` and `rB` name a reference and its offset (at most `r62`); `vmap`'s `rC` names the count, the
  operation and the operand (at most `r61`), `vzip`'s the count and the operation (at most `r62`); the assembler and
  the loader refuse the rest. Neither writes a register.
- **Checks,** in this order, trapping at the first that fails and writing nothing: an n above 8,191 traps `span`; then
  the op (`verb`); then the source by §4.1's two-compare test at width 8n and §2's checks; then the destination the
  same way, writable, as a store's; then a partial overlap, `verb-alias`. An n of 0 still checks both references.
- **Steps:** `1 + ceil(n / 8)`, as §4.11's; an n above 8,191 costs 1 and traps. A budget that cannot cover all of it
  stops before it (§4.8).
- **An engine without them** (1.0) refuses at load an image that contains one.

### 4.15 Grouping — NORMATIVE (an addition in 1.1)

`vgroup.f64 rA, rB, rC` counts and accumulates n rows into a table of slots, by key. It is an instruction of engines
with floating point (§4.9). Each operand names four registers:

- `rA`, the table: a reference, a byte offset, its count of slots, and the count of groups so far (`R[rA+3]`, read
  and written).
- `rB`, the keys and the values: a reference and a byte offset for the keys, then the same for the values; n
  binary64 each, little-endian.
- `rC`: n (written: the rows taken), the op, the least key (a 64-bit integer), and the first row's number.

**The table,** from its offset: a slot is 16 bytes, a u32 count of rows, a u32 number of its first row, and 8 bytes
of aggregate. After the slots comes the list, one u32 a slot: the slots in the order they were first met.

**Each row** i, from 0, in order. Its key must be a whole number: a binary64 that has the same bits after it is
converted to a 64-bit integer and back (so not a fraction, a -0, a NaN, an infinity or a magnitude of 2^63 or more;
-2^63 is one). Its slot is the key less the least key, wrapping, and must be below the count of slots, unsigned. At
the first row where either fails the instruction ends: that row and the rows after it are not taken. Otherwise, in
the row's slot:

1. If its rows are 0: its first row = the first row's number + i (the low 32 bits); if the groups are below the
   count of slots, the slot's number is written in the list at place `groups`; the groups grow by 1; and for op 2
   and op 3 the aggregate = the value's bits.
2. Its rows grow by 1 (32 bits, wrapping: a slot whose rows wrap to 0 is found as never met by the next row).
3. Op 0, count: nothing more. Op 1, sum: the aggregate = the aggregate + the value, as `fadd` (a NaN is the
   canonical one). Op 2, least: the aggregate = the value if the value is below it, as `flt`. Op 3, greatest: the
   value if the aggregate is below the value. A comparison with a NaN is false, so a NaN is never taken and a NaN
   aggregate stays.

At the end `R[rC]` = the rows taken, then `R[rA+3]` = the groups; every operand is read before either is written.

- **The op:** above 3, read unsigned (so any negative one), traps `verb`.
- **Operands:** each names four registers, so each is at most `r60`; the assembler and the loader refuse the rest.
- **Checks,** in this order, trapping at the first that fails and writing nothing: an n above 8,191 traps `span`;
  then the op (`verb`); then a count of slots above 3,276 (`span`); then the keys by §4.1's two-compare test at
  width 8n and §2's checks; then the values the same way (for op 0 too, which reads none); then the table at width
  20 times its slots, writable, as a store's; then, when n and the slots are both above 0, the table's bytes
  overlapping the keys' or the values' (`verb-alias`). With no row or no slot there are no bytes to overlap.
- **What is written:** the slots of the rows taken and the list's places filled; no other byte of the table.
- **Steps:** `1 + ceil(n / 8)`, however many rows are taken; an n above 8,191 costs 1 and traps. A budget that
  cannot cover all of it stops before it (§4.8).
- **An engine without floating point** refuses at load an image that contains one, as does a 1.0
  engine.

### 4.16 Asking ahead — NORMATIVE (an addition in 1.1)

`ahead rA, rB, rC` asks the machine to bring near the memory that holds `R[rC]` bytes from byte `R[rB]` of the
reference `R[rA]`, without waiting for it. It changes no register and no byte of memory, and it raises no trap
whatever its three registers hold: a null, a freed or a forged reference, any offset, any count. It costs one step.

- **It is no part of a program's meaning.** A program gives the same registers, memory and traps with every
  `ahead` taken out, and the same steps but for the one each costs. What it changes is how long a later read of
  those bytes waits.
- **What an engine does** is its own choice inside one rule: it may ask the processor for lines of the VM's own
  memory and of the bytes lent to it (§9), and for no other address. This engine takes the place to be the
  reference's offset field plus `R[rB]`, with no test of the span, the generation or the epoch; asks for the
  lines of at most 4,096 bytes from there, cut at the end of the VM's memory or of the lent bytes; and does
  nothing when the place is in neither. It reads no header and no byte.
- **Why the rule:** a request for any address would let a program time the host's address space.
- **Every engine has it** (integer and float) from 1.1; a 1.0 engine refuses at load an image that
  contains one.

### 4.17 Scans over 4-byte elements — NORMATIVE (an addition in 1.1)

`vmin.i32`, `vmax.i32`, `vsel.i32` and `vi2f.i32`, each `op rA, rB, rC`, read n = `R[rC]` elements of 4 bytes
each, little-endian and signed, of reference `R[rB]` from byte offset `R[rB+1]` (any offset; no alignment). A
column of whole numbers that fit 32 bits is half the memory of the same column in 8-byte elements.

- **`vmin.i32`, `vmax.i32`:** `rA` = the least or the greatest element, sign-extended to 64 bits. With n = 0:
  `0x7FFFFFFFFFFFFFFF` and `0x8000000000000000`, as §4.11's. `rB` is at most `r62`.
- **`vsel.i32`** is §4.13's `vsel.i64` over these elements: element i passes when `R[rC+1] <= x(i) <= R[rC+2]`,
  the element sign-extended and the bounds 64-bit signed numbers as they stand. A bound past 32 bits is not cut
  to 32: a low bound above 2^31 - 1, or a high bound below -2^31, selects none. The indices go as 4-byte
  integers to reference `R[rA]` from byte offset `R[rA+1]`, `rC` = their count, and `R[rA]` = 0 asks for the
  count only; the destination's bytes past the count are unchanged. Operands as `vsel.i64`'s (`rA` and `rB` at
  most `r62`, `rC` at most `r61`).
- **`vi2f.i32`** (float engines): the n doubles at reference `R[rA]` from byte offset `R[rA+1]` = the n
  elements, each converted (exactly: every 32-bit integer is a double). No register is written. None of the
  three registers may be `r63` (`vzip`'s rule; `rC+1` is not read).
- **Checks,** in this order, trapping at the first that fails and writing nothing: an n above 16,383
  (`vi2f.i32`: above 8,191) traps `span`; then the source by §4.1's two-compare test at width 4n and §2's
  checks; then the destination (`vsel.i32` unless `R[rA]` = 0, at width 4n; `vi2f.i32` at width 8n) the same
  way and writable, as a store's; then, if the two byte ranges overlap, `verb-alias` (with n = 0 there are no
  bytes, so none). An n of 0 still checks the references.
- **Steps:** `1 + ceil(n / 8)`, as §4.11's; an n above the limit costs 1 and traps. A budget that cannot cover
  all of it stops before it (§4.8).
- **There is no `vsum.i32` and no grouping by 4-byte keys.** `vi2f.i32` into a buffer is the way from a 4-byte
  column to the instructions that take 8-byte elements (`vsel.f64`, `vgroup.f64`, the `.f64` reductions).
- **Every engine has the first three** from 1.1, and float engines `vi2f.i32`. A 1.0 engine, and
  an engine without floats given `vi2f.i32`, refuses the image at load.

### 4.18 Dot products of many rows — NORMATIVE (an addition in 1.1, float engines)

`vdot2n.f32x16 rA, rB, rC` is §4.12's `vdot2.f32x16` over n rows against one y, its results written to memory.
With d = `R[rC+2]` and n = `R[rC+3]`: the rows are n·d binary32, one row after another, from byte offset
`R[rB+1]` of reference `R[rB]`; y is the d binary32 from byte offset `R[rC+1]` of reference `R[rC]`; the
destination is 16n bytes from byte offset `R[rA+1]` of reference `R[rA]`. Any offsets; no alignment.

- **Result:** for each row i in turn, the 16 bytes at 16i of the destination are the two binary64 that
  `vdot2.f32x16` gives in `rA` and `rA+1` for that row and y: the row's dot product with y, then with itself
  (§4.12's 16-lane order, fused, widened; a NaN is the canonical one). The same bits. No register is written.
- **Operands:** `rA` and `rB` each name a pair and `rC` four registers; none of the three may be past `r60`.
- **Checks,** in this order, trapping at the first that fails and writing nothing: d, n or n·d above 16,383
  traps `span`; then the rows by §4.1's two-compare test at width 4nd and §2's checks; then y the same way at
  width 4d; then the destination at width 16n and writable, as a store's; then, if the destination's bytes
  overlap the rows' or y's, `verb-alias` (a span of no bytes overlaps nothing). The rows may overlap y: a row
  may be y. With no rows, or rows of no elements, the three references are still checked; n rows of no
  elements write n pairs of +0.
- **Steps:** `1 + ceil(n·d / 8)`; over the limit it costs 1 and traps. A budget that cannot cover all of it
  stops before it (§4.8).
- **The limits are an object's:** the rows are one span, so 16,383 elements in all (42 rows of 384, 21 of
  768), and a destination holds 4,095 rows.
- **Every machine gives the same bits.** Where the processor has no AVX2 and FMA the interpreter runs it, by
  §4.12's exact emulation.
- **Float engines have it** from 1.1. A 1.0 engine, and an engine without floats, refuses the
  image at load.

## 5. Verbs

> **Deprecated in 1.1.** `vop` works unchanged through 1.x and will not be in 2.0; new programs should use the span
> instructions (§4.11-§4.14), which are compiled inline.

A verb is one instruction, `vop rA`, that runs a data-parallel operation described by a 64-byte descriptor
(`TRINE_DESC_BYTES`) in guest memory. `docs/VERBS.md` is normative for the descriptor's layout and for each kind's
operands, limits and traps.

- **Kinds:** 1 `ELEMENTWISE`, 2 `MAC`, 3 `SCAN`, 4 `FSCAN`, 5 `GROUP`, 6 `GATHER`, 7 `FUSE`. (Kind 8 and
  accumulators 6 and 7 are unassigned and trap `verb`, as any unknown kind does.)
- **Accumulators:** 1 `I32`, 2 `I64`, 3 `F64` (float engines only), 4 `I16`, 5 `I8`, each where its kind allows.
- **Checks before work.** The descriptor is checked like any object (§2), its reserved word must be 0, its kind,
  accumulator, quantity and shape must agree, and every operand is checked through the same deref as an access,
  all before anything is written. **A verb that traps has written nothing.** A malformed descriptor traps `verb`
  (15); a destination that overlaps a source in a way the kind does not partition identically traps
  `verb-alias` (16). An overlap is of bytes: the two operands' ranges, each from its reference's offset for the
  bytes the verb uses, share at least one (a reference a program computed can overlap another partly:
  `trap_verb_alias_shifted`). MAC's C may share none with A or B. ELEMENTWISE's destination may be its source
  exactly, in place, and may otherwise share none with it. Every other kind writes its destination after its
  work, on one thread, and it may overlap anything. The overlap is checked after the descriptor's shape and before
  the operands.
- **Cost:** `1 + ceil(quantity / 8)` steps (§4.8).
- **The result does not depend on how it ran.** Dispatch may run a verb serially or across a pool of workers,
  from thresholds it measures on the machine (`trine_calibrate`); the choice changes no byte of the result, no
  step and no trap. Integer accumulation is exact in any grouping. A float accumulation follows §5.1.

### 5.1 Float reduction order — NORMATIVE

Integer accumulators may be grouped freely because addition is associative. A float accumulator may not, so the
grouping is **specified here rather than left to the machine.** Two rules, at two levels, both properties of the
*descriptor*:

1. **Per chunk, not per worker.** A partial belongs to a chunk index; chunk partials combine in ascending chunk
   order. `nchunk` is declared in the descriptor, so no worker count can perturb it.
2. **Per logical lane, not per hardware lane.** Within a chunk, row `i` accumulates into lane `i mod LANES`, and
   the `LANES` partials combine in ascending lane order. **`LANES = 8`, and it is a constant of this
   specification — not of the machine.**

An implementation may use any vector width. AVX2 realises the eight lanes as two 4-wide registers, AVX-512 as one
8-wide register, NEON as four 2-wide, and a scalar build as `acc[i & 7]`. All four compute the same grouping, so
all four produce the same bytes. **A kernel whose grouping follows the hardware width is non-conforming**, however
fast: its answer changes on rebuild for a wider machine.

**Predicate accumulation is masked, not branched.** A failing row contributes `+0.0` rather than being skipped.
This is bit-identical, since an accumulator that starts at `+0.0` can never hold `-0.0`. NaN fails `v > thresh`,
so it is excluded from both count and sum.

## 6. The JIT

A JIT is optional; today there is one for x86-64 only. `trine_jit_build` compiles an image once, and runs only
read it. **A run with a JIT is indistinguishable from one without:** the same registers, memory, traps, trap
`pc`s, `trap_arg`s and step counts, including where a budget stops. Nothing about the code it emits, or which
instructions it compiles, is specified. Without a code generator, `trine_jit_build` returns NULL and the VM
interprets: a NULL JIT is always valid.

## 7. Image format and validate-on-load

`docs/IMAGE.md` is normative. In brief: magic `TRN0`, version 4, a 40-byte header, then code, constants, the
function table, the data items, and optional typed sections. The loader proves everything it can before anything
runs, so a rejected image never executes an instruction:
- the file is exactly as long as its header says, and every flag bit it does not define is 0;
- every opcode has a row in §4 and every field a form does not use is 0;
- every branch target, function-table entry and `entry` lies in the code, which holds 1 to 16,777,216 words
  (2^24); a branch reaches 131,071 words either way, and farther goes through the function table;
- every constant and data-item index is in range; the data items fit the memory the image declares;
- `n_mem` is 64 bytes to 2 GiB (`TRINE_MAX_MEM`; 32 MiB in 1.0), a multiple of 8;
- a typed section of an unknown type is skipped, unless bit 31 marks it required, and then the image is refused.
  Type 1, EXPORTS, names the functions a host may call; types 2 to 4 are reserved.

An engine loads only version 4: an image of an older version is refused with its version named, and is
reassembled from source.

## 8. The embedding API

`src/trine.h` is normative: its calls, their arguments and return values, and the comment that states each
contract. Generation 1 (`TRINE_API`).

- **Objects are opaque**: `TrineImage`, `TrineVM`, `TrineJit`, `TrinePool`. A host holds pointers and reads a VM
  through calls, never through a layout.
- **A session:** `trine_image_load` validates (§7); `trine_vm_new` makes a VM bound to one image, borrowing the
  image, a pool (NULL: verbs run serially on the calling thread) and a JIT (NULL: interpreted), with
  `TrineOptions` (its `size` field lets an older host pass a smaller struct; a field an engine does not know is
  refused); `trine_vm_call` runs from an instruction with a budget, `trine_vm_resume` continues after a host
  request or a budget stop; `trine_vm_free`, `trine_image_free`.
- **The memory size** is the image's, or more by `TrineOptions.mem`, never less, at most `TRINE_MAX_MEM`.
- **The call depth** is `TRINE_CALL_DEPTH` (1,024), or `TrineOptions.depth` from 1 to `TRINE_MAX_DEPTH` (1.1). A
  depth decides where `call` and `callx` trap `call-depth`, so a run at another depth is a different run: a host
  that records one must give the same depth to replay it.
- **Data in and out:** `trine_host_put` copies bytes into a new arena object and returns its reference;
  `trine_host_get` resolves a reference through the same checks a guest access makes (§2).
- **Errors,** stated per call in `trine.h`: `TRINE_REFUSED` (-1) is a request refused with nothing changed (an
  option out of range, an entry outside the code, a resume that is not allowed); a call that runs guest code
  returns a trap code (Appendix B); `trine_vm_new` and `trine_host_put` return `TRAP_ALLOC` when memory cannot be
  had; `trine_image_load` returns non-zero with the reason in its error buffer.
- **Threads:** a VM belongs to one thread at a time; a pool must not be called from two host threads at once.

## 9. Determinism — the contract

**The same inputs give the same bytes.** The inputs of a run are: the image; the memory size; the entry and the
registers the host set; every budget; every reply and every `trine_host_put` the host made. Given the same
inputs, two runs end with the same registers, memory, trap, trap `pc`, `trap_arg` and step count:
- on Windows, macOS and Linux, on x86-64 and arm64;
- with any number of workers, or none;
- with the JIT, SIMD and loop hoisting each on or off;
- with floats, where NaN results are canonical (§4.9) and float reductions follow §5.1;
- under any 1.x release that runs the image: a later release changes a result only to fix a bug or by reopening
  the freeze (§0), and its CHANGELOG names the change.

A budget decides only where a run pauses: a run resumed in slices ends exactly as one unbounded run does.

**The machine's free memory is not an input, and the promise is for runs that get their memory.** When the
host cannot allocate what a run needs, the run ends in a trap another machine would not give: `verb` (15) from
`SCAN`, `FSCAN`, `FUSE`, `GATHER` and `GROUP`, whose working memory is the host's; `alloc` (12) from `save`,
and from the placing of an image's data items at `pc` 0. It is the embedder's failure, reported as these
traps, and no wrong answer is given: a verb that traps has written nothing (§5).

**Not promised:** how long anything takes, or which strategy Dispatch chooses. The same answer everywhere, not the
same speed.

## 10. Conformance

The conformance suite is `tests/run.sh` with what it runs:
- the conformance programs (`tests/conformance`), each with an expectation worked out by hand or by a separate model;
- the determinism gates, which run a program at 1, 2, 4 and 12 workers and require identical output;
- the assembler's rejections (`tests/asmfail`), the reach reports (`tests/reach`), and the serving tests;
- the C suites: the loader, serving, the run log, the image, budgets and references;
- `tests/spec_check.sh`, which checks this document against the code.

An engine conforms when the suite passes interpreted, and also with its JIT where it has one. Continuous
integration runs the suite interpreted, compiled, with floating point and with undefined behaviour trapped, and fuzzers compare the interpreter with the
JIT on mutated images and on allocator sequences.

## 11. The standard host — NORMATIVE for `host/`

The standard host answers `host K` requests (§4.5) for a guest, under grants an operator gives. It is a layer:
`host/stdhost.c`, linked by the CLI and by any embedder that wants it. The core engine does not depend on it.

### 11.1 A request

- The guest executes `host K` with arguments in `r1`-`r7` (§4.6; each service below names the ones it reads). The
  host answers in `r0` and resumes it; no other register changes.
- `r0 >= 0` is success: a value or a byte count. `r0 < 0` is an error from §11.3.
- **A request never traps the guest.** A malformed or denied request is an error value the program can handle.
  Traps remain what they are, a program asking for something that cannot exist.

### 11.2 Request numbers

| `K` | owner |
|---|---|
| 0 | never valid: answered `UNSUPPORTED` |
| 1-4095 | the standard host; an unassigned number is answered `UNSUPPORTED` |
| 4096-262143 | the embedder's own services; the standard host leaves them unanswered (the CLI, which has none, ends the run at that stop, inspectable) |

### 11.3 Errors

| `r0` | name | meaning |
|---|---|---|
| -1 | `DENIED` | the service, or that handle, was not granted |
| -2 | `BAD_HANDLE` | no such handle, or the wrong direction (reading stdout) |
| -3 | `BAD_REQUEST` | a malformed argument: a buffer that is not a live reference, a count outside it, an unknown selector |
| -4 | `NOT_FOUND` | the thing named does not exist (an argument index past the end) |
| -5 | `LIMIT` | a grant's limit would be exceeded |
| -6 | `IO` | the host's own I/O failed |
| -7 | `UNSUPPORTED` | no such standard service |

### 11.4 Handles

Handles are small integers, per VM instance. How many a host keeps open is the host's limit, not the
specification's: the standard host's is 64, streams included, and an `OPEN` past it answers `LIMIT`.
- **The streams:** 0 is standard input (read), 1 standard output (write), 2 standard error (write). Each exists
  only if granted.
- **Granted directories:** handles from 3 upward, in grant order.
- **Files:** each `OPEN` takes the lowest free handle above those.
- A closed handle is free again.

### 11.5 Services, part 1

| `K` | name | arguments | `r0` on success |
|---|---|---|---|
| 1 | `READ` | `r1` handle, `r2` buffer, `r3` maximum bytes | bytes read; 0 is end of input |
| 2 | `WRITE` | `r1` handle, `r2` buffer, `r3` bytes | bytes written |
| 3 | `ARGC` | none | the number of program arguments |
| 4 | `ARG` | `r1` index from 0, `r2` buffer, `r3` maximum bytes | the argument's full length; `min(length, r3)` bytes are copied, so a longer one is detectable |
| 5 | `CLOCK` | `r1`: 0 monotonic, 1 wall (since the Unix epoch) | nanoseconds |
| 6 | `RANDOM` | none | 63 random bits (always `>= 0`) |

- **Buffers.** `r2` is a reference the guest could itself access. The host resolves it through the same check a
  guest access makes, so it can never reach past the object. `0 <= r3 <=` the object's length, or the reply is
  `BAD_REQUEST`.
  - A request that reads the buffer (`WRITE`, a path, a handle list) makes the check a load makes
    (`trine_host_get`).
  - A request that fills the buffer (`READ`, `ARG`) makes the check a store makes (`trine_host_get_w`, since
    1.1). A buffer in memory lent read-only (§3.1) is therefore `BAD_REQUEST`, and nothing is written: the host
    cannot store where the guest could not. A replay stops, as diverged, at a recorded request whose buffer it
    may not fill.
- **Randomness** is splitmix64 seeded by the grant: `state += 0x9E3779B97F4A7C15; z = state; z = (z ^ (z >> 30))
  * 0xBF58476D1CE4E5B9; z = (z ^ (z >> 27)) * 0x94D049BB133111EB; z ^= z >> 31`, and the reply is `z >> 1`. The same
  seed gives the same sequence everywhere.

### 11.6 Grants

Nothing is ambient: a service or handle not granted answers `DENIED`. On the CLI:

    --grant stdin | stdout | stderr | clock | random:SEED      (repeatable)
    -- ARG ...                                                 program arguments (always visible: ARGC, ARG)

An embedder grants the same through `trine_stdhost_grant`.

### 11.7 Recording and replay

- **Recording is on by default.** The host library keeps every request and reply in memory, up to 16 MiB. Past
  that the log stops and is marked truncated. `--record FILE` saves it.
- **`--replay FILE`** answers every request from the log and touches nothing the guest reads: no input, no clock,
  no randomness. A `WRITE` that succeeded in the log is written again to the same stream, so a replay prints what
  the run printed. Grants are not consulted, because the log holds the original answers, denials included.
- **Divergence.** If a request's `K` or any of `r1`-`r7` differs from the next entry in the log, or the log is
  exhausted, the replay stops at that request. It reports the request number, and the VM is left at the host stop.
  A replayed run therefore reproduces the original exactly, steps included, or says where it parted.
- **Refused before it starts** (version 2): a truncated log; a log of another version; a log whose image digest is
  not the image's, when the host was given the image's bytes; and, at the first request, a VM whose memory is not
  the log's. Each refusal says which.
- **Log format, version 2**, little-endian. A 96-byte header:

  | offset | field |
  |---|---|
  | 0 | the magic `TRINEREC` |
  | 8 | u32 version, 2 |
  | 12 | u32 flags: bit 0, truncated |
  | 16 | the image's SHA-256, 32 bytes (`sha256sum` of the image file), or zeros if the host was not given it |
  | 48 | the engine release, ASCII, zero-padded to 16 bytes (informational: a replay does not refuse another release) |
  | 64 | u32 the stream and service grants (§11.6 bits) |
  | 68 | u32 how many directories were granted |
  | 72 | u64 which of them are writable: bit `i` is handle `3 + i` |
  | 80 | u64 RANDOM's seed, or 0 |
  | 88 | u32 the VM's memory in bytes, taken at the first request (0 if none was made) |
  | 92 | u32 0 |

  Then entries, each: u32 `K`, u32 `d`, i64 `r1` to `r7`, i64 `r0`, u32 `n`, u32 0, and the `n` bytes the host
  wrote into guest memory (`READ` and `ARG` data). Directory paths are not recorded: a replay never touches the
  filesystem, and a saved log should not carry the operator's paths.
  - `d` is FNV-1a 32 over what the guest sent: a `WRITE`'s data, an `OPEN`'s mode byte followed by its path, or a
    `WAIT`'s handle list. Otherwise it is 0, and so is the digest of a buffer that is not a live reference.
  - A replay compares `d` with the request, so a changed path or changed output is a divergence too.
- Version 1 had a 16-byte header and kept only `r1`-`r3`; it is refused, with that reason.

### 11.8 Threat model, part 1

- The guest is untrusted, and the host and the operator are trusted.
- The guest reaches host state only through the services above. Every byte crosses through a checked reference.
- Denial is a value; a malformed request is a value; neither can crash the host or be turned into a read outside
  the buffer.
- Part 2 (files) adds the directory rules: no `..`, no absolute paths, no symlink out of a grant.

### 11.9 Part 2: files inside a granted directory

A program opens files only below a directory the operator granted. Every way out is refused.

| `K` | name | arguments | `r0` on success |
|---|---|---|---|
| 7 | `OPEN` | `r1` a directory handle, `r2` the path buffer, `r3` its length, `r4` mode: 0 read, 1 write | a new handle |
| 8 | `CLOSE` | `r1` a file handle | 0 |
| 9 | `SIZE` | `r1` a file handle | its size in bytes |

`READ` and `WRITE` (§11.5) work on file handles: `READ` on one opened to read, `WRITE` on one opened to write.

- **The end of a file is not final**. A `READ` at the end answers 0, and a later `READ` answers the
  bytes written there since.
- **A `WRITE` answers what arrived**, for a file and for a stream: `IO` when the bytes did not reach
  where they were going (a full disk, a pipe whose reader has closed it), never the count that was asked for.

**Grants.** `--grant dir:PATH` grants reading below `PATH`, and `--grant dir:PATH:rw` writing as well. The first
directory granted is handle 3, the next 4, and so on. A write-mode `OPEN` in a read-only grant is `DENIED`.

**Paths,** the same rules on every platform so that a program gets the same answer everywhere. A path is 1 to
1,024 bytes of `/`-separated components, each 1 to 255 bytes. It is `BAD_REQUEST` if it:
- starts with `/`, or has an empty component (`//`, or a trailing `/`);
- has a component `.` or `..`;
- holds a backslash, a `:`, or a byte below 0x20;
- holds one of `< > " | ? *`: with the line above, every character Windows cannot hold in a name;
- is not UTF-8 as Unicode defines it: a byte `0xC0`, `0xC1` or `0xF5` to `0xFF`, an overlong form, a
  surrogate (U+D800 to U+DFFF), anything above U+10FFFF, or a sequence cut short;
- has a component ending in `.` or a space;
- has a component that is a Windows device name (`CON`, `PRN`, `AUX`, `NUL`, `COM0`-`COM9`, `LPT0`-`LPT9`, `COM` or
  `LPT` followed by a superscript `¹`, `²` or `³`, `CONIN$`, `CONOUT$`, `CLOCK$`), in any case, with or without an
  extension, and with or without spaces before the extension.

**Not the same everywhere: the case of letters.** A name that passes the rules is compared as the file system
compares names. `HELLO.TXT` opens `hello.txt` on Windows and on a macOS volume that ignores case, and is `NOT_FOUND`
on Linux. A program that must run the same everywhere spells a name one way. Only a recorded run (§11.7) is the
same on every system whatever the files are.

**Resolution.**
- **Reading:** the file is followed through any links. Its real location must lie below the granted directory's
  real location, or the answer is `DENIED`.
- **Writing:**
  - The parent must exist and be a directory (`NOT_FOUND`: also for a path below a file) and resolve
    below the grant (`DENIED`).
  - The file is created or truncated. Writing through a link is `DENIED`.
  - **Writing a file that has another name (a hard link) is `DENIED`**, wherever the other name is:
    it may be outside the grant, and the file's count of names does not say.
- **What lies outside is `DENIED`, whatever is there**. Before any other answer is given, the deepest
  name on the path that exists is resolved, links followed, and it must be the grant or lie below it. So a path
  through a link out of the grant answers `DENIED` for a file, for a directory and for nothing at all, to read,
  to write and for a listing. A link that resolves nowhere is `DENIED` too.
- **Other answers:** something that is not a regular file is `BAD_REQUEST`, a missing file `NOT_FOUND`, and more
  than 64 handles `LIMIT`.
- **A file may be open more than once**, to read and to write, on every system. A write-mode `OPEN`
  empties the file at once, also under a handle that is reading it.

**Replay touches no file.** `OPEN`, `READ`, `SIZE` and `CLOSE` are answered from the log, and a file `WRITE` is not
repeated: only the streams are re-emitted.

**Threat model, part 2.**
- A guest cannot name a file outside its grants, with any spelling, on any platform.
- It cannot write through a link, or reach a device.
- It cannot leave a grant through a link: links are checked on their real paths when the file is opened.
- It cannot learn through a link what exists outside a grant.
- It cannot change a file outside a grant through a second name the file has inside it (a hard link).
- **It can read such a file.** A hard link is the file itself: there is no other place to resolve it to. Whoever
  grants a directory keeps out of it what the program must not read.
- **Not covered:** a link changed, or a second name given, between that check and the open by something outside
  the guest. The guest has no service that makes links.

### 11.10 Reach

Before a run, an operator or an embedder can ask what a program could request.

- **The rule.** `K` is an immediate in the `host` instruction, and the code section is the whole program. No other
  instruction makes a request, none computes a `K`, and none writes code. So the `K` values the code names are
  every request any run of the image can make.
- **An upper bound, not a trace.** Unreachable `host` instructions count. A program whose code names no `K` can
  make no request at all, whatever its input.
- **What it cannot say:** which handle, path or buffer a request will use. Those are register values at run time,
  and the grants still decide each one.
- **API.** `trine_image_host_next(img, from, &sites)` returns the smallest `K >= from` that the code names, or
  `TRINE_NO_HOST`, and how many instructions name it. `trine_stdhost_service(K, &needs)` returns a standard
  service's name and the grants that can answer it.
- **CLI.** `trine reach prog.tbin` prints one line per `K`, in ascending order:

      ; 3 host instructions naming 2 request numbers
      host 1 read sites 2 needs stdin|dir:PATH
      host 4096 embedder sites 1 needs -

  - `needs` is spelled the way `--grant` takes it. `-` means no grant: ARGC and ARG are always answered.
  - An `unassigned` number is answered `UNSUPPORTED`.
  - An `embedder` number is left to the embedder. The CLI has none, so it ends the run there.

### 11.11 Part 3: serving

A program can serve: wait on several sources, answer what has arrived, and hear of changes below a grant without
walking it.

| `K` | name | arguments | `r0` on success |
|---|---|---|---|
| 10 | `WAIT` | `r1` a buffer of handles (i64 each), `r2` how many (1 to 64), `r3` a timeout in milliseconds, or `-1` for none | the position of the first ready handle in the list; `r2` if the timeout passed first |
| 11 | `WATCH` | `r1` a granted directory handle | a watch handle |

**Short reads.** `READ` on standard input returns as soon as at least one byte has arrived, up to `r3` bytes; 0
still means the end. A file still fills the buffer until its end.

**Ready** means a `READ` would not block:
- standard input has bytes, or has ended;
- standard input that is a Windows console has a whole line: a key that is pressed, a key let go,
  the mouse or the window's focus do not make it ready, since a `READ` waits for Enter. With the console's line
  mode off, a key with a character does. (Linux says the same of a terminal by itself.) `WAIT` looks at the 512
  oldest pending events; if all 512 are there and none decides, it answers ready;
- a watch has lines;
- a file or a listing always is.

`WAIT` checks the list in order, so earlier positions win when several are ready. Standard output, standard error,
a directory and a file opened to write cannot be waited on (`BAD_HANDLE`); standard input not granted is `DENIED`;
an empty list, more than 64 handles, a buffer too short for the list or a timeout below -1 is `BAD_REQUEST`.

**Watches.**
- `READ` on a watch returns the paths that may have changed since its last `READ`, one per line, relative to the
  grant, sorted bytewise and each once. It returns only whole lines and never waits: 0 means none. A buffer that
  cannot hold the next line is `BAD_REQUEST`; 1,026 bytes always suffice.
- A line `*` alone means too much changed to list, and the program rescans.
- A path that names a directory means anything below it may have changed.
- A watch reports possible changes, not what happened; the program checks with `OPEN`, `SIZE` or a listing. This
  is what gives Linux (`inotify`), Windows (`ReadDirectoryChangesW`) and macOS (FSEvents) one meaning: each reports
  events differently, but each can say "this path may have changed". Elsewhere `WATCH` is `UNSUPPORTED`.
- Paths a guest could not `OPEN` (§11.9's rules) are left out, a link that leaves the grant among them:
  its name is not reported when it is made or changed. A change reached through a link that leaves the
  grant is not seen: none of the three watchers follows links.
- On Linux, after a `*` every directory below the grant is watched again, so one made while events
  were being lost is watched from then on.
- A directory moved out of the grant is watched no longer: nothing made in it there is reported (on Linux since
  1.1.1). One renamed within the grant is reported by its new path. A directory that was deleted or
  moved away is reported even if a link that leaves the grant has taken its name.
- The grant's own directory moved away, deleted or replaced: `READ` returns `*`. On Linux (since 1.1.1) and on Windows
  (since 1.1.2) nothing is reported while its path leads to no directory, or through a link, and `*` again once a
  `READ` or a `WAIT` finds one there. On Linux another directory in the place of one that was deleted or moved away does
  not wake a `WAIT` that sleeps, and on Windows not if the directory above the grant is gone too or may not be listed: a
  program that must see it waits with a timeout.
- That directory, or one above it, moved away and back between two `READ`s: `*`, and nothing made in it meanwhile is
  named (since 1.1.2, on Linux and Windows). The directories above the grant are watched for this alone, and nothing
  about them is reported. Where one cannot be watched (the program's user may not read it, or the system has no watches
  left), Linux judges it by its change time, and whatever changes in it gives `*`. On Windows it is the one directly
  above that counts: `READ` then returns `*` for every change and no names, and a move of the grant's directory does not
  wake a `WAIT` that sleeps. Windows lets no directory above the grant be moved while the watch is open.
- On Linux, a tree with more directories than the system lets one process watch is `LIMIT` at `WATCH`, and so is one
  with a directory that may not be read. For a directory that cannot be watched later (past that limit, not permitted)
  `READ` returns `*`, and changes in it are not reported until its permissions change.
- `CLOSE` ends a watch. `SIZE` on one is `BAD_HANDLE`.

**Listings.** `OPEN` with mode 2 opens a directory below the grant for reading as text; `r3` may be 0 for the
grant itself. A read-only grant suffices.
- Each entry is one line, sorted bytewise by name: `f SIZE MTIME_NS NAME` for a file, `d 0 MTIME_NS NAME` for a
  directory, where `MTIME_NS` is the last change in nanoseconds since the Unix epoch.
- An entry appears only if a guest could open it: its name keeps §11.9's rules, it resolves below the grant (links
  are followed, as a read follows them), and it is a file or a directory.
- A listing reads like a file (`READ`, `SIZE`, `CLOSE`). A path that is a file is `BAD_REQUEST`; a missing one
  `NOT_FOUND`.

**Paths are UTF-8 on every platform.** Windows converts them to UTF-16 for its wide calls, so a name with
non-ASCII characters opens, lists and is watched the same everywhere.

**Replay.** `WAIT`, `WATCH` and every `READ` are answered from the log, so nothing is watched or waited on during
a replay. `WAIT`'s list of handles is digested into `d` (§11.7): a replay that waits on a different list diverges
there.

**Threat model, part 3.** A watch and a listing name only what the grant already allows a guest to open; neither
reveals a path outside it, through any link. One known exception, on Linux: a directory above the grant that cannot be
watched, moved away and back within one tick of its change time (some milliseconds) of another change in it, or on a
file system that does not note a rename there; a file made in the grant meanwhile and removed again may be named.
`WAIT` adds no authority: every handle in its list was already the guest's.

---

## Appendix A. Limits

| name | value | |
|---|---|---|
| `TRINE_NREG` | 64 | registers |
| `TRINE_CALL_DEPTH` | 1024 | return addresses, unless the host chooses another depth |
| `TRINE_MAX_DEPTH` | 1048576 | the most return addresses a host may choose, 2^20 (1.1) |
| `TRINE_SAVE_WORDS` | 16384 | words in the save area |
| `TRINE_MAX_MEM` | 2147483648 | bytes of guest memory, 2 GiB (32 MiB in 1.0) |
| `TRINE_MAX_OBJ` | 65534 | bytes in one object |
| `TRINE_MAX_CODE` | 16777216 | code words, 2^24 |
| `TRINE_MAX_CONSTS` | 262144 | constants, 2^18 |
| `TRINE_MAX_CHUNKS` | 8192 | chunks in one verb operand. 8,191 is the most one can hold: the chunk vector is an object, at most 65,534 bytes |
| `TRINE_DESC_BYTES` | 64 | bytes in a verb descriptor |
| `TRINE_MAX_COLS` | 8 | columns in an `FSCAN` |
| `TRINE_MAX_GROUPS` | 256 | groups in a `GROUP` |
| `TRINE_MAX_STAGES` | 8 | stages in a `FUSE` |
| `TRINE_BORROWED_BASE` | 0x80000000 | the first borrowed offset (§3.1) |
| `LANES` | 8 | float reduction lanes (§5.1) |
| `TRINE_JIT_MAX_CODE` | 1073741824 | bytes of machine code one image is compiled to, 1 GiB. A program past it is not compiled and runs interpreted |

**Which limits may rise in 1.x.** `TRINE_MAX_MEM`, `TRINE_MAX_CODE` and `TRINE_MAX_DEPTH` decide only what an engine
accepts, never how an accepted run goes, so a 1.x release may raise them without changing any run an older engine
accepts; `TRINE_MAX_MEM` no higher than `TRINE_BORROWED_BASE` (2 GiB), which 1.1 reaches. The rest are frozen.
`TRINE_NREG`, `TRINE_MAX_OBJ`, `TRINE_MAX_CONSTS` and `TRINE_DESC_BYTES` are fixed by an encoding, `LANES` by the float
reduction order (§5.1), and `TRINE_BORROWED_BASE` by §3.1. `TRINE_CALL_DEPTH` (the default a host may change, §8),
`TRINE_SAVE_WORDS` and the verb limits (`TRINE_MAX_CHUNKS`, `TRINE_MAX_COLS`, `TRINE_MAX_GROUPS`, `TRINE_MAX_STAGES`)
decide where a run traps, so raising one would change a result. `TRINE_JIT_MAX_CODE` decides only whether a program
is compiled, never what it computes: any release may change it, no higher than 2 GiB, the reach of the code's jumps.

## Appendix B. Traps

| code | name | raised by |
|---|---|---|
| 0 | `none` | `halt`, or `ret` with the call stack empty: not an error |
| 1 | `user` | `trap K` |
| 2 | `div-by-zero` | `div`, `mod` by 0 |
| 3 | `div-overflow` | `div`, `mod` of `INT64_MIN` by −1 |
| 4 | `call-depth` | `call`, `callx` with the VM's depth of frames live (1,024 unless the host chose another, §8) |
| 5 | `ret-empty` | never raised (§4.7) |
| 6 | `pc-overrun` | reaching the sentinel past the last word |
| 7 | `step-budget` | a budget stop (§4.8); resumable |
| 8 | `bad-opcode` | never, on an image the loader accepted |
| 9 | `span` | an access outside its span or outside memory (§2) |
| 10 | `gen` | a stale reference: its generation does not match |
| 11 | `epoch` | a reference to an arena object from before a `reset` |
| 12 | `alloc` | memory exhausted, or a size outside 1 to 65,534, or a corrupted free list met by `alloc.pool` |
| 13 | `slice` | `slice` that would grow a reference |
| 14 | `free` | `free` of something that is not a whole pool object (§3) |
| 15 | `verb` | a malformed verb descriptor (§5) |
| 16 | `verb-alias` | a verb's destination overlapping a source (§5) |
| 17 | `float-domain` | `f2i` of a NaN or of a value outside i64 |
| 18 | `save` | a second `save` in one frame, or a full save area |
| 19 | `func` | `callx`, `tailx` with an index outside the function table |
| 20 | `host` | `host K`, a request; resumable |
| 21 | `interrupt` | reserved (§4.8) |
| 22 | `readonly` | a write in read-only borrowed memory, or `free` in any, since 1.1 (§3.1) |

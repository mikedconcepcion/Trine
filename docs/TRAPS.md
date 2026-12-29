# Traps

**A trap is a result, not a crash.** It is terminal, deterministic, and
reported with a code and the pc that caused it. The same image traps at the
same instruction on every run, on every machine.

| code | name | raised when | tier |
|---|---|---|---|
| 0 | `none` | `halt` — normal termination | — |
| 1 | `user` | the `trap imm` instruction; `imm` is reported | — |
| 2 | `div-by-zero` | `div`/`mod` with a zero divisor | E |
| 3 | `div-overflow` | `INT64_MIN / -1` and its `mod` — no representable result | E |
| 4 | `call-depth` | `call` or `callx` beyond the VM's depth: 1024 frames, or the host's `TrineOptions.depth` (`--depth`) | E |
| 5 | `ret-empty` | never raised: a `ret` with no frame on the stack ends the run like `halt`. The number stays so the others keep theirs | — |
| 6 | `pc-overrun` | execution reached the loader's sentinel word | C |
| 7 | `step-budget` | `--max-steps` exhausted. Resumable: `trine_vm_resume` continues at the instruction not run; `trap_arg` is the steps it needs (1, or the whole cost of a `vop`, a `copy`, a span reduction, a dot product, a `vsel`, a `vmap`, a `vzip` or a `vgroup`: SPEC §4.8) | E |
| 8 | `bad-opcode` | defence in depth: the loader proves this cannot happen | E |
| 9 | `span` | outside the reference's span, **or** outside the region | E |
| 10 | `gen` | stale reference — use after free, or double free | E |
| 11 | `epoch` | reference to an arena object from before a `reset`; or a forged reference into memory never allocated | E |
| 12 | `alloc` | memory exhausted, or a size outside 1..65534; or a `alloc.pool` that would reuse a block outside the pool's part of guest memory, because the program corrupted its own free list through a forged reference | E |
| 13 | `slice` | a narrowing that would grow the reference | E |
| 14 | `free` | `free` of an arena object, a narrowed reference, or a bad one | E |
| 15 | `verb` | malformed descriptor: unknown kind or acc, reserved word non-zero, or a quantity that disagrees with the shape | E |
| 16 | `verb-alias` | a verb's destination overlaps one of its sources and the kind does not partition them identically | E |
| 17 | `float-domain` | `f2i` of a NaN, or of a value outside i64 | E |
| 18 | `save` | a second `save` in one frame, or the save area (16,384 words) is full | E |
| 19 | `func` | `callx`/`tailx` with an index, read unsigned, outside the function table | E |
| 20 | `host` | `host K`: a request to the host, `K` reported; the one stop a host may continue past, with `trine_vm_resume` | — |
| 21 | `interrupt` | reserved, never raised yet: a host asking a running VM to stop | — |
| 22 | `readonly` | a store (`st`, `stx`), `copy`'s destination, a verb's destination or `free` in memory the host lends read-only; `free` in memory it lends writable (since 1.1; reserved in 1.0) | E |

An **undersized verb operand traps `span`, not `verb`** — operand references go
through the ordinary deref check, so a verb is not a way around it.

The tier column says how the condition is caught, not how severe it is: E, by a
test while the program runs; C, by construction (`pc-overrun`: a sentinel after
the code).

## Why some conditions are traps and others are defined values

The dividing line is **representability**, not danger:

- `INT64_MAX + 1` has a representable answer under wrapping, so it is
  **defined to wrap** (SPEC §4). No trap.
- `x shl 64` has a defined answer under 6-bit masking, so it is **defined**.
  No trap.
- `INT64_MIN / -1` has **no** representable answer. A trap is the only honest
  outcome; inventing one would make the ISA lie.
- `x / 0` likewise.

This keeps the trap set small, and wrapping is deterministic already.

## `bad-opcode` — why an unreachable trap exists

The loader proves every opcode is assigned, so trap 8 cannot fire in a
correctly loaded image. It exists so that a **future loader bug** degrades to a
deterministic, reported trap instead of dispatching through an uninitialised
switch entry. This is defence in depth; the guard
itself is the load-time proof.

## Reporting

```
$ trine run prog.tbin --dump
trap 3 div-overflow
pc 2
steps 3
r1 -9223372036854775808
r2 -1
```

`steps` counts retired instructions **including** the trapping one, which
consumed its budget slot but produced no result. A `step-budget` trap never
fetched anything, so its count is exactly the budget, or less when the next
instruction is a verb whose whole cost the budget does not cover: a
verb costs `1 + ceil(quantity / 8)` steps and runs only if all of them fit.

Trap 21, `interrupt`, is reserved: a host asking a running VM to stop
from another thread. It is never raised yet; its number is fixed so 1.0 can
freeze it. Trap 22, `readonly`, was reserved the same way and is
raised since 1.1: a write or `free` in memory the host lends at
offsets from 2^31 (SPEC §3.1). Reads there succeed, and so do writes when the
host lends the bytes writable (`trine_vm_lend_rw`); with nothing lent, every
access there traps `span`, as in 1.0. The exit status is 0 on
`halt` and 2 on any trap, so a shell can distinguish "the program finished"
from "the machine stopped it" without parsing output.

## Trap 16 — `verb-alias`, and why it has its own code

Every other trap here holds a **memory-safety** property. This one holds a
**concurrency** property, which is why it is not folded into `verb`.

`MAC` splits by rows of C: each worker writes its own rows and **reads all of
B**. Were the same reference
passed as both C and B, the answer would depend on the workers' timing.

Overlap is of bytes: the ranges the verb uses share at least one. Two references
the engine handed out either name the same object or do not overlap at all, but a
reference a program computed (it is an integer) can overlap another in part
(SPEC §5).

The rule is **per kind**, because the partitioning is per kind. MAC's
destination may share no byte with a source. ELEMENTWISE's may be its source
exactly, since a worker touches `dst[i]` and `src[i]` for the same `i`, and may
otherwise share none with it. The other kinds write their destination after the
work, on one thread, so it may overlap anything.


---

## Trap 17 — `float-domain`, and why it is a trap rather than a value

`f2i` of a NaN, or of a value outside the i64 range, raises this. Everything
else in the float path returns a defined answer, including division by zero:
unlike integer division, `x / 0.0` has an IEEE answer (`±inf`, or NaN for
`0/0`), and trapping would be inventing a rule IEEE already settled.

This case is different because **C leaves it undefined and hardware disagrees.**
x86 yields `INT64_MIN`; ARM saturates. A substrate whose whole claim is
byte-identical output across platforms cannot inherit a disagreement, so the one
case the hardware does not settle becomes a deterministic trap rather than a
number that depends on where you ran it.

The bound is written against `2^63` rather than `INT64_MAX`, because
`(double)INT64_MAX` rounds *up* to `2^63` and the obvious test would admit
exactly the value it means to exclude.

Only present in a `build.sh float` engine. An integer-only engine rejects a
float instruction **at load**, naming it — not at first use, because a program
that runs for a while and then fails somewhere unrelated to the cause is worse
than one that never starts.

---

## Traps raised by verbs

Several kinds raise existing codes for reasons specific to them. Listed here so
the table above is not the whole story:

| trap | raised by | when |
|---|---|---|
| `verb` (15) | every kind | malformed descriptor: unknown kind or accumulator, a shape that disagrees with `quantity`, a non-zero reserved field, an unknown predicate or stage operator, a `GATHER` whose `rows` is not a power of two, a `FUSE` chain whose terminal is missing or duplicated |
| `verb-alias` (16) | `MAC`, `ELEMENTWISE` | destination overlaps a source (`ELEMENTWISE`: other than exactly) |
| `span` (9) | `GATHER` | an index outside `[0, nchunk × rows)`, caught in the prepass **before any value is read** |
| `verb` (15) | `GROUP` | a key outside `[0, ngroups)` |

**An unknown operator is always rejected, never defaulted.** A predicate that
silently became "not equal", or a stage that was skipped, would produce a
plausible answer to a question nobody asked — which is worse than a trap,
because it is believable.

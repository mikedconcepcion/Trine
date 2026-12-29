# Verbs — the reference

The contract for all seven kinds. Verbs are deprecated since 1.1 ([`SPEC.md`](../SPEC.md) §5): they work unchanged
through 1.x, and new programs should use the span instructions.

---

## What a verb is

> **A verb declares INTENT, never STRATEGY.**

A verb says what work exists — kind, quantity, accumulator, operands. It never
says serial or threaded, scalar or SIMD, one worker or twelve. Dispatch chooses
that from the kind and quantity against thresholds it **measured on the machine
at startup**, and no guest program says a word about it.

So one program uses AVX2, NEON or twelve workers without a line changing, and
cannot name a thread.

**A verb is not a bypass.** The descriptor is an ordinary arena object reached
by an ordinary reference and validated by the ordinary deref check; so is every
operand. A verb that skipped validation would be a hole straight through the
memory-safety guarantees. Validation is once per verb against the whole
quantity of work.

---

## The descriptor

64 bytes — one cache line. Every field is read from guest memory and validated
before any kernel runs.

| offset | size | field | |
|---|---|---|---|
| 0 | u16 | `kind` | which verb |
| 2 | u16 | `acc` | accumulator type — the *arithmetic*, where the kind is the *shape* |
| 4 | u32 | `quantity` | units of work, in the unit Dispatch calibrates in |
| 8 | i64 | `ref0` | destination |
| 16 | i64 | `ref1` | first source |
| 24 | i64 | `ref2` | second source |
| 32 | i64 | `p0` | per-kind |
| 40 | i64 | `p1` | per-kind |
| 48 | i64 | `p2` | per-kind |
| 56 | u64 | `rsvd` | **proved zero**, so the spare space stays spare |

**`quantity` must agree with the shape**, and every kind that can check this
does. Dispatch chooses strategy from `quantity`, so a descriptor whose quantity
disagrees with its parameters would make that choice on a lie. Disagreement is
`TRAP_VERB`, never a silent correction.

**The unit matters and is per-kind.** It is whatever the kind's per-unit cost is
calibrated in — predicate *evaluations* for FSCAN and FUSE, MACs for MAC, rows
for SCAN and GROUP. Passing a row count where the unit is predicate evaluations
makes the dispatcher choose the wrong strategy.

### Accumulator types

| | |
|---|---|
| `TA_I32` = 1 | i32 accumulation (MAC) |
| `TA_I64` = 2 | i64 accumulation — the default everywhere else |
| `TA_F64` = 3 | binary64. **Only in a `build.sh float` engine**; an integer-only engine traps |
| `TA_I16` = 4, `TA_I8` = 5 | the scan family's packed column widths |
| 6, 7 | unassigned |

`acc = TA_F64` cannot be rejected at load the way a float *opcode* can: the
descriptor is arena data a program writes at run time. The distinction is
between what the **image declares** and what the **program computes**.

---

## The seven kinds

### `TV_ELEMENTWISE` = 1 — `dst[i] += src[i] * p0`

| | |
|---|---|
| acc | `TA_I64` |
| ref0 | destination, `quantity × 8` bytes |
| ref1 | source, same span |
| p0 | multiplier |
| quantity | elements |

**In place is allowed:** the destination may be the source exactly. A worker owns
an index range and touches `dst[i]` and `src[i]` for the *same* `i`, so an in-place
scale shares no address across workers. **Shifted is not:** a destination that
shares bytes with the source at any other offset traps `verb-alias`
(a program can compute such a reference).

### `TV_MAC` = 2 — `C[i32] += A[i8] × B[i8]`

| | |
|---|---|
| acc | `TA_I32` |
| ref0 / ref1 / ref2 | C (`M×N×4` B), A (`M×K` B), B (`K×N` B) |
| p0 / p1 / p2 | M, K, N — each 1..65535 |
| quantity | **MACs**, and `M×K×N ≠ quantity` traps |

**Aliasing is rejected** — `TRAP_VERB_ALIAS` for C-vs-A and C-vs-B. C's rows are
partitioned but *all* of B is read by every worker, and C-vs-A index arithmetic
differs whenever `N ≠ K`. Without the trap the answer would
depend on the workers' timing.

Products fit i16 and accumulation is exact in i32, so there is no rounding and
no order dependence.

### `TV_SCAN` = 3 — `SELECT COUNT(*), SUM(v) WHERE v > p0`

| | |
|---|---|
| acc | `TA_I64`, or `TA_F64` on a float engine |
| ref0 | destination, 16 bytes: count then sum |
| ref1 | chunk vector, `nchunk` references of `rows × 8` bytes each |
| p0 / p1 / p2 | threshold, nchunk, rows |
| quantity | rows, and `nchunk × rows ≠ quantity` traps |

Columns are chunked because a reference caps one object at 65 534 bytes — which
costs a column store nothing, since that is how column data is already laid out.

**The float variant fixes its grouping at two levels, and neither is reachable by
the machine** (`SPEC` §5.1). Integer addition is associative so any grouping
agrees; float addition is not.

1. **Per chunk, not per worker.** A chunk belongs to the *descriptor*, a worker to
   the schedule, so chunk-ordered combination cannot leak the worker count.
2. **Per logical lane, not per hardware lane.** Row `i` accumulates into lane
   `i mod 8`; the eight lanes combine in ascending order. **8 is a constant of the
   specification, not of the machine** — AVX2 realises it as two 4-wide registers,
   AVX-512 as one 8-wide, NEON as four 2-wide, a no-SIMD build as `acc[i & 7]`.
   All produce the same bytes. A grouping that follows the hardware width is
   non-conforming.

NaN never passes `v > threshold`, so NaNs are excluded rather than poisoning the
sum; `-inf` and `-0.0` are excluded at threshold `0.0` for the same reason.
Accumulation is masked rather than branched — a failing row adds `+0.0`, which is
bit-identical.

### `TV_FSCAN` = 4 — a filtered scan over several columns

| | |
|---|---|
| acc | `TA_I64` |
| ref0 | destination, 16 bytes |
| ref1 | column vector, `ncols × nchunk` references, **column-major** |
| ref2 | predicate array, `ncols × 16` bytes |
| p0 / p1 / p2 | ncols (1..8), nchunk, rows |
| quantity | **predicate evaluations** — `nchunk × rows × ncols` |

Predicate record, 16 bytes: `i64 threshold`, `u32 op`, `u32 rsvd` (proved zero).
Ops are `TP_GT`=1, `TP_LT`, `TP_GE`, `TP_LE`, `TP_EQ`, `TP_NE`. **An unknown
operator is rejected, never defaulted** — a predicate that silently became "not
equal" would produce a plausible answer to a question nobody asked.

Every predicate is evaluated for every row with no short-circuit. That is
deliberate: short-circuiting makes the work data-dependent, which makes the
partition's cost data-dependent.

Masks are combined with AND. **For OR or anything parenthesised, use `TV_FUSE`.**

### `TV_GROUP` = 5 — `SELECT k, COUNT(*), SUM(v) GROUP BY k`

| | |
|---|---|
| acc | `TA_I64` |
| ref0 | destination, `ngroups × 16` bytes: (count, sum) per group |
| ref1 | vector of `2 × nchunk` references — all key chunks, then all value chunks |
| p0 / p1 / p2 | ngroups (1..256), nchunk, rows |
| quantity | rows |

A key outside `[0, ngroups)` traps. The domain is bounded on purpose: this is
the dictionary-encoded case a column store optimises, and each worker gets its
own accumulator array combined **by group index**, not by completion order.

### `TV_GATHER` = 6 — `sum of data[idx[i]]`

The verb that **declares independence**. Every access is independent of every
other, and a sequential instruction stream cannot say so.

| | |
|---|---|
| acc | `TA_I64` |
| ref0 | destination, 16 bytes: count then sum |
| ref1 | index chunk vector, `nchunk` references |
| ref2 | data chunk vector, `nchunk` references |
| p1 / p2 | nchunk, **rows — a power of two** |
| quantity | gathers, `nchunk × rows` |

`rows` must be a power of two so an index decomposes into (chunk, row) by a
shift and a mask rather than a division. It is required, not rounded: a
verb never changes the caller's shape.

**Index safety is a prepass, not a per-access branch.** Every index is proved in
range before a single value is read, so the hot loop carries no bounds test at
all. An out-of-range index raises `TRAP_SPAN`; masking it into range would be
clamp-and-continue.

### `TV_FUSE` = 7 — a bounded chain, one pass

Every other kind is one *shape*. FUSE takes a bounded chain and
runs it in one pass, so the column is touched once and the mask never lands in
memory.

| | |
|---|---|
| acc | `TA_I64` |
| ref0 | destination, 16 bytes |
| ref1 | column vector, `ncols × nchunk` references, column-major |
| ref2 | stage array, `nstage × 16` bytes |
| p0 / p1 / p2 | nstage (1..8; 1 is the terminal alone), nchunk, rows |
| quantity | **predicate evaluations** — `nchunk × rows × (nstage − 1)`; a terminal alone counts each row once, `nchunk × rows` |

`ncols` is **derived** from the stages — one past the highest column any stage
names — so the descriptor cannot disagree with its own stages about how wide
the table is.

Stage record, 16 bytes: `u16 op`, `u16 col`, `u32 rsvd` (proved zero), `i64 imm`.

| op | | op | |
|---|---|---|---|
| 1–6 | `FS_AND_GT/LT/GE/LE/EQ/NE` | 7–12 | `FS_OR_GT/LT/GE/LE/EQ/NE` |
| 13 | `FS_SUM` — a terminal: count and sum of the column | 14, 15 | `FS_MIN`, `FS_MAX` — terminals: count and extreme, signed 64-bit order |
| | | 16, 17 | `FS_FMIN`, `FS_FMAX` — the same in binary64's `totalOrder`; float engine only |

**The last stage must be a terminal and no other stage may be.** A chain with two
terminals, or none, has no defined meaning and is rejected rather than
interpreted. A chain of the terminal alone takes every row.

**MIN and MAX.** The destination is the surviving rows' count, then
the extreme. `FS_FMIN` and `FS_FMAX` order binary64 by IEEE 754's `totalOrder`
(−NaN < −inf < … < −0 < +0 < … < +inf < +NaN): the bits mapped by
`x ^ (INT64_MAX where x is negative)` and compared as signed integers. Over a
total order the answer is one of the inputs whatever the grouping, so a
per-worker partial is sound and every worker count gives the same bytes, NaN
payloads included. With no surviving row the value is the order's end:
`INT64_MAX` for `FS_MIN`, `INT64_MIN` for `FS_MAX`, the bits
`0x7FFFFFFFFFFFFFFF` for `FS_FMIN` and `0xFFFFFFFFFFFFFFFF` for `FS_FMAX`. An
integer-only engine traps `verb` on the binary64 pair, as on `acc = TA_F64`.

#### Stages are a disjunctive normal form

`FS_AND_*` ANDs into the current term. **`FS_OR_*` closes the current term and
opens a new one.** The mask is the OR of the terms.

This is what makes the chain boolean-**complete**. A flat left-to-right mask
cannot express `a AND (b OR c)` at all — the parenthesis is a second
accumulator, and no ordering of one running mask produces it. Every boolean
expression has a DNF, so every predicate fits inside the stage budget:

    a > x AND (b < y OR c > z)
      ==  (a > x AND b < y) OR (a > x AND c > z)
      ==  AND_GT a,x   AND_LT b,y   OR_GT a,x   AND_GT c,z   SUM a

It also yields **conventional precedence** — AND binding tighter than OR.
Converting an arbitrary expression to DNF is a compiler's job; the substrate
executes the normal form and does not guess at binding order.

**What DNF costs is duplication.** `a > x` above is evaluated twice, so four
filter stages do the work of three logical predicates. FUSE's cost
tracks the filter count; removing the duplicate is a compiler's job.

### Kind 8 — unassigned

It traps `verb`, as do accumulators 6 and 7. For dot products use the instructions of SPEC §4.12.

---

## Determinism

Every kind must produce the **same bytes** at 1, 2, 4 and 12 workers, and fifteen
gates in the conformance suite enforce it on three platforms.

For integer accumulation this is free by construction: addition is associative,
so any grouping agrees and a per-worker partial is sound.

**Floats do not get that for free.** The rule that replaces it: *keep the partial in a unit the schedule cannot name.* A
chunk is a property of the descriptor; a worker is a property of the schedule.
Four checks of the float `SCAN`, because agreement and correctness are different claims:

| check | what it proves | how it is seen to catch a fault |
|---|---|---|
| `float_scan_det.tasm` | every worker count agrees | `trine-float-badreduce` diverges at 2 workers |
| `float_scan_lanes.tasm` | they agree on the order §5.1 *names* | that binary prints 2⁵³ instead of 2⁵³+56 |
| `float_scan_edge.tasm` | the tail runs; NaN, `-inf`, `-0.0` stay out | count would be 13, not 10 |
| `tests/floatwidth.sh` | every vector width agrees | refuses to run if both engines report the same `simd` capability |

`float_scan_lanes` is needed because a determinism gate passes on a *consistently
wrong* grouping, so it cannot pin the order by itself. Its answer is
hand-derived — 64 rows, row 0 = 2⁵³, rest 1.0; at 2⁵³ the representable gap is 2,
so each 1.0 added to that accumulator ties-to-even away. Sequential order absorbs
all 63 and yields 2⁵³; the declared 8-lane order keeps seven lanes of 8.0 and
yields 2⁵³+56. `f2i` prints it as an integer so the arithmetic is checkable by eye.

`float_scan_det.tasm` is the gate for rule 1. `build.sh float`
also produces `trine-float-badreduce`, which reduces per worker and **diverges
at 2 workers**.

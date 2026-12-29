# Trine image format — TRN0

A Trine image is a flat file with a 40-byte header, five sections, and optional typed sections after them
(version 4). It is
designed so that **everything checkable is checked once, before execution**,
and so that a person with a hex editor can audit it.

---

## 1. Layout

```
offset  size          field
     0     4          magic       'T','R','N','0'
     4     2          version     4 (relative targets, typed sections)
     6     2          flags       bit 0: typed sections follow the data; other bits 0
     8     4          n_code      instruction words
    12     4          n_consts    64-bit constants
    16     4          n_data      data bytes, all items together
    20     4          entry       word index of the first instruction
    24     4          n_mem       guest memory in bytes, set by `.mem` (default 65536)
    28     4          n_items     data items
    32     4          n_funcs     function-table entries
    36     4          n_sec       the typed sections' bytes under flag bit 0; otherwise 0
    40     n_code*4   code        u32 little-endian
   ...     n_consts*8 consts      i64 little-endian
   ...     n_funcs*4  funcs       u32 code word indices, for callx/tailx
   ...     n_items*4  isize       u32 size of each data item
   ...     n_data     data        the items' bytes, back to back
   ...     n_sec      sections    typed sections (§7), under flag bit 0
```

All multi-byte fields are little-endian and are read byte-by-byte, so the
loader has no alignment or endianness dependency on the host.

## 2. What the loader proves

If `trine_image_load` returns 0, the interpreter may assume all of the
following **without re-checking any of it**:

1. The file is exactly as long as its header says — not longer, not shorter.
2. `n_code ≥ 1` and `n_code ≤ 16,777,216` (2^24). Branch targets are relative (item 7).
3. `n_consts ≤ 262144`, so every constant index fits the 18-bit immediate.
4. `n_items <= 262144` and `n_funcs <= 262144` (18-bit indices); `n_data <= TRINE_MAX_MEM` (2 GiB; 32 MiB in 1.0); no
   data bytes without items, and no items without bytes.
4a. `64 ≤ n_mem ≤ 2 GiB` (`TRINE_MAX_MEM`; 32 MiB in 1.0) and `n_mem` is a multiple of 8. `n_mem` is the memory
   the program needs, and by default the memory it gets. A host
   may give more (`TrineOptions.mem`, up to `TRINE_MAX_MEM`), never less. A
   program can behave differently under a different size (an allocation that
   fails in one fits in the other), so the size is an input of the run like any
   other: the standard host's log records it, and a replay on another size is
   refused (SPEC §11.7).
4b. Header word 36 is 0 unless flag bit 0 is set; then it is 8 to 16 MiB, and the sections fill
   exactly that many bytes (§7).
4c. Every data item is 1..65534 bytes (one object each), the sizes sum to `n_data`, and the items fit
   `n_mem` together as pool objects (`sum(8 + size rounded up to 16) <= n_mem`), so placing them cannot fail.
4d. Every function-table entry is `< n_code`, so `callx`/`tailx` check only the index at run time.
5. `entry < n_code`.
6. Every opcode in the code section is assigned a mnemonic and a form.
7. Every `jmp`/`jz`/`jnz`/`call`/`tail` target lies in the code. A target is the branch's own word plus
   its signed 18-bit immediate, so a branch reaches 131,071 words either way; farther goes
   through the function table (`callx`, `tailx`).
8. Every `ldc` index is `< n_consts`, and every `ldd` index is `< n_items`.
9. `code[n_code]` exists and holds the sentinel word.

Consequently the dispatch loop carries **no pc bounds check, no opcode range
check, no target check and no constant-index check**. That is what a load-time
proof buys, and it is why the JIT can treat the code array as
trustworthy input rather than re-validating it.

## 3. Three deliberate strictnesses

**Exact size, not minimum size.** A file longer than its header declares is
rejected. Accepting it would mean the bytes on disk are not the bytes the
header describes, and anything riding along after the last section would be
invisible to every audit of the image.

**Unknown flag bits are rejected, not ignored.** Bit 0 is defined; every other bit must be 0. A future flag will exist
precisely because it changes semantics; an old runtime that ignores it would
execute the program wrongly and silently. Refusing to run is the only safe
reading of a flag you do not understand.

**The sentinel opcode cannot appear in user code.** `0xFF` has no assembler
mnemonic and no form, so the validator rejects any image containing it. Only
the loader can place one, which is what makes "reaching the sentinel means you
fell off the end" a sound inference rather than a hope.

## 4. The sentinel — why there is no pc bounds check

After validation the loader appends one extra word:

```
code[0 .. n_code-1]   the program
code[n_code]          OP_SENTINEL  ->  trap PC_OVERRUN
```

Sequential execution can step at most **one** word past the last instruction,
and every branch target was already proved `< n_code`. One word therefore
covers every way of leaving the program, and the per-instruction `pc < n_code`
test that a naive interpreter pays disappears entirely.

This is a construction that makes a check unnecessary, as is the 6-bit register field: prefer a representation in
which the bad state cannot arise over a test that detects it.

## 5. Testing

`tests/test_loader.c` constructs hostile images in memory and asserts
rejection, for every numbered proof in §2 and the three strictnesses in §3. It
links the loader directly rather than driving the CLI.

## 6. Data items at run time

Before the first instruction of a VM's first `trine_vm_call`, each item becomes one **static pool object**,
allocated from the top of memory in order and filled with its bytes. Being a pool object, its epoch is 0, so
`reset` never touches it; being marked static (header bit 49), `free` refuses it. It is otherwise an ordinary
object: checked on every access, writable, usable as a verb operand. `ldd rA, k` loads item `k`'s reference from a
table the VM keeps. Placement happens once per memory, whichever way a host enters, and the loader has already
proved it fits.

## 7. Typed sections

Optional sections after the data, so the format can grow without a new version. They are declared in the
header (flag bit 0, and their total bytes in word 36), so the image's size stays exact (§3).

```
offset  size     field
     0     4     type      bit 31: REQUIRED
     4     4     length    payload bytes
     8     length payload
```

- Sections follow one another and fill the declared bytes exactly; a section that runs past them is refused.
- **An unknown type is skipped, unless bit 31 marks it required.** Then the image needs something this engine
  does not have, and it is refused before anything runs. That is the flags' rule (§3) applied to sections: a
  reader may skip only what it may safely ignore.
- **Type 1, EXPORTS: names a host can call.** A u32 count (at least 1), then per name a u32 word, a u32 length
  and the name's bytes. Every word lies in the code; every name is 1 to 255 bytes of printable ASCII (0x21 to
  0x7E) and unique. One EXPORTS section at most. The assembler writes it from `.export label`, and its names are
  at most 63 bytes (`SYNTAX.md`); 255 is the format's limit, for an image another tool writes. A host reads it
  with `trine_image_exports`, `trine_image_export` and `trine_image_lookup`; `trine run --entry NAME` starts
  there.
- **Reserved, not yet defined:** 2, debug names; 3, a line table (word to source line); 4, a signature over the
  image. An engine that does not know them skips them, so adding them later breaks no image.
- Tested by `tests/test_image.c` (flags, word 36, lengths, required types, and each EXPORTS rule) and
  `tests/conformance/export_entry`.

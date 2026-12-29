# Embedding Trine

Trine is a library with a CLI attached, not a program with a library attached.
`build/trine` is just one more caller of the API below.

Link every `src/*.c` except `src/main.c`, which is the CLI's `main`, or build the static library once with
`./build.sh lib` and link `-Isrc build/libtrine.a -lpthread`. There is nothing else to link — no runtime, no allocator, no
threading library beyond `-lpthread`, no configuration file. `#include
"trine.h"`: that header is the whole API.
The instruction encoding, references, object headers and the allocator live in `trine_int.h`, which only the
engine's own sources include. `tests/public_api.c` is a complete session that includes nothing else,
and `./build.sh api` builds and runs it.

---

## The shape of a session

```c
if (trine_api() != TRINE_API) return 1;      /* the engine you linked speaks this header */

uint8_t *bytes; size_t nb; char err[256];
trine_assemble(src, srclen, &bytes, &nb, err, sizeof err);   /* .tasm -> image */

TrineImage *img;
trine_image_load(&img, bytes, nb, err, sizeof err);          /* validate       */

TrinePool *pool = trine_pool_create(0);      /* 0 = a worker per logical processor */
TrineJit  *jit  = trine_jit_build(img);      /* NULL on a target with no codegen */

TrineVM *vm;
trine_vm_new(&vm, img, pool, jit, NULL);     /* NULL: the image's memory, 64 KB by default */

trine_vm_set_reg(vm, 2, something);          /* arguments go in registers      */
int trap = trine_vm_call(vm, trine_image_entry(img), 0);
int64_t result = trine_vm_reg(vm, 10);       /* results come out of them       */

trine_vm_free(vm);
trine_jit_free(jit);
trine_pool_destroy(pool);
trine_image_free(img);
free(bytes);
```

**Every engine object is opaque**. A host holds a pointer and reads a VM through calls
(`trine_vm_trap`, `trine_vm_trap_arg`, `trine_vm_pc`, `trine_vm_steps`, `trine_vm_reg`, `trine_vm_mem_size`,
`trine_vm_mem_used`, `trine_vm_resets`), so the engine can change what is inside without breaking a host built against this header.
`TRINE_API` names the calls and what they mean, `TRINE_IMAGE_VERSION` the image format, and `TRINE_RELEASE` the
engine release; each changes only for its own reason.

**A VM is bound to its image and borrows three things.** The image, the pool and the JIT must outlive it.

**Call a function by name**. A program marks the functions a host may call with `.export`, and the
image carries them in an EXPORTS section:

```c
uint32_t pc;
if (trine_image_lookup(img, "query", &pc) == 0)
    trap = trine_vm_call(vm, pc, 0);          /* `ret` returns here */
```

`trine_image_exports` counts them and `trine_image_export(img, i, &pc)` enumerates them.

**Open once, call many times.** `trine_vm_new` allocates the guest's memory;
`trine_vm_call` runs a program in it. Memory and registers persist from one call to the next; the call stack
starts empty each time.

**Options.** `TrineOptions` (start from `TRINE_OPTIONS_INIT`) sets the guest's memory: 0 takes what the image
asks for, and any value from that up to `TRINE_MAX_MEM` (2 GiB; 32 MB in 1.0) is accepted. Physical memory follows
use, but on Windows the whole size is charged to the commit limit when the VM is made. Its `size` field lets a later engine
add options: an engine reads only the fields a host's struct covers, and refuses a struct larger than its own.
Since 1.1 its `depth` sets the call stack's frames: 0 keeps 1,024 (`TRINE_CALL_DEPTH`), and any value up to
`TRINE_MAX_DEPTH` (1,048,576) is accepted. Each frame costs 6 bytes; past 1,024 the stack is allocated with the VM.
A 1.0 host's struct is 16 bytes, which stops before `depth`, so it keeps 1,024. `trine run --depth N` passes it.

**The pool outlives every call.** Workers
are created once and parked on a barrier. A pool per call would start
threads for every dispatch and lose what they gain.

---

## Getting host data in and out

The guest cannot open a file, allocate from the host heap, or hold a host
pointer. Data crosses the boundary explicitly:

```c
int64_t ref;
trine_host_put(vm, my_array, nbytes, &ref);    /* copy in, get a reference */

void *p; uint32_t len;
trine_host_get(vm, ref, &p, &len);             /* read back what it wrote  */
trine_host_get_w(vm, ref, &p, &len);           /* the same, to write there */
```

Use `trine_host_get_w` whenever you write through the pointer (1.1). It makes the check a guest store makes, so it
refuses a reference into memory lent read-only (`TRAP_READONLY`), which `trine_host_get` resolves for reading. The
two agree everywhere else.

**`trine_host_put` makes an arena object**, so it lives until the guest's next `reset`, like any arena object.
A reference used after a `reset` traps `epoch`. If the guest resets, put the data again afterwards.

**References outlive resets by a bounded count** (SPEC §3.1). Generations are 16 bits, so a
reference to an arena object that failed after a `reset` passes again 65,535 resets later. `trine_vm_resets(vm)`
counts every reset since the VM was created, the guest's and `trine_vm_reset`'s. A host that keeps references
across resets, or serves more than 65,535 requests from one VM with a reset each, retires the references or the
VM before the count moves that far. Offsets from 2^31 name memory a VM borrows read-only from its host (since
1.1; below).

**A host can release all of its objects or none, never one.** `trine_vm_reset` frees every arena object at once,
and there is no call that frees a single one. A host that keeps a structure that changes over time (an index
taking updates, say) should allocate its chunk vectors once at full capacity and reuse chunks.

**One pool or many.** A process may create several pools (one per tenant, say). A pool is not safe to share between host threads that
call into it at the same time: give each calling thread its own pool, or serialise the calls.

**One object caps at 65 534 bytes**, because a reference is
`off:32 | len:16 | gen:16`. Larger data is a **vector of chunk references** —
put each chunk, collect the references into an array, then put *that* array and
hand the guest the resulting reference. Every verb that takes a column expects
exactly this shape:

```c
int64_t chunk[NCHUNK], vec;
for (int c = 0; c < NCHUNK; c++)
    trine_host_put(vm, data + c*ROWS, ROWS*8, &chunk[c]);
trine_host_put(vm, chunk, sizeof chunk, &vec);
trine_vm_set_reg(vm, 2, vec);
```

That cap sounds like a limitation and mostly is not: chunking is how column data
is already laid out, and the reference format is what makes overlap a single
integer compare for references the engine handed out. A program can still
compute a reference with a shifted offset (a reference is an integer), and so
make two operands overlap in part: a verb given such operands traps
`verb-alias` (SPEC §5) rather than answer differently with the
number of workers.

**Lend, do not copy, what many VMs read** (1.1). `trine_host_put` copies into one VM. A table that
twelve worker VMs all scan would be twelve copies. Instead the host lays it out once in its own buffer, as Trine
objects, and lends the buffer to every VM:

```c
uint8_t *b = malloc(n);                      /* objects: an 8-byte header, then the payload */
uint64_t h = trine_lend_header(ROWS*8, 1);   /* size, generation */
memcpy(b + at - 8, &h, 8);                   /* the payload starts at `at`, 8 or more */
memcpy(b + at, rows, ROWS*8);
trine_vm_lend(vm, b, n);                     /* for each VM; NULL or 0 withdraws */
trine_vm_set_reg(vm, 2, trine_lend_ref(at, ROWS*8, 1));
```

Chunk tables work the same way: an object whose payload holds `trine_lend_ref`s. The guest reads lent bytes
with every read it has, `ld`, `ldx`, `copy` and verbs. A write or `free` there traps `readonly`; only the host
writes them, and only while no VM that borrows them runs. `trine_host_get` reads them too, and
`trine_host_get_w` refuses them: a host that fills a guest's buffer must ask with it, or a guest could have the host
write bytes other VMs are reading. A VM can borrow one
range at a time (a second lend replaces the first), up to `TRINE_LEND_MAX`.

**One writer, then many readers** (1.1). `trine_vm_lend_rw(vm, b, n)` lends the same kind of buffer
writable: `st`, `stx`, `copy` and verb destinations there change the host's bytes in place, with the usual
checks; `free` still traps `readonly`. The host's side of the bargain: while one VM borrows bytes writable, no
other VM borrows them and the host does not touch them. A database keeps that with a readers-writer lock: the
writer VM changes the table under the write lock, and readers borrow it with `trine_vm_lend` under the read
lock, in parallel.

---

## Asking what the engine can do

```
$ trine caps
jit yes
float no
```

**Ask; do not infer.** A capability inferred from a warning string or a load
failure is a bug waiting to happen: `--jit` is accepted everywhere and silently falls
back to the interpreter where there is no code generator. `tests/run.sh` reads `caps` and prints an explicit **skip**
rather than a silent pass.

| line | meaning |
|---|---|
| `jit yes/no` | this target has a code generator (x86-64 only today) |
| `float yes/no` | built with `build.sh float`; an integer-only engine **rejects a float image at load** |

---

## Traps

`trine_vm_call` returns a trap code; `TRAP_NONE` (0) is normal termination: a
`halt`, or a `ret` that finds the call stack empty, because the frame the host
entered has returned. So a host can call any guest function, and the
guest can call the same function. A trap is a **result**, not an exception — it
carries `(code, pc)` and the VM is left inspectable. `trine_trap_name()` renders
it. See `docs/TRAPS.md` for the full table.

There is no recovery mechanism and that is deliberate. A trap means the program
asked for something that does not exist, and the honest answer is to stop and
say where.

The one exception is `host` (trap 20), which is a request rather than a failure: see below.

---

## Host requests: the guest asks, the host answers

**The standard host** (`host/stdhost.h`, SPEC §11) answers the standard services under grants and records
every reply, so you can use it instead of writing the switch below:

```c
TrineStdHost *h = trine_stdhost_new();
trine_stdhost_grant(h, TSH_G_STDOUT | TSH_G_RANDOM, 42);   /* nothing else is reachable */
trine_stdhost_image(h, bytes, nb);                         /* the log names the image  */
int trap = trine_vm_call(vm, trine_image_entry(img), 0);
while (trap == TRAP_HOST && trine_stdhost_answer(h, vm) == 0)
    trap = trine_vm_resume(vm, 0);
size_t n; const uint8_t *log = trine_stdhost_log(h, &n);   /* save it to replay the run */
```

**The log names its run** (version 2). Its header holds the image's SHA-256 (the same as `sha256sum`
of the image file, when you pass the bytes to `trine_stdhost_image`), the engine release, the grants, RANDOM's
seed and the VM's memory. A replay refuses a log recorded from another image, or on a VM with other memory, and
says why in `trine_stdhost_error`. Each entry records `r1`-`r7`, so a request whose arguments differ anywhere
diverges at that request.

Grant a directory with `trine_stdhost_grant_dir(h, "data", rw)`: it returns the directory's handle (3 for the
first), and the guest can open files below it and nowhere else. `trine_stdhost_answer` returns 1 for request
numbers 4096 and above, which are yours to answer, and -1 when a
replay diverges. Link the standard host's files with the engine: `host/stdhost.c`, `sha256.c`, `files.c`, `serve.c`,
`listing.c`, `watch.c` and `watch_mac.c` (on macOS add `-framework CoreServices`, which its file watcher uses).
`build.sh` keeps the list in `$HOST`.

**Limits not written elsewhere in this guide.** A pool has at most 64 threads: `trine_pool_create` with a
larger number makes 64. `trine_lend_ref(at, len, gen)` keeps the low 16 bits of `len` and wraps `at` past 2^31:
a length of 65,536 becomes 0, so a lent object of that size or more is a chunk table (as `trine.h` says of
lent memory), and `at` stays below the lend's size. `TrineOptions.size` is how many bytes of the structure the
engine reads: set it with `TRINE_OPTIONS_INIT` or `sizeof(TrineOptions)`. A size between a 1.0 host's 16 and
the whole structure is accepted and reads only the part of `depth` it covers, so do not set one by hand.

**Before a run, ask what the guest can request.** `trine_image_host_next(img, k, &sites)` enumerates the request
numbers the code names: start at 0, continue from `K + 1`, and stop at `TRINE_NO_HOST`. That set holds every
request any run can make, so you can refuse an image that asks for something you will never grant before it runs.
`trine_stdhost_service(K, &needs)` names a standard service and the grants that answer it (SPEC §11.10).

A guest that needs something from outside (a file's bytes, the time, a network reply) executes `host K`. The VM
stops with `TRAP_HOST`, `trine_vm_trap_arg(vm)` = `K`, and everything else intact. The arguments are in `r1`-`r7`,
as for any call (SPEC §4.6). The host answers and resumes:

```c
int trap = trine_vm_call(vm, trine_image_entry(img), 0);
while (trap == TRAP_HOST) {
    int64_t reply = -1;                        /* unknown request            */
    switch (trine_vm_trap_arg(vm)) {           /* K: what is being asked     */
    case 1: reply = my_clock(); break;
    case 2: {                                  /* a request object in r1     */
        void *p; uint32_t len;
        if (trine_host_get(vm, trine_vm_reg(vm, 1), &p, &len) == 0)
            reply = handle_request(p, len);
        break; }
    }
    trine_vm_set_reg(vm, 0, reply);            /* the reply in r0            */
    trap = trine_vm_resume(vm, 0);             /* next instruction after host */
}
```

- **Resume keeps the call stack and saved registers,** so a request may come from inside any function. A new
  `trine_vm_call` instead starts a fresh stack and abandons the request.
- **Only a `host` stop or a budget stop resumes**. After `halt`, a top-level `ret` or
  any other trap, `trine_vm_resume` returns `TRINE_REFUSED` (-1) and changes nothing.
- **Record the replies and the run replays.** Steps accumulate across stops, so the same image with the same
  replies retires the same instructions and leaves the same bytes. `trine run --replies 5,6 --dump` is a recorded
  host: each stop gets the next value in `r0`.
- **The engine gives `K` no meaning.** Which requests exist, and which this guest may make, is the host's
  contract. The standard host's contract is SPEC §11.

---

## The contract, call by call

| call | returns | and |
|---|---|---|
| `trine_api` | the API generation the engine implements | compare it with `TRINE_API` before anything else |
| `trine_image_load` | 0 and the image, or non-zero with the reason in `err` | everything is validated here; nothing in a loaded image changes again |
| `trine_vm_new` | 0 and the VM; `TRAP_ALLOC` if the memory cannot be had; `TRINE_REFUSED` if an option is out of range (`mem` below the image's, above `TRINE_MAX_MEM`, or not a multiple of 8), or if the JIT was built from another image | the VM borrows the image, the pool and the JIT. The image's data items are placed in its memory here, before anything the host puts, so `trine_vm_mem_used` is theirs at once and a `trine_host_put` that leaves no room fails as itself |
| `trine_vm_call`, `trine_vm_resume` | a trap code: `TRAP_NONE` at `halt` or a top-level `ret`, `TRAP_HOST` at a request | `call` returns `TRINE_REFUSED` (-1), changing nothing, for an entry outside the code; `resume` after anything but a host stop |
| `trine_host_put` | 0, or a trap code: `TRAP_ALLOC` for 0 bytes, more than 65,534, or no room | `data` may be NULL, which gives a zeroed object |
| `trine_host_get` | 0, or the trap a guest load would raise (`TRAP_SPAN`, `TRAP_GEN`, `TRAP_EPOCH`) | the pointer is into guest memory, valid until that object is freed or reset, or the VM closes. To read: it resolves memory lent read-only |
| `trine_host_get_w` (1.1) | 0, or the trap a guest store would raise: those, and `TRAP_READONLY` for memory lent read-only | the same pointer, for a host that writes through it |
| `trine_jit_build` | a JIT, or NULL where there is no code generator | NULL is always valid: the VM interprets. An image whose machine code would pass `TRINE_JIT_MAX_CODE` (1 GiB) gets a JIT that compiled nothing (`trine_jit_available` is 0), and runs interpreted. A JIT serves VMs of the image it was built from and no other's; it keeps that image's address, so free the JIT before its image |
| `trine_pool_create` | a pool, or NULL | a NULL pool is always valid: every verb runs serially on the calling thread. When the system starts fewer threads than asked for, the pool has those that started (`trine_pool_threads` says how many) |
| `trine_pool_set_mode` (1.1) | nothing | `TRINE_DISPATCH_THRESHOLD`, the default, is 1.0's rule; `TRINE_DISPATCH_LEARNED` times real calls and chooses among 1, 2, 3, 4, 6 or all workers per kind and size. Results are the same bytes in both |
| `trine_pool_save` (1.1) | the bytes a learning pool's table needs; it writes them only if `cap` is at least that | 0 if the pool has learned nothing. Keep the bytes where you like; the guest takes no part |
| `trine_pool_load` (1.1) | 0, or -1 for a table from another format or machine shape (worker count, processor count) | a loaded size runs its saved best, with no exploring, for its first 64 calls |
| `trine_dispatch_report` (1.1) | nothing | prints a learning pool's table: per kind and size class, the best count, each estimate, and how many calls explored |
| `trine_run_many` (1.1) | the workers that ran an item; -1 if the job or its `run` is NULL | items 0..n-1, each once, on the pool's threads, the caller as worker 0. A NULL or one-worker pool, or a call from inside an item, runs them all on the calling thread, in order. `trine_calibrate` from inside an item does nothing: calibrate before |
| `trine_cores` (1.1) | the cores this process may use, at least 1 | on Windows the physical cores in its affinity mask, elsewhere the online processors; counted at each call |
| `trine_vm_lend` (1.1) | 0; -1 for no VM, or for 1 to 7 bytes or more than `TRINE_LEND_MAX` | lends `bytes` read-only at offsets from 2^31, replacing an earlier lend; NULL or 0 withdraws. The VM borrows them: keep them, unchanged, while it runs |
| `trine_vm_lend_rw` (1.1) | as `trine_vm_lend` | lends `bytes` writable to one VM: writes there reach them, `free` traps `readonly`. While it runs, no other VM borrows them and the host does not touch them |
| `trine_lend_header`, `trine_lend_ref` (1.1) | an object header for lent bytes; a reference to byte `at` of them | the header goes in the 8 bytes before the payload; the generation must match the reference's |

**Running a program you did not write:**
- **Give every call and resume a step budget.** `max_steps` 0 means no limit. A step is one instruction, and a
  verb costs `1 + ceil(quantity / 8)`, so a budget bounds work, not only instructions. The JIT stays on
  under a budget and stops exactly where the interpreter would.
- **A budget stop is a pause**. `trine_vm_resume(vm, more)` continues at the instruction it did not
  run; `trine_vm_trap_arg(vm)` is the steps that instruction needs (1, or a verb's whole cost), and a resume with
  less stops again without progress. So a host can run a guest in slices, and the result is the same as one
  unbounded run.
- **Check the memory it asks for.** `trine_image_mem(img)` is at most 2 GiB (32 MB in 1.0), and you can refuse an
  image that wants more than you will give before `trine_vm_new`.
- **Check what it can request.** Use `trine_image_host_next` (SPEC §11.10), and grant only that.

**Threads:**
- A VM belongs to one thread at a time.
- `trine_assemble` may be called from many threads at once. It runs the assembler written in Trine: the
  first call in a process loads and compiles it, and one VM is kept for later calls (32 MB of address
  space, its pages taken as they are used). A call that finds it busy makes its own VM and frees it.
- A pool must not be called from two host threads at once.
- **Many programs at once**: `trine_run_many(pool, n, &job)` runs n items on the pool's own threads,
  each worker taking the next item as it finishes one, so a worker on a busy core takes fewer. Give each worker
  its own VM in `job.open` (one image and one JIT may serve them all); worker numbers are stable, so
  a host may keep them between calls in an array of `trine_pool_threads(pool)`. Write item i's result to slot i. A VM inside an item may use the same pool:
  while the items run, its verbs run serially on their own thread. Each VM has its own memory, so a large table
  put into each is copied once per worker. Lend it
  instead (1.1, above): one copy for every worker.
- **One image and one JIT may serve many VMs at once**, each VM on its own thread. Every run takes
  the image and the JIT as `const`, and the compiled code's pages are read-and-execute only. Tested with eight
  VMs at once; no thread sanitizer has been run on it. A host with many
  connections loads and compiles its program once. Free the VMs before the JIT and the image.
- The standard host starts one thread of its own, on Windows only, and only if a granted program reads or waits
  on standard input while it is a pipe. The thread reads the pipe for the whole process, so `WAIT` can
  sleep on an event instead of polling, and it lives until the process ends. Do not read a piped standard input
  yourself once a program has: the bytes may already be in the host's buffer.

---

## What the host owns

Trine has **no I/O, no storage, no clock, no syscalls, and no ambient
authority**. That is the boundary that makes the sandbox mean anything: a guest
can compute, and it can touch memory the host explicitly handed it, and that is
all.

So the host owns files, sockets, the clock, and every decision about what data
the guest is allowed to see. A guest cannot reach outside its own VM: every
access is checked against that VM's memory, and a reference made up from an
integer reads nothing of another VM or of the host.

**Inside one VM a reference is not a capability.** `slice` cannot grow a
reference, but a guest can build one from an integer, and a forged reference
that names a live object of the same VM, or more of it than was handed over,
passes the checks (SPEC §3.1). `trine_host_get` accepts one as it accepts any
other. So do not put two parties that must not read each other in one VM, and
do not treat a reference a guest hands back as proof of what it was given:
give each party its own VM, and lend each only what it may see.

---

## Determinism, and what you can rely on

For the same image and the same inputs, Trine produces **the same bytes** —
including retired-instruction counts — across:

- Windows, macOS and Linux
- x86-64 and arm64
- 1, 2, 4 and 12 workers
- JIT on and off, SIMD on and off, hoisting on and off
- floats on, where results are canonicalised so NaN payloads cannot differ

Fifteen determinism gates enforce the worker-count half in every run of the
suite (`tests/run.sh`). This is
the property most likely to be load-bearing for an embedder: **exact step counts
mean metering is free and exact** rather than an approximation bolted on, and
identical bytes across machines is what record-and-replay, lockstep simulation
and consensus all need.

Two things are explicitly *not* promised. **Timing** is not deterministic —
Dispatch chooses strategy from thresholds it measures on the machine, so the
same program may run serially here and across twelve workers there. And
**performance is not portable** even though the contract is: there is no
code generator for ARM, so the same image runs slower there. Same answer everywhere;
not the same speed.

---

## Building

```
./build.sh              # the engine and the loader suite
./build.sh float        # the optional float engine, and a deliberately wrong one for the tests
./build.sh ubtrap       # UB compiles to a trap instead of undefined behaviour
./build.sh api          # this guide's API, through the public headers alone
./tests/run.sh          # the conformance suite, fifteen determinism gates among them
```

`-ffp-contract=off` is in the **base** flags, not the float target's, so a float
build cannot be produced without it: a compiler that fused `a*b+c` into one
rounding step would be more accurate and therefore give a *different* answer.

/* Trine: the public API.
 *
 * What an embedder includes, and all it needs: limits, traps, the image and its
 * reach, the VM, host requests and host data, the verb descriptor's layout,
 * pools, the JIT handle and the assembler. docs/EMBEDDING.md is the guide.
 *
 * Every engine object is opaque: an embedder holds a pointer and
 * reads it through the calls below, so nothing here exposes a layout. */
#ifndef TRINE_H
#define TRINE_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

/* ---- limits ------------------------------------------------------------ */

/* 64 registers, 6-bit fields:
 * a 6-bit field addresses exactly 0..63 and exactly 64 registers exist, so
 * "register index out of range" is UNREPRESENTABLE and no
 * check for it exists anywhere. */
#define TRINE_NREG        64

/* Constant and data-item indices ride in the 18-bit immediate, so each table holds 262,144. Every target is
 * still provable at load. */
#define TRINE_MAX_CODE    (1u << 24)
#define TRINE_MAX_CONSTS  (1u << 18)

#define TRINE_CALL_DEPTH  1024
/* the most frames a host may give a VM (TrineOptions.depth); the
 * default stays TRINE_CALL_DEPTH. A call stack and its save ranges take 6
 * bytes a frame. */
#define TRINE_MAX_DEPTH   (1u << 20)
/* registers `save` may hold across all live frames. A constant of
 * the specification, not of the machine, so the `save` trap fires at the same
 * point everywhere: 1,024 frames x 16 registers. */
#define TRINE_SAVE_WORDS  16384u

/* ---- versions -----------------------------------------------
 * Three numbers, each changing only for its own reason:
 *   TRINE_API            this header's calls and what they mean. A host built
 *                        against it checks trine_api() == TRINE_API at start.
 *   TRINE_IMAGE_VERSION  the image format; it changes only when images do.
 *   TRINE_RELEASE        the engine release, as `trine version` reports it and
 *                        the git tag names it. */
#define TRINE_API            1
#define TRINE_IMAGE_VERSION  4
#define TRINE_RELEASE     "1.1.0"
uint32_t    trine_api(void);
const char *trine_release(void);

/* Returned by a call that refuses a request it cannot meaningfully carry out,
 * changing nothing: an option out of range, an entry outside the code, a
 * resume after anything but a host stop or a step-budget stop. Never a trap
 * code. */
#define TRINE_REFUSED (-1)

/* Guest memory. */
#define TRINE_MAX_MEM     0x80000000u
#define TRINE_MAX_CHUNKS  8192u
/* the most machine code one image is compiled to, 1 GiB. Past it nothing
 * is compiled and the program runs interpreted: the code's jumps are 32-bit, and nothing bounded its size. */
#ifndef TRINE_JIT_MAX_CODE
#define TRINE_JIT_MAX_CODE 0x40000000u
#endif
#define TRINE_MAX_OBJ     65534u        /* 0xFFFF reserved in `len`         */

/* ---- traps ------------------------------------------------------------- */
/* Terminal and deterministic: a trap is a result carrying (code, pc). */
enum {
    TRAP_NONE = 0,          /* HALT — normal termination                   */
    TRAP_USER,              /* the TRAP instruction                        */
    TRAP_DIV_ZERO,
    TRAP_DIV_OVERFLOW,      /* INT64_MIN / -1 and its MOD                  */
    TRAP_CALL_DEPTH,
    TRAP_RET_EMPTY,         /* The number stays so the others keep theirs. */
    TRAP_PC_OVERRUN,        /* execution reached the sentinel              */
    TRAP_STEP_BUDGET,       /* resumable at the instruction it did
                             * not run; trap_arg is the steps that needs */
    TRAP_BAD_OPCODE,        /* defence in depth; the loader proves absence */
    TRAP_SPAN,              /* outside the reference's span, or the region */
    TRAP_GEN,               /* stale reference: generation mismatch        */
    TRAP_EPOCH,             /* reference from before an arena reset        */
    TRAP_ALLOC,             /* out of memory, a size out of range, or a
                             * free list the program corrupted  */
    TRAP_SLICE,             /* a narrowing that would grow the reference   */
    TRAP_FREE,              /* free of a non-pool or invalid reference     */
    TRAP_VERB,              /* malformed descriptor: kind, acc, shape, rsvd */
    TRAP_VERB_ALIAS,        /* a verb's destination overlaps one of its
                             * sources, and the kind does not partition them
                             * identically. Its own code because it is the one
                             * trap that exists to hold a CONCURRENCY property
                             * rather than a memory-safety one. */
    TRAP_FLOAT_DOMAIN,      /* f2i of a NaN or of a value outside i64. IEEE
                             * leaves this UNDEFINED and hardware disagrees --
                             * x86 gives INT64_MIN, ARM saturates. A substrate
                             * whose whole claim is byte-identical output
                             * across platforms cannot inherit a disagreement,
                             * so the case that hardware does not settle is a
                             * trap rather than a value. */
    TRAP_SAVE,              /* a second `save` in one frame, or
                             * the save area (TRINE_SAVE_WORDS) is full */
    TRAP_FUNC,              /* callx/tailx index outside the
                             * image's function table */
    TRAP_HOST,              /* `host K`, a request. A host may
                             * continue past it, and past a step-budget stop:
                             * trine_vm_resume */
    TRAP_INTERRUPT,         /* RESERVED, never raised yet. A host
                             * asking a running VM, from another thread, to
                             * stop; resumable, and never changing a result.
                             * Its number is fixed now so 1.0 can freeze it;
                             * the call that raises it comes later. */
    TRAP_READONLY,          /* a store or `free` in memory lent read-only (SPEC §3.1) */
    TRAP__COUNT
};
const char *trine_trap_name(int trap);

/* ---- verbs ------------------------------------------------------------- */
/* A verb declares INTENT — kind, quantity, accumulator, operands — and never
 * strategy. The descriptor is an ordinary arena object dispatched by an
 * ordinary reference, so it is validated by the ordinary deref check.
 *
 *   +0  u16 kind    +2  u16 acc     +4  u32 quantity
 *   +8  i64 ref0 (dst)   +16 i64 ref1   +24 i64 ref2
 *   +32 i64 p0           +40 i64 p1     +48 i64 p2
 *   +56 u64 reserved — proved zero
 */
#define TRINE_DESC_BYTES 64u

enum { TV_NONE = 0, TV_ELEMENTWISE = 1, TV_MAC = 2, TV_SCAN = 3,
       TV_FSCAN = 4, TV_GROUP = 5,
       /* GATHER -- the verb that DECLARES INDEPENDENCE.
        *
        * sum of data[idx[i]] over an index vector. Every access is independent of every other.
        *
        * Indices are validated in ONE SEQUENTIAL PREPASS, not per access. */
       TV_GATHER = 6,
       /* FUSE takes a BOUNDED CHAIN of stages and runs them in ONE PASS: the column is touched once, the mask never
        * lands in memory, and the predicate can be any left-to-right combination of AND and OR across several
        * columns. */
       TV_FUSE = 7,
       TV__COUNT };

/* A FUSE stage: 16 bytes, and the array of them is an ordinary arena object
 * validated like any other operand.
 *
 * Stages form a DISJUNCTIVE NORMAL FORM. An FS_AND_* stage ANDs into the
 * current term; an FS_OR_* stage CLOSES the current term and opens a new one.
 * The mask is the OR of the terms.
 *
 * That makes the chain boolean-COMPLETE. A flat left-to-right mask cannot
 * express `a AND (b OR c)` -- the parenthesis is a second accumulator, and no
 * ordering of one running mask produces it. Every boolean expression has a
 * DNF, so with terms every predicate fits: `a AND (b OR c)` is
 * `(a AND b) OR (a AND c)`, four filter stages.
 *
 * It also yields the CONVENTIONAL precedence, AND binding tighter than OR,
 * which is what anyone writing the predicate expects. Converting an arbitrary
 * expression to DNF is the job of a compiler above the ISA; the substrate does
 * not guess at binding order, it just executes the normal form. */
enum {
    FS_AND_GT = 1, FS_AND_LT, FS_AND_GE, FS_AND_LE, FS_AND_EQ, FS_AND_NE,
    FS_OR_GT, FS_OR_LT, FS_OR_GE, FS_OR_LE, FS_OR_EQ, FS_OR_NE,
    FS_SUM,        /* terminal: sum this column over the surviving rows */
    /* terminals that keep the surviving rows' extreme. FS_MIN and
     * FS_MAX order the column as signed 64-bit integers; FS_FMIN and FS_FMAX
     * as binary64 in IEEE 754's totalOrder (-NaN < -inf < -0 < +0 < +inf <
     * +NaN), in a float engine only. A total order makes the answer one of the
     * inputs whatever the grouping, so any worker count gives the same bytes. */
    FS_MIN, FS_MAX, FS_FMIN, FS_FMAX,
    FS__COUNT
};
#define TRINE_MAX_STAGES 8
#define TRINE_STAGE_BYTES 16u

/* TV_GROUP -- a grouped aggregate:
 *
 *     SELECT k, COUNT(*), SUM(v) FROM t GROUP BY k
 *
 *   REF0  accumulator: ngroups pairs of (count, sum), 16 bytes each
 *   REF1  a flat vector of 2*nchunk chunk references: all key chunks, then all
 *         value chunks -- the same column-major layout FSCAN uses
 *   P0    ngroups, 1..256      P1  nchunk      P2  rows per chunk
 *   quantity = nchunk * rows
 *
 * THE KEY DOMAIN IS BOUNDED and a key outside it TRAPS. That is the
 * dictionary-encoded case every column store optimises, and it is also what
 * makes the verb partitionable: each worker gets its OWN accumulator array and
 * they are combined in group order afterwards, so the result does not depend on
 * how many workers ran. An unbounded key domain would need a hash table per
 * worker, which is a different verb and a different set of guarantees. */
#define TRINE_MAX_GROUPS 256u

/* TV_FSCAN -- a filtered scan over SEVERAL columns:
 *
 *     SELECT COUNT(*), SUM(col0) WHERE p0(col0) AND p1(col1) AND ...
 *
 *   REF0  destination: count then sum, 16 bytes
 *   REF1  a FLAT vector of ncols*nchunk chunk references, COLUMN-MAJOR --
 *         chunk[col*nchunk + c]. One level of nesting, exactly like SCAN's.
 *   REF2  ncols predicates, 16 bytes each: i64 threshold then u32 op
 *   P0    ncols        P1  nchunk        P2  rows per chunk
 *
 * QUANTITY IS PREDICATE EVALUATIONS -- nchunk*rows*ncols -- not rows. The
 * per-row cost scales with ncols, so a threshold expressed in rows would be
 * right for one column count and wrong for every other. MAC already counts
 * M*K*N rather than rows for the same reason.
 *
 * Column 0 is the aggregate column and every column is filtered, so ncols == 1
 * is exactly SCAN with an explicit operator. */
enum { TP_NONE = 0, TP_GT = 1, TP_LT = 2, TP_GE = 3, TP_LE = 4,
       TP_EQ = 5, TP_NE = 6, TP__COUNT };
#define TRINE_PRED_BYTES 16u
#define TRINE_MAX_COLS   8u

/* TV_SCAN's source operand is a VECTOR of references — an object holding
 * `p1` chunk references, each covering `p2` rows. The operands are checked
 * once per verb. */
enum { TA_NONE = 0, TA_I32 = 1, TA_I64 = 2,
       /* Selects the float kernel of a kind that has one. A verb KIND is a
        * shape (scan, reduce, group); the accumulator is its arithmetic. So
        * floats need no new kinds -- the descriptor already carried the field
        * that says which arithmetic to use.
        *
        * Unlike a float OPCODE, this cannot be rejected at load: the
        * descriptor is ordinary arena data a program writes at run time, so
        * an engine built without floats can only TRAP on it. The distinction
        * is between what the image declares and what the program computes. */
       TA_F64 = 3,
       /* ---- PACKED COLUMN WIDTHS ----
        * For the scan family, `acc` names the COLUMN ELEMENT TYPE and
        * accumulation always widens to i64. Values are sign-extended on load,
        * so a narrow column answers exactly what the same data as i64 would. */
       TA_I16 = 4,
       TA_I8  = 5 };
       /* 6 and 7 are unassigned. */

/* ---- Dispatch ----
 * Strategy selection from KIND and QUANTITY.
 *
 * Determinism survives parallelism: both partitions are disjoint-write and
 * both kernels accumulate in integers, which is order-free, so a threaded run
 * is bit-identical to a serial one by construction. Strategy may differ
 * between machines; results may not. */
typedef struct TrinePool TrinePool;
TrinePool *trine_pool_create(int nthreads);   /* <=0 selects the core count */
void trine_pool_destroy(TrinePool *p);
void trine_pool_force_serial(TrinePool *p, int on);
int  trine_pool_threads(const TrinePool *p);
/* The calibrated quantity at which threading is predicted to pay, per kind. */
uint32_t trine_pool_threshold(const TrinePool *p, uint16_t kind);
/* Called from inside a trine_run_many item it does nothing, and the report says so: the pool's verbs run
 * serially there and read no calibration. Calibrate before trine_run_many. */
void trine_calibrate(TrinePool *p);
void trine_calibration_report(TrinePool *p, FILE *out);

/* how a pool chooses its workers.
 *   THRESHOLD  (the default) 1.0's rule: a calibrated threshold per kind, then
 *              one worker or all of them.
 *   LEARNED    times its real calls and, per kind and size class, climbs to the
 *              fastest of 1, 2, 3, 4, 6 or all its workers; a count below all
 *              runs on a smaller pool of its own, so it wakes and waits on only
 *              those threads. No calibration probe is run. Each new size starts
 *              at one worker, so it suits a process that runs for long.
 * Results are the same bytes either way; only the time differs. */
enum { TRINE_DISPATCH_THRESHOLD = 0, TRINE_DISPATCH_LEARNED = 1 };
void trine_pool_set_mode(TrinePool *p, int mode);
/* What a learning pool has learned, for the embedder to keep (in a file, if it
 * likes) and hand to the next process on this machine. save returns the bytes
 * it needs; it writes them only if cap is at least that. load returns 0, or -1
 * for a buffer from another format or another machine shape (worker count,
 * processor count), which it ignores. The guest takes no part in either. */
size_t trine_pool_save(const TrinePool *p, void *buf, size_t cap);
int    trine_pool_load(TrinePool *p, const void *buf, size_t n);
/* Each kind's learned table: size class, best worker count, the estimates, and
 * how many calls explored. A choice nobody can see is a choice nobody checks. */
void trine_dispatch_report(const TrinePool *p, FILE *out);

/* run many programs side by side on a pool's threads.
 * Items 0..n-1 each run exactly once; the calling thread is worker 0, and each
 * worker takes the next item from a shared counter until none is left, so a
 * worker on a core other programs keep busy takes fewer. open (optional) runs
 * once per worker before its first item and returns that worker's state; run
 * does one item; close (optional) runs after the worker's last item. Write
 * item i's result to slot i and the results are in input order, whichever
 * worker ran it.
 *
 * Worker numbers are below trine_pool_threads(p) and stable: pool thread w is
 * always worker w, so a host may keep each worker's image, JIT and VM between
 * calls. While this runs, the pool's verbs run serially on the thread that
 * calls them, so a VM inside an item may use the same pool. A NULL pool, a
 * one-worker pool, or a call from inside an item runs every item on the
 * calling thread, in order, as worker 0 (a nested job should open its own
 * state). Returns the workers that ran an item, or -1 if job or job->run is
 * NULL. */
typedef struct TrineMany {
    void *(*open)(void *ctx, uint32_t worker);
    void  (*run)(void *ctx, void *state, uint32_t item);
    void  (*close)(void *ctx, void *state);
    void  *ctx;
} TrineMany;
int trine_run_many(TrinePool *p, uint32_t n, const TrineMany *job);
/* The cores this process may use, counted at each call: on Windows the
 * physical cores in its affinity mask, elsewhere the online processors. At
 * least 1. A size for a pool that runs many narrow programs. */
int trine_cores(void);

/* ---- image ------------------------------------------------------------- */

typedef struct TrineImage TrineImage;

/* Loads AND fully validates. Returns 0 and sets *out, or non-zero with the
 * reason in `err` and *out NULL. Takes bytes rather than a path so the
 * validator is directly testable against hostile images; the image keeps no
 * pointer into them. Free with trine_image_free (NULL is a no-op). */
int  trine_image_load(TrineImage **out, const uint8_t *bytes, size_t nbytes,
                      char *err, size_t errsz);
void trine_image_free(TrineImage *img);
uint32_t trine_image_entry(const TrineImage *img);  /* where a run starts      */
uint32_t trine_image_mem  (const TrineImage *img);  /* guest memory it asks for */

/* Exports: names a host can call, from the image's EXPORTS section
 * (`.export` in the assembler). `trine_image_export` gives the i-th name and
 * its word (NULL past the end); `trine_image_lookup` finds one by name: 0, or
 * -1 if the image does not export it. Pass the word to trine_vm_call. */
uint32_t    trine_image_exports(const TrineImage *img);
const char *trine_image_export (const TrineImage *img, uint32_t i, uint32_t *pc);
int         trine_image_lookup (const TrineImage *img, const char *name, uint32_t *pc);

/* Reach (SPEC §11.10): the smallest K >= `from` that a `host`
 * instruction in the image names, or TRINE_NO_HOST; `sites` (may be NULL) gets
 * how many instructions name it. K is an immediate and the code is the whole
 * program, so these K are every request a run can make: an upper bound, since
 * unreachable code counts too. Enumerate with from = 0, then K + 1. */
#define TRINE_NO_HOST 0xFFFFFFFFu
uint32_t trine_image_host_next(const TrineImage *img, uint32_t from, uint32_t *sites);

/* ---- JIT ----
 * A straight x86-64 region encoder for the scalar core. Compiled at load.
 *
 * PUBLISH, NEVER PATCH: the code array is never written.
 *
 * The step count is EXACT: each basic block adds its own instruction count on
 * exit, so the whole conformance suite runs with the JIT on and demands
 * byte-identical output, step counts included. */
typedef struct TrineJit TrineJit;

/* A JIT serves VMs of the image it was built from, and no other's
 * (trine_vm_new refuses). It keeps the image's address, not the image: free
 * the JIT before its image. */
TrineJit *trine_jit_build(const TrineImage *img);
void      trine_jit_free(TrineJit *j);
int       trine_jit_available(const TrineJit *j);
/* Target-level: does this build have a code generator at all? Lets a harness
 * ASK, instead of inferring it from a warning string on stderr. */
int       trine_jit_supported(void);
/* Whether the SIMD verb kernels will run on this engine + this CPU. A
 * capability question, not a tuning knob — there is no way to turn them off at
 * run time, because an answer must not depend on a flag. */
int       trine_simd_available(void);

/* ---- VM (opaque) -----------------------------------------
 * A VM is one guest: registers, a call stack, memory and a step count. It is
 * bound to one image for life, and it borrows the image, the pool and the JIT,
 * which must outlive it.
 *
 *   new     allocates the guest's memory, once
 *   call    enters at `entry_pc`. Memory and registers PERSIST from the
 *           previous call; the call stack starts empty; steps accumulate.
 *           It returns when the program halts, when a `ret` finds the call
 *           stack empty (the frame the host entered has returned), at a host
 *           request, or at a trap.
 *   resume  continues after a host request
 *   free    releases it all */
typedef struct TrineVM TrineVM;

/* Options at creation. `size` lets a later engine add fields at the end: set
 * it with TRINE_OPTIONS_INIT, and an engine reads only the fields it covers. */
typedef struct {
    size_t   size;       /* sizeof(TrineOptions)                              */
    uint32_t mem;        /* guest memory in bytes; 0 = what the image asks
                            for. At least that, at most TRINE_MAX_MEM, and a
                            multiple of 8 (refused otherwise).     */
    uint32_t pad;        /* 1.0's padding, never read: a 1.0 host may leave
                            it unset, and its size (16) stops here.           */
    uint32_t depth;      /* 1.1: call frames; 0 = TRINE_CALL_DEPTH. At most
                            TRINE_MAX_DEPTH.                                  */
} TrineOptions;
#define TRINE_OPTIONS_INIT { sizeof(TrineOptions), 0, 0, 0 }

/* Returns 0 and sets *out. TRAP_ALLOC if the memory cannot be had;
 * TRINE_REFUSED if an option is out of range, or if `jit` was built from
 * another image than `img`. *out is NULL on failure.
 * `pool` NULL runs every verb serially on the calling thread, `jit` NULL
 * interprets, `opt` NULL means TRINE_OPTIONS_INIT.
 * The image's data items are placed in the new VM's memory here, before
 * anything the host puts: trine_vm_mem_used is theirs at once. */
int  trine_vm_new(TrineVM **out, const TrineImage *img, TrinePool *pool,
                  const TrineJit *jit, const TrineOptions *opt);
void trine_vm_free(TrineVM *vm);                 /* NULL is a no-op */

/* max_steps == 0 means unbounded; a verb costs 1 + ceil(quantity / 8) steps.
 * Returns the trap code: TRAP_NONE at `halt`
 * or a top-level `ret`, TRAP_HOST at a request, or the trap that stopped it.
 * TRINE_REFUSED, changing nothing, if entry_pc is not an instruction. */
int  trine_vm_call(TrineVM *vm, uint32_t entry_pc, uint64_t max_steps);

/* ---- host requests: the guest asks, the host answers ----
 * The arguments are in r1-r7, as for any call, and the reply goes in r0 or in guest memory (`trine_host_put` /
 * `trine_host_get`).
 *
 * `trine_vm_resume` continues at the instruction after `host`, with the call
 * stack and every `save` intact, so a request can come from inside any call.
 * `max_steps` is a fresh budget for this entry, as for `trine_vm_call`, and
 * steps keep accumulating, so a run whose replies are recorded replays
 * exactly. After a step-budget stop it continues AT the instruction it did
 * not run (trine_vm_trap_arg is the steps that needs). After any
 * other trap, or none, it refuses: it returns TRINE_REFUSED and changes
 * nothing, so a program stopped by an error cannot be pushed past it. */
int  trine_vm_resume(TrineVM *vm, uint64_t max_steps);

/* ---- reading and writing a VM ------------------------------------------- */
int      trine_vm_trap    (const TrineVM *vm);  /* how the last entry stopped */
int64_t  trine_vm_trap_arg(const TrineVM *vm);  /* K of a request; `trap`'s code;
                                                  * a budget stop's steps needed */
uint32_t trine_vm_pc      (const TrineVM *vm);  /* the instruction it stopped at */
uint64_t trine_vm_steps   (const TrineVM *vm);  /* every step it has retired */
/* Registers; `r` is taken modulo TRINE_NREG. */
int64_t  trine_vm_reg     (const TrineVM *vm, unsigned r);
void     trine_vm_set_reg (TrineVM *vm, unsigned r, int64_t v);
uint32_t trine_vm_mem_size(const TrineVM *vm);  /* the guest's memory, bytes */
/* Bytes the arena and the pool have claimed. A freed pool block still counts:
 * only the pool reuses it. */
uint32_t trine_vm_mem_used(const TrineVM *vm);
/* The guest's `reset`, from the host's side: frees every arena object. */
void     trine_vm_reset   (TrineVM *vm);
/* every reset since the VM was created, the guest's and the host's.
 * Generations are 16 bits, so a reference to an arena object from reset count
 * N is refused until count N + 65,535, when the epoch it carries comes round
 * again. A host that holds references across resets, or runs one VM for that
 * many requests, retires them (or the VM) before then. */
uint64_t trine_vm_resets  (const TrineVM *vm);

/* ---- host data: getting real work IN ----
 * How a host hands the guest a buffer. `put` allocates properly, copies,
 * and returns an ordinary reference; `get` resolves one through exactly the
 * check a guest LOAD uses, so a host cannot read past a span either.
 *
 * A host that WRITES through the pointer asks with `get_w` (1.1):
 * the check a guest STORE uses. The two differ only for lent memory (below):
 * a reference into a read-only lend resolves with `get` and is TRAP_READONLY
 * with `get_w`. Writing through a pointer `get` returned can change bytes that
 * other VMs are reading.
 *
 * The guest receives the reference in a register: registers persist across
 * `trine_vm_call`, so the host sets one with trine_vm_set_reg and the program
 * reads it. */
int trine_host_put(TrineVM *vm, const void *data, uint32_t len, int64_t *out_ref);
int trine_host_get(const TrineVM *vm, int64_t ref, void **out, uint32_t *out_len);
int trine_host_get_w(TrineVM *vm, int64_t ref, void **out, uint32_t *out_len);

/* ---- lent memory (additions for 1.1) ---------------------------
 *
 * `put` copies bytes INTO one VM. A table many VMs read would be copied once
 * per VM, and a VM's own memory is at most TRINE_MAX_MEM. Instead a host may
 * LEND bytes: the VM reads them, read-only, at offsets 2^31 + [0, n), and any
 * number of VMs, on any threads, may borrow the same bytes at once.
 *
 * The lent bytes hold Trine objects, laid out by the host: each payload is
 * preceded by its 8-byte header, trine_lend_header(size, gen), so a reference
 * into them is checked as any other (span, generation, epoch). A big table is
 * a chunk table, as a large SCAN operand is. trine_lend_ref(at, len, gen) is a
 * reference to the payload at lent offset `at`; hand the guest one with
 * trine_vm_set_reg. Reads work everywhere a read works; a store, a `free`, a
 * `copy` into them or a verb writing them traps TRAP_READONLY.
 *
 * trine_vm_lend replaces any earlier lend; NULL or 0 withdraws it. 8 <= n <=
 * TRINE_LEND_MAX. Lend between calls, or while the VM waits on a request, never
 * while it runs. THE HOST KEEPS THE BYTES VALID AND UNCHANGED while any VM that
 * borrows them runs: Trine never writes them. trine_host_get on a lent
 * reference returns a pointer into them, to read; trine_host_get_w refuses
 * it (TRAP_READONLY). Returns 0, or -1. */
#define TRINE_LEND_MAX (0x80000000u - 65536u)
int      trine_vm_lend     (TrineVM *vm, const void *bytes, size_t n);
/* trine_vm_lend_rw lends the same way, but WRITABLE: st, stx, copy's
 * destination and a verb's outputs reach the bytes (free still traps
 * TRAP_READONLY: the objects are the host's). THE HOST'S DUTY: while a VM that
 * holds bytes writable runs, no other VM borrows them and the host does not
 * touch them. Either call replaces the lend. */
int      trine_vm_lend_rw  (TrineVM *vm, void *bytes, size_t n);
uint64_t trine_lend_header (uint32_t size, uint16_t gen);
int64_t  trine_lend_ref    (uint32_t at, uint32_t len, uint16_t gen);

/* ---- assembler --------------------------------------------------------- */

int trine_assemble(const char *src, size_t srclen,
                   uint8_t **out_bytes, size_t *out_len,
                   char *err, size_t errsz);

#endif /* TRINE_H */

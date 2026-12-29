/* Trine internals: the instruction encoding, opcodes, the image
 * format's header, references and object headers, allocation, the deref check,
 * Dispatch's work functions and the JIT's native interface.
 *
 * Mechanical choices are marked. */
#ifndef TRINE_INT_H
#define TRINE_INT_H

#include "trine.h"
#include <string.h>

/* ---- image format ------------------------------------------------------ */
#define TRINE_HDR_BYTES   40                 /* image header, v3 */
#define TRINE_MAGIC       0x304E5254u        /* 'T','R','N','0' LE          */
/* header flag bit 0 says typed sections follow the data,
 * and header word 36 then holds their bytes. A section is u32 type, u32 length,
 * payload. A type with bit 31 set is REQUIRED: a loader that does not know it
 * refuses the image. Other unknown types are skipped. IMAGE.md §7. */
#define TRINE_IMG_SECTIONS  1u
#define TRINE_SEC_REQUIRED  0x80000000u
#define TRINE_SEC_EXPORTS   1u     /* names a host can call                 */
#define TRINE_SEC_NAMES     2u     /* reserved: debug names                 */
#define TRINE_SEC_LINES     3u     /* reserved: pc -> source line           */
#define TRINE_SEC_SIGNATURE 4u     /* reserved: a signature over the image  */
#define TRINE_MAX_SECTION_BYTES (16u << 20)   /* bounds the loader's walk */

/* ---- instruction encoding ---------------------------------------------- */
/*   RRR : op:8 | a:6 | b:6 | c:6 | f:6
 *   RI  : op:8 | a:6 | imm:18
 *   RRI : op:8 | a:6 | b:6 | imm:12
 * `a` is always bits 8..13 and `b` always bits 14..19 when present, so a
 * decoder finds a register without knowing the form. Mechanical.
 *
 * Every bit NOT used by an instruction's form is proved zero at load, so the
 * spare encoding space stays genuinely spare. */

#define T_OP(w)  ((uint8_t)((w) & 0xFFu))
#define T_A(w)   ((unsigned)(((w) >> 8)  & 0x3Fu))
#define T_B(w)   ((unsigned)(((w) >> 14) & 0x3Fu))
#define T_C(w)   ((unsigned)(((w) >> 20) & 0x3Fu))
#define T_F(w)   ((unsigned)(((w) >> 26) & 0x3Fu))
#define T_U18(w) ((uint32_t)((w) >> 14))

/* Sign extension without implementation-defined signed shifts (defined
 * once here so a JIT reproduces it exactly). */
static inline int64_t t_s18(uint32_t w)
{
    uint32_t u = (w >> 14) & 0x3FFFFu;
    return (int64_t)(int32_t)((u ^ 0x20000u) - 0x20000u);
}
/* a branch's target is relative to the branch's own word, so code can
 * outgrow 18 bits. The loader proves pc + offset lies in the code. */
static inline uint32_t t_target(uint32_t w, uint32_t pc)
{
    return pc + (uint32_t)t_s18(w);
}
static inline int64_t t_s12(uint32_t w)
{
    uint32_t u = (w >> 20) & 0xFFFu;
    return (int64_t)(int32_t)((u ^ 0x800u) - 0x800u);
}
/* Memory offsets are decoded UNSIGNED, so a negative offset into a reference
 * is UNREPRESENTABLE rather than checked.
 *
 * This replaced a bug the conformance suite caught: the runtime check folded
 * the negative case into `(uint64)imm + width > len`, and a sufficiently
 * negative imm wrapped that sum to a small value and PASSED. An offset before
 * the start of a span can never be valid here, so the right answer was to
 * remove the ability to write one, not to add a second compare. */
static inline uint64_t t_u12(uint32_t w) { return (w >> 20) & 0xFFFu; }

static inline uint32_t t_enc_rrr(uint8_t op, unsigned a, unsigned b,
                                 unsigned c, unsigned f)
{ return (uint32_t)op | (a << 8) | (b << 14) | (c << 20) | (f << 26); }
static inline uint32_t t_enc_ri(uint8_t op, unsigned a, uint32_t imm18)
{ return (uint32_t)op | (a << 8) | ((imm18 & 0x3FFFFu) << 14); }
static inline uint32_t t_enc_rri(uint8_t op, unsigned a, unsigned b,
                                 uint32_t imm12)
{ return (uint32_t)op | (a << 8) | (b << 14) | ((imm12 & 0xFFFu) << 20); }

/* ---- opcodes ----------------------------------------------------------- */
/* Every later addition needs a workload that wants it. */
enum {
    /* control */
    OP_HALT = 0x00, OP_TRAP = 0x01, OP_JMP = 0x02, OP_JZ = 0x03,
    OP_JNZ  = 0x04, OP_CALL = 0x05, OP_RET = 0x06,
    OP_HOST = 0x07,
    /* move / constants */
    OP_MOV  = 0x10, OP_LI  = 0x11, OP_LDC = 0x12,
    /* integer ALU */
    OP_ADD  = 0x20, OP_SUB = 0x21, OP_MUL = 0x22, OP_DIV = 0x23,
    OP_MOD  = 0x24, OP_NEG = 0x25, OP_AND = 0x26, OP_OR  = 0x27,
    OP_XOR  = 0x28, OP_NOT = 0x29, OP_SHL = 0x2A, OP_SHR = 0x2B,
    OP_SAR  = 0x2C, OP_ADDI = 0x2D,
    /* comparisons — result is 0 or 1 */
    OP_EQ   = 0x30, OP_NE  = 0x31, OP_LT  = 0x32, OP_LE  = 0x33,
    OP_GT   = 0x34, OP_GE  = 0x35,
    /* ---- memory ---- */
    /* checked loads: rA = mem[ref rB + imm12], sign-extended                */
    OP_LD8  = 0x40, OP_LD16 = 0x41, OP_LD32 = 0x42, OP_LD64 = 0x43,
    /* checked stores: mem[ref rA + imm12] = rB                              */
    OP_ST8  = 0x44, OP_ST16 = 0x45, OP_ST32 = 0x46, OP_ST64 = 0x47,
    /* reference narrowing — SHRINK ONLY, which is what keeps headers
     * unreachable from any reference a program can derive */
    /* `adv` (advance a reference's start) was specified, implemented, and
     * REMOVED when the conformance suite caught it: moving `off` forward means
     * `off-8` no longer finds the object's own header, so a legitimately
     * derived reference reads payload bytes as a header. It cannot be made
     * sound while the header sits at payload-8 and the reference has no spare
     * bits for a base. Dynamic indexing waits for a workload that needs it. */
    OP_SLICE = 0x48,   /* rA = rB limited to rC bytes                        */
    OP_COPY  = 0x49,   /* R[c] bytes from (rB, rB+1) to (rA, rA+1). */
    OP_RLEN  = 0x4A,   /* rA = span of rB, in bytes                          */
    OP_ALLOCA = 0x4B,  /* alloc.arena rA, rB — bump; freed only by reset     */
    OP_ALLOCP = 0x4C,  /* alloc.pool  rA, rB — free list, individual lifetime*/
    OP_FREE   = 0x4D,  /* free rA — pool objects only                        */
    OP_RESET  = 0x4E,  /* reset — arena epoch++, O(1) for any object count   */
    /* Dynamic indexing, in the form `adv` could not take: the REFERENCE still names its own object, so `off-8`
     * still finds its header. The moving part is the access, not the reference. */
    OP_LDX = 0x50,     /* ldx.64 rA, rB, rC — rA = mem[ref rB + R[rC]]       */
    OP_STX = 0x51,     /* stx.64 rA, rB, rC — mem[ref rA + R[rC]] = rB       */
    OP_VOP = 0x52,     /* vop rA — dispatch the descriptor referenced by rA  */
    /* ---- narrow dynamic access (SPEC §4.1) ----
     * The 64-bit forms above at 8/16/32 bits: loads sign-extend and stores truncate, exactly as ld.N/st.N, with
     * ldx's two-compare bound at the access's own width. */
    OP_LDX8  = 0x53, OP_LDX16 = 0x54, OP_LDX32 = 0x55,
    OP_STX8  = 0x56, OP_STX16 = 0x57, OP_STX32 = 0x58,
    /* Callee-saved registers in one instruction. */
    OP_SAVE  = 0x59,
    OP_TAIL  = 0x5A,
    OP_LTU   = 0x5B, OP_LEU = 0x5C,
    OP_LDD   = 0x5D, OP_CALLX = 0x5E, OP_TAILX = 0x5F,

    /* ---- floating point: OPTIONAL, and off by default ----
     * Integer-only is the default because integer-only is the fast, exactly
     * reproducible case, and everything the substrate promises about
     * determinism rests on integer addition being associative. Floats widen
     * what Trine can carry; they must not tax what it already carries. */
    OP_FADD = 0x60,    /* fadd rA, rB, rC                                    */
    OP_FSUB = 0x61,
    OP_FMUL = 0x62,
    OP_FDIV = 0x63,
    OP_FNEG = 0x64,    /* fneg rA, rB — sign flip, exact, never a NaN change */
    OP_I2F  = 0x65,    /* i2f  rA, rB — i64 -> f64, round-to-nearest-even    */
    OP_F2I  = 0x66,    /* f2i  rA, rB — f64 -> i64, TRUNCATES; NaN/inf trap  */
    OP_FLT  = 0x67,    /* flt  rA, rB, rC — rA = 1/0; NaN compares FALSE     */
    OP_FLE  = 0x68,
    OP_FEQ  = 0x69,
    /* A binary32 operation is exact as the binary64 operation followed by f2s: binary64 has more than 2 x 24 + 2
     * bits. */
    OP_FSQRT = 0x6A,   /* fsqrt rA, rB — correctly rounded; negative -> NaN  */
    OP_S2F  = 0x6B,    /* s2f  rA, rB — low 32 bits as binary32 -> f64, exact */
    OP_F2S  = 0x6C,    /* f2s  rA, rB — f64 -> binary32 bits, RNE, zero-ext. */
    /* span reductions. rA = the reduction of R[c] 8-byte elements of (rB, rB+1). The two .f64 forms
     * compare in IEEE 754's totalOrder, an integer compare on transformed bits: no float arithmetic, every engine. */
    OP_VSUM64 = 0x70,  /* vsum.i64 rA, rB, rC — the sum, wrapping            */
    OP_VMIN64 = 0x71,  /* vmin.i64 rA, rB, rC — the least, signed            */
    OP_VMAX64 = 0x72,  /* vmax.i64 rA, rB, rC — the greatest, signed         */
    OP_VMINF  = 0x73,  /* vmin.f64 rA, rB, rC — the least in totalOrder      */
    OP_VMAXF  = 0x74,  /* vmax.f64 rA, rB, rC — the greatest in totalOrder   */
    /* dot products of two spans of binary32, (rB, rB+1) and (rC, rC+1), R[a] elements each; rA then holds
     * the binary32 sum widened (a NaN canonical). Float engines only. .f32: DOT32's TA_S32 (sequential, unfused);
     * .f32x16: its TA_S32X16 (two 8-lane fused accumulators). vdot2 also writes rA+1: the first span's own dot. */
    OP_VDOT   = 0x75,  /* vdot.f32     rA, rB, rC                            */
    OP_VDOTX  = 0x76,  /* vdot.f32x16  rA, rB, rC                            */
    OP_VDOT2  = 0x77,  /* vdot2.f32    rA, rB, rC — and rA+1 = x.x           */
    OP_VDOT2X = 0x78,  /* vdot2.f32x16 rA, rB, rC — and rA+1 = x.x           */
    /* the elements of (rB, rB+1), R[c] of them, 8 bytes each, whose key lies in [R[c+1], R[c+2]] (signed):
     * their indices, ascending, as 4-byte integers to (rA, rA+1), unless R[a] is 0 (the count only); R[c] = the
     * count. The key: the element (.i64), or its totalOrder key (.f64: no float arithmetic, every engine). */
    OP_VSEL64 = 0x79,  /* vsel.i64 rA, rB, rC                                */
    OP_VSELF  = 0x7A,  /* vsel.f64 rA, rB, rC                                */
    /* elementwise, 8-byte elements, R[c] of them; op = R[c+1]: 0 add, 1 sub, 2 mul (low 64), 3 min, 4 max
     * (signed), 5 and, 6 or, 7 xor. vmap: (rA, rA+1)[i] = (rB, rB+1)[i] op R[c+2]. vzip: (rA, rA+1)[i] op= (rB, rB+1)[i]. */
    OP_VMAP64 = 0x7B,  /* vmap.i64 rA, rB, rC                                */
    OP_VZIP64 = 0x7C,  /* vzip.i64 rA, rB, rC                                */
    /* counting and accumulating into a table by key. Float engines only. Each operand names four
     * registers: rA.. the table (a reference, a byte offset, its slots, the groups so far: written), rB.. the keys
     * and the values (a reference and a byte offset each; R[c] binary64 each), rC.. n (written: the rows taken), the
     * op (0 count, 1 sum, 2 least, 3 greatest), the least key, the first row's number. A slot is 16 bytes (u32 rows,
     * u32 the first row, the aggregate), and after the slots the list of slots first met, u32 each. It stops at
     * the first key that is not a whole number or whose slot (key - least) is not below the slots (SPEC.md). */
    OP_VGROUP = 0x7D,  /* vgroup.f64 rA, rB, rC                              */

    /* memory asked for and not waited on. Every engine. It changes no register and no memory and
     * raises nothing, whatever its registers hold; one step. The engine asks the processor for the lines that
     * hold R[rC] bytes (4,096 at most) from the place (rA's offset field + R[rB]) on, when that place is in the
     * VM's own memory or its lent bytes, cut at their end, and does nothing otherwise: never a request for an
     * address outside them (SPEC.md). */
    OP_AHEAD  = 0x7E,  /* ahead rA, rB, rC                                   */
    /* scans over 4-byte signed elements, R[c] of them (16,383 at most; vi2f.i32 8,191); steps as the
     * 8-byte forms'. vmin.i32, vmax.i32: rA = the least or the greatest of (rB, rB+1)'s, sign-extended; of none,
     * INT64_MAX or INT64_MIN. vsel.i32: vsel.i64 over 4-byte elements (the bounds stay 64-bit). vi2f.i32 (float
     * engines): the R[c] doubles at (rA, rA+1) = the elements of (rB, rB+1), converted; the two byte ranges
     * overlapping traps verb-alias. */
    OP_VMIN32 = 0x7F,  /* vmin.i32 rA, rB, rC                                */
    OP_VMAX32 = 0x80,  /* vmax.i32 rA, rB, rC                                */
    OP_VSEL32 = 0x81,  /* vsel.i32 rA, rB, rC                                */
    OP_VI2F32 = 0x82,  /* vi2f.i32 rA, rB, rC                                */
    /* vdot2n.f32x16: for each of R[c+3] rows of R[c+2] binary32 at (rB, rB+1), the two
     * sums vdot2.f32x16 gives for the row and the R[c+2] binary32 at (rC, rC+1), written as 16 bytes a row at
     * (rA, rA+1). No register is written. Steps by element: 1 + ceil(rows x elements / 8). */
    OP_VDOT2N = 0x83,  /* vdot2n.f32x16 rA, rB, rC                           */

    /* loader-only: the sentinel appended after the last instruction so that
     * falling off the end needs no per-instruction pc check. The
     * validator REJECTS this opcode, so only the loader can place it. */
    OP_SENTINEL = 0xFF
};

/* operand forms — one table serves validator, assembler and disassembler */
enum {
    F_BAD = 0,   /* opcode not assigned                                  */
    F_NONE,      /* no operands                                          */
    F_RRR,       /* a, b, c                                              */
    F_RR,        /* a, b                                                 */
    F_R,         /* a                                                    */
    F_RI,        /* a, imm18 (signed)                                    */
    F_RRI,       /* a, b, imm12 (signed)                                 */
    F_MEM,       /* a, b, imm12 (UNSIGNED) — memory offset, never negative*/
    F_TARGET,    /* imm18 signed, relative to this word; proved in the code */
    F_RTARGET,   /* a, imm18 signed, relative; proved in the code        */
    F_CONST,     /* a, imm18 = constant index; proved < n_consts         */
    F_IMM,       /* imm18, unsigned payload                              */
    F_DATA       /* a, imm18 = data item index; proved < n_items (Ph 26) */
};

typedef struct { const char *name; uint8_t form; } TrineOpInfo;

#ifdef TRINE_JIT_PROFILE
/* Never shipped; one process-wide record, summed over every call into the VM. */
typedef struct {
    uint64_t entries;       /* calls into the JIT (jit_go)                                        */
    uint64_t empty;         /* of those, ones that retired nothing (no region there, or a bail)   */
    uint64_t native;        /* steps retired in compiled code                                     */
    uint64_t interp[256];   /* steps retired by the interpreter, by opcode                        */
    uint64_t exit_op[256];  /* compiled code handing back, by the opcode it hands back at         */
} TrineJitProfile;
extern TrineJitProfile trine_jit_prof;
#endif
extern const TrineOpInfo trine_ops[256];

/* Mask of encoding bits each form actually uses. Bits outside it are proved
 * zero at load, so spare encoding space stays spare. */
uint32_t trine_form_mask(uint8_t form);

/* ---- references -------------------------------------------------------- */
#define TR_OFF(r) ((uint32_t)((r) & 0xFFFFFFFFu))
#define TR_LEN(r) ((uint32_t)(((uint64_t)(r) >> 32) & 0xFFFFu))
#define TR_GEN(r) ((uint32_t)(((uint64_t)(r) >> 48) & 0xFFFFu))
#define TR_MAKE(off, len, gen) ((int64_t)( (uint64_t)(uint32_t)(off)        \
                              | ((uint64_t)((len) & 0xFFFFu) << 32)         \
                              | ((uint64_t)((gen) & 0xFFFFu) << 48) ))

#define TRINE_HDR_SZ      8u
#define TRINE_POOL_GRAN   16u           /* pool size-class granule          */

/* Loads there succeed inside the lent bytes; a store, a `free` or a verb destination there traps `readonly`;
 * anywhere else, or with nothing lent, the range traps `span`. A VM's own memory stays below 2^31. */
#define TRINE_BORROWED_BASE 0x80000000u
_Static_assert(TRINE_MAX_MEM <= TRINE_BORROWED_BASE,
               "a VM's own memory must stay below the borrowed range");

/* object header, one 64-bit load at payload−8:
 *   bits  0..15  gen     (pool: per-object counter; arena: the epoch)
 *   bits 16..31  epoch   (pool: always TRINE_POOL_EPOCH; arena: epoch at
 *                         allocation, never 0)
 *   bits 32..47  size    (payload bytes requested)
 *   bit  48      disc    (0 = pool, 1 = arena)
 *   bits 49..63  reserved
 * The two-entry epoch array indexed by `disc` makes the epoch check
 * branchless: epoch[POOL] is permanently TRINE_POOL_EPOCH, so pool objects
 * satisfy it without a test on discipline. */
#define TRINE_POOL_EPOCH 1u
#define TH_GEN(h)   ((uint32_t)((h) & 0xFFFFu))
#define TH_EPOCH(h) ((uint32_t)(((h) >> 16) & 0xFFFFu))
#define TH_SIZE(h)  ((uint32_t)(((h) >> 32) & 0xFFFFu))
#define TH_DISC(h)  ((unsigned)(((h) >> 48) & 1u))
#define TH_MAKE(gen, epoch, size, disc) ( (uint64_t)((gen) & 0xFFFFu)        \
    | ((uint64_t)((epoch) & 0xFFFFu) << 16)                                  \
    | ((uint64_t)((size)  & 0xFFFFu) << 32)                                  \
    | ((uint64_t)((disc)  & 1u)      << 48) )
/* a data item, placed at load and never freed. A pool object with
 * this bit set: `free` refuses it, and the deref never looks at it. */
#define TH_STATIC   ((uint64_t)1u << 49)

#define TRINE_DISC_POOL  0u
#define TRINE_DISC_ARENA 1u

/* Pool size classes: TRINE_MAX_OBJ / 16 + 1, checked below. */
#define TRINE_NCLASS 4096u

typedef struct {
    uint8_t *mem;
    uint32_t n_mem;
    uint64_t limit;          /* n_mem - HDR_SZ, precomputed for the check   */
    uint32_t arena_cur;      /* grows up from 0                             */
    uint32_t pool_cur;       /* grows down from n_mem                       */
    /* INITIALISATION WATERMARK. The region is calloc'd, so bytes at or above
     * `arena_hi` have never been written by anyone and are still zero. Only
     * memory BELOW it can be dirty — which is exactly the memory a `reset`
     * hands back. An allocation therefore zeroes only its dirty part, so a
     * program that never resets pays one compare and no memset at all. */
    uint32_t arena_hi;       /* high-water mark across ALL epochs            */
    uint32_t epoch[2];       /* [POOL] is permanently TRINE_POOL_EPOCH;
                              * [ARENA] bumps and skips 0                   */
    uint64_t resets;         /* every reset since creation         */
    /* each class's free blocks form a RING, kept by its newest
     * block: the tail's link names the oldest, which is reused first. 0 =
     * empty (offset 0 is never an object, since every payload needs a header
     * before it). A ring needs no second array of heads. */
    uint32_t free_tail[TRINE_NCLASS];
    struct TrineSave *save;  /* NULL until the first `save` */
    int64_t  *dref;          /* references to the data items     */
    uint32_t  n_dref;
    /* the bytes the host lends, read-only, at offsets 2^31 + [0, n).
     * lent_end is n - 7 (an access passes when (off - 2^31 - 8) + len is below
     * it), 0 when nothing is lent, so nothing passes then. */
    const uint8_t *lent;
    uint64_t  lent_end;
    /* lent_end for a writable lend (trine_vm_lend_rw), 0 for a
     * read-only one: a write into the lent bytes passes only below it. */
    uint64_t  lent_wend;
} TrineMem;

/* is [off - 8, off + len) inside the lent bytes? One compare, as the
 * VM's own region check: off - (2^31 + 8) in 32 bits, then + len in 64. An
 * offset below 2^31 + 8 wraps to at least 2^31 - 8, past any lend, because a
 * lend is at most TRINE_LEND_MAX = 2^31 - 65,536 bytes. Asked only where the
 * VM's own region check has failed, so a program that never borrows never
 * reaches it. */
static inline int trine_lent_ok(const TrineMem *m, uint32_t off, uint32_t len)
{
    uint64_t v = (uint64_t)(uint32_t)(off - (TRINE_BORROWED_BASE + 8u)) + len;
#ifdef TRINE_LEND_CTL_PASTEND   /* CONTROL ONLY: the range one byte too wide; test_lend must fail */
    return v <= m->lent_end && m->lent_end;
#else
    return v < m->lent_end;
#endif
}

struct TrineImage {
    uint32_t *code;      /* n_code + 1 words; code[n_code] is the sentinel */
    uint32_t  n_code;
    int64_t  *consts;
    uint32_t  n_consts;
    uint8_t  *data;      /* the data items, back to back         */
    uint32_t  n_data;    /* bytes                                          */
    uint32_t *isize;     /* n_items sizes, each 1..65534, summing to n_data */
    uint32_t  n_items;
    uint32_t *funcs;     /* function table: code word indices, < n_code    */
    uint32_t  n_funcs;
    uint32_t  entry;
    uint32_t  n_mem;     /* guest memory the image requires                */
    /* the EXPORTS section, if any. Names are NUL-terminated in
     * ex_names, at ex_off[i]; ex_pc[i] is each one's word. */
    uint32_t  n_exports;
    uint32_t *ex_pc;
    uint32_t *ex_off;
    char     *ex_names;
};

struct TrineVM {
    int64_t  R[TRINE_NREG];
    uint32_t pc;
    uint32_t csp;
    uint32_t depth;          /* frames the call stack holds    */
    uint32_t *cstack;        /* cstack0, or an allocation past 1,024      */
    uint32_t cstack0[TRINE_CALL_DEPTH];
    uint64_t steps;
    int      trap;
    int64_t  trap_arg;
    uint32_t trap_pc;
    TrineMem mem;
    TrinePool *pool;         /* borrowed; the caller owns its lifetime     */
    const TrineJit *jit;     /* borrowed; NULL disables native entry       */
    const TrineImage *img;   /* borrowed; bound at creation      */
    uint64_t native;         /* steps compiled code retired, for
                              * tests that must see the JIT ran           */
};

/* Releases every arena object: the guest's `reset`. */
void trine_reset(TrineMem *m);
/* The image loader into caller storage, for the engine's own tests. */
int  trine_image_load_into(TrineImage *img, const uint8_t *bytes, size_t nbytes,
                           char *err, size_t errsz);
void trine_image_release(TrineImage *img);   /* frees the arrays, not img */

_Static_assert(TRINE_NCLASS == TRINE_MAX_OBJ / TRINE_POOL_GRAN + 1u,
               "trine.h's TRINE_NCLASS must match the pool's size classes");

/* Allocated on the first `save` a run executes, so a program that never saves pays nothing, and owned by
 * TrineMem because trine_mem_free is the one teardown every host already calls. Frames are LIFO, so the values
 * form one stack; range[k] says what frame k saved. The layout is read by generated code: jit_x64.h pins these
 * offsets. */
typedef struct TrineSave {
    uint32_t sp;                            /* +0  words in use             */
    uint32_t pad;                           /* +4                           */
    int64_t  val[TRINE_SAVE_WORDS];         /* +8                           */
    uint16_t range[];  /* +131080, depth + 1 of them: frame k: n << 8 | a; 0 = none */
} TrineSave;

int  trine_mem_init(TrineMem *m, uint32_t n_mem);
void trine_mem_free(TrineMem *m);
TrineSave *trine_save_new(uint32_t depth);

int trine_alloc_arena(TrineMem *m, uint32_t size, int64_t *out_ref);
int trine_alloc_pool (TrineMem *m, uint32_t size, int64_t *out_ref);
/* a pool object marked static, filled with `bytes`. */
int trine_vm_place_items(TrineVM *vm);      /* vm.c: the image's data items, once a memory */
int trine_alloc_static(TrineMem *m, const uint8_t *bytes, uint32_t size,
                       int64_t *out_ref);
int trine_free_ref   (TrineMem *m, int64_t ref);

/* The deref check. Returns 0 and sets *out, or a trap code.
 *
 * Four compares. The first bounds the access against REAL memory and is what
 * makes sandboxing hold against a forged reference — the span check alone uses
 * `len` from the reference, which a forger controls. Both fold their negative/
 * underflow cases into one unsigned compare each.
 *
 * SPEC §3.1 states the limitation. */
/* the rest of a deref whose own-memory region check failed: the lent bytes, read-only, else span. */
int trine_deref_lent(const TrineMem *m, int64_t ref, uint64_t imm, uint32_t width, uint8_t **out, int write);

static inline int trine_deref_rw(const TrineMem *m, int64_t ref, uint64_t imm,
                                 uint32_t width, uint8_t **out, int write)
{
    uint32_t off = TR_OFF(ref);
#ifndef TRINE_UNSAFE_BENCH
    uint32_t len = TR_LEN(ref);
    if ((uint64_t)(uint32_t)(off - TRINE_HDR_SZ) + len > m->limit)
        return trine_deref_lent(m, ref, imm, width, out, write);   /* also catches off < 8 */
    /* imm is <= 4095 by construction (t_u12 decodes it unsigned), so this
     * sum cannot wrap — which the earlier signed formulation did, silently
     * accepting a large negative offset. */
    if (imm + width > len)
        return TRAP_SPAN;
    uint64_t h;
    memcpy(&h, m->mem + off - TRINE_HDR_SZ, sizeof h);
    if (TH_GEN(h) != TR_GEN(ref)) return TRAP_GEN;
    if (TH_EPOCH(h) != m->epoch[TH_DISC(h)]) return TRAP_EPOCH;
#else
    /* Trine has no unchecked accessor by design, so without this the cost of safety could only be asserted. */
    (void)imm; (void)width; (void)write;
#endif
    *out = m->mem + off + imm;
    return 0;
}
/* A read, and a write: a write that reaches the lent bytes traps `readonly`. */
static inline int trine_deref(const TrineMem *m, int64_t ref, uint64_t imm,
                              uint32_t width, uint8_t **out)
{ return trine_deref_rw(m, ref, imm, width, out, 0); }
static inline int trine_deref_w(const TrineMem *m, int64_t ref, uint64_t imm,
                                uint32_t width, uint8_t **out)
{ return trine_deref_rw(m, ref, imm, width, out, 1); }

/* Bytes per element for a scan-family accumulator code, 0 if it names
 * something that is not a column width. */
static inline uint32_t trine_elem_bytes(uint16_t acc)
{
    switch (acc) {
    case TA_I8:  return 1;
    case TA_I16: return 2;
    case TA_I32: return 4;
    case TA_I64: return 8;
    default:     return 0;
    }
}

/* ---- Dispatch internals: work functions, probes, the verb entry -------- */
typedef void (*trine_work_fn)(void *ctx, uint32_t lo, uint32_t hi,
                              uint32_t worker);

/* Monotonic nanoseconds, shared so calibration times the real kernels. */
double trine_now_ns(void);
/* ONE timed pass of the SCAN kernel AS SELECTED on this machine (AVX2 or
 * scalar), so the threshold follows the kernel rather than an inherited ratio.
 * Returns nanoseconds for `rows` rows. Calibration interleaves it with the
 * other probes, so it deliberately does not loop internally. */
double trine_scan_probe_once(const void *buf, uint32_t rows);
double trine_gather_probe_once(void *ich, void *dch, uint32_t rows,
                               uint32_t shift, uint32_t mask);
double trine_fuse_probe_once(void *chunks, uint32_t rows);
double trine_fscan_probe_once(void *chunks, uint32_t rows);
double trine_group_probe_once(void *chunks, int64_t *acc, uint32_t rows,
                              uint32_t ngroups);
void trine_dispatch(TrinePool *p, uint16_t kind, uint32_t quantity,
                    trine_work_fn fn, void *ctx, uint32_t items);
/* the dot products' reference, n binary32 at x and at y in op's order; out[0] = x.y and
 * out[1] = x.x, each the binary32 widened (a NaN canonical). The interpreter's; float engine only. */
void trine_vdot(uint8_t op, const uint8_t *x, const uint8_t *y, uint64_t n, uint64_t out[2]);
/* the CPU has AVX2 and FMA and the build may use them: the JIT emits vdot's f32x16 forms. */
int trine_fma_available(void);

/* the learner (learn.c). dispatch.c asks which candidate to run and
 * reports how long the call took; learn.c knows nothing of threads. The
 * candidates are worker counts, ascending, the first always 1. */
int trine_pool_run_each(TrinePool *p, trine_work_fn fn, void *ctx);
#define TRINE_LN_MAXC 6
typedef struct TrineLearn TrineLearn;
TrineLearn *trine_learn_new(const uint32_t *cand, int ncand);
void        trine_learn_free(TrineLearn *L);
int         trine_learn_choose(TrineLearn *L, uint16_t kind, uint32_t quantity);
void        trine_learn_record(TrineLearn *L, uint16_t kind, uint32_t quantity,
                               int ci, double ns);
size_t      trine_learn_save(const TrineLearn *L, uint32_t nthreads,
                             uint32_t cpus, void *buf, size_t cap);
int         trine_learn_load(TrineLearn *L, uint32_t nthreads, uint32_t cpus,
                             const void *buf, size_t n);
void        trine_learn_report(const TrineLearn *L, FILE *out);

/* Returns 0 or a trap code. Operand references go through trine_deref like
 * any other access — a verb is not a bypass. */
int trine_vop(TrineMem *m, TrinePool *pool, int64_t desc_ref);

/* ---- JIT internals ------------------------------------------------------ */
/* The compiled memory templates run the SAME four compares as trine_deref, so
 * they need the region base, the limit and the epoch pair — but reaching into
 * TrineMem from generated code would hard-code that struct's layout into the
 * encoder. A small flat record, rebuilt per run, keeps the coupling to five
 * documented offsets instead of a whole struct definition. */
typedef struct {
    uint8_t *mem;        /* +0  */
    uint64_t limit;      /* +8  */
    uint32_t epoch[2];   /* +16 */
    uint32_t trap;       /* +24 */
    uint32_t arg;
    uint32_t *csp;            /* +32 &vm->csp                               */
    uint32_t *cstack;         /* +40 vm->cstack                             */
    const uint32_t *entry;    /* +48 guest pc -> native offset + 1, 0 = none */
    const uint8_t  *code;     /* +56 the JIT's code base                    */
    TrineSave      *save;
    const int64_t  *dref;
    uint64_t        stop;
    uint64_t        lent_end;
    int64_t         lent_delta;
    uint64_t        lent_wend;
    uint32_t       *arena;
    uint32_t        depth;
} TrineJitCtx;

uint32_t  trine_jit_enter(const TrineJit *j, uint32_t pc, int64_t *regs,
                          uint64_t *steps, TrineJitCtx *ctx);
void      trine_jit_stats(const TrineJit *j, uint32_t *regions, size_t *bytes);
/* guest pc -> native offset + 1, or 0. NULL if there is no JIT. */
const uint32_t *trine_jit_entry_table(const TrineJit *j);
/* the image holds a `save`, so compiled code wants the save area before its first entry. */
int trine_jit_has_save(const TrineJit *j);
int trine_jit_serves(const TrineJit *j, const TrineImage *img);     /* built from this image, or NULL */
uint8_t *trine_jit_dbg_code(TrineJit *j);
/* trine_jit_build with the first buffer's size given (0: the build's own guess); for tests */
TrineJit *trine_jit_build_sized(const TrineImage *img, size_t first);
size_t trine_jit_dbg_cap(const TrineJit *j);        /* the code buffer's size, a multiple of a page */
TrineJit *trine_jit_build_ceil(const TrineImage *img, size_t ceil);
uint32_t trine_jit_dbg_emitted(const TrineJit *j);
int trine_jit_dbg_bails(const TrineJit *j);
/* the last paged region's start and its five later parts' starts (the budget exits, the checks'
 * blocks, the rets' halves, the epilogue, the stubs), or its twin's; all 0 when no region is paged. For
 * tests/test_place.c. */
const size_t *trine_jit_dbg_place(const TrineJit *j, int twin);
/* the code compiled code sets in ctx->trap for a halt (and a top-level ret): no trap's number. */
#define TRINE_JIT_HALT 0xFFFFu

#endif /* TRINE_INT_H */

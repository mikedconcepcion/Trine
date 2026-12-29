/* The opcode table — one source of truth for the validator, the assembler and
 * the disassembler. Three consumers reading one table is what keeps a mnemonic
 * from meaning different things in different tools. */
#include "trine_int.h"

#define OPS(o, n, f) [o] = { n, f }

const TrineOpInfo trine_ops[256] = {
    /* control */
    OPS(OP_HALT, "halt", F_NONE),
    OPS(OP_TRAP, "trap", F_IMM),
    OPS(OP_JMP,  "jmp",  F_TARGET),
    OPS(OP_JZ,   "jz",   F_RTARGET),
    OPS(OP_JNZ,  "jnz",  F_RTARGET),
    OPS(OP_CALL, "call", F_TARGET),
    OPS(OP_RET,  "ret",  F_NONE),
    OPS(OP_HOST, "host", F_IMM),

    /* move / constants */
    OPS(OP_MOV,  "mov",  F_RR),
    OPS(OP_LI,   "li",   F_RI),
    OPS(OP_LDC,  "ldc",  F_CONST),

    /* integer ALU */
    OPS(OP_ADD,  "add",  F_RRR),
    OPS(OP_SUB,  "sub",  F_RRR),
    OPS(OP_MUL,  "mul",  F_RRR),
    OPS(OP_DIV,  "div",  F_RRR),
    OPS(OP_MOD,  "mod",  F_RRR),
    OPS(OP_NEG,  "neg",  F_RR),
    OPS(OP_AND,  "and",  F_RRR),
    OPS(OP_OR,   "or",   F_RRR),
    OPS(OP_XOR,  "xor",  F_RRR),
    OPS(OP_NOT,  "not",  F_RR),
    OPS(OP_SHL,  "shl",  F_RRR),
    OPS(OP_SHR,  "shr",  F_RRR),
    OPS(OP_SAR,  "sar",  F_RRR),
    OPS(OP_ADDI, "addi", F_RRI),

    /* comparisons */
    OPS(OP_EQ,   "eq",   F_RRR),
    OPS(OP_NE,   "ne",   F_RRR),
    OPS(OP_LT,   "lt",   F_RRR),
    OPS(OP_LE,   "le",   F_RRR),
    OPS(OP_GT,   "gt",   F_RRR),
    OPS(OP_GE,   "ge",   F_RRR),

    OPS(OP_LD8,  "ld.8",  F_MEM),
    OPS(OP_LD16, "ld.16", F_MEM),
    OPS(OP_LD32, "ld.32", F_MEM),
    OPS(OP_LD64, "ld.64", F_MEM),
    OPS(OP_ST8,  "st.8",  F_MEM),
    OPS(OP_ST16, "st.16", F_MEM),
    OPS(OP_ST32, "st.32", F_MEM),
    OPS(OP_ST64, "st.64", F_MEM),
    OPS(OP_SLICE, "slice", F_RRR),
    OPS(OP_COPY,  "copy",  F_RRR),
    OPS(OP_RLEN,  "rlen",  F_RR),
    OPS(OP_ALLOCA, "alloc.arena", F_RR),
    OPS(OP_ALLOCP, "alloc.pool",  F_RR),
    OPS(OP_FREE,   "free",  F_R),
    OPS(OP_RESET,  "reset", F_NONE),

    OPS(OP_LDX, "ldx.64", F_RRR),
    OPS(OP_STX, "stx.64", F_RRR),
    OPS(OP_VOP, "vop",    F_R),

    OPS(OP_LDX8,  "ldx.8",  F_RRR),
    OPS(OP_LDX16, "ldx.16", F_RRR),
    OPS(OP_LDX32, "ldx.32", F_RRR),
    OPS(OP_STX8,  "stx.8",  F_RRR),
    OPS(OP_STX16, "stx.16", F_RRR),
    OPS(OP_STX32, "stx.32", F_RRR),

    OPS(OP_SAVE,  "save",   F_RR),

    OPS(OP_TAIL,  "tail",   F_TARGET),
    OPS(OP_LTU,   "ltu",    F_RRR),
    OPS(OP_LEU,   "leu",    F_RRR),

    OPS(OP_LDD,   "ldd",    F_DATA),
    OPS(OP_CALLX, "callx",  F_R),
    OPS(OP_TAILX, "tailx",  F_R),

    /* Floating point. The TABLE entries exist in every build -- three
     * consumers read this one table, and an opcode that vanished from it
     * would make the loader say "unassigned opcode 60" where the truth is
     * "this engine was built without floats". The DISPATCH is what is
     * conditional; see interp.c and image.c. */
    OPS(OP_FADD, "fadd", F_RRR),
    OPS(OP_FSUB, "fsub", F_RRR),
    OPS(OP_FMUL, "fmul", F_RRR),
    OPS(OP_FDIV, "fdiv", F_RRR),
    OPS(OP_FNEG, "fneg", F_RR),
    OPS(OP_I2F,  "i2f",  F_RR),
    OPS(OP_F2I,  "f2i",  F_RR),
    OPS(OP_FLT,  "flt",  F_RRR),
    OPS(OP_FLE,  "fle",  F_RRR),
    OPS(OP_FEQ,  "feq",  F_RRR),
    OPS(OP_FSQRT, "fsqrt", F_RR),
    OPS(OP_S2F,  "s2f",  F_RR),
    OPS(OP_F2S,  "f2s",  F_RR),

    /* span reductions (every engine: the .f64 forms only compare bits) */
    OPS(OP_VSUM64, "vsum.i64", F_RRR),
    OPS(OP_VMIN64, "vmin.i64", F_RRR),
    OPS(OP_VMAX64, "vmax.i64", F_RRR),
    OPS(OP_VMINF,  "vmin.f64", F_RRR),
    OPS(OP_VMAXF,  "vmax.f64", F_RRR),

    /* dot products (float engines; the loader refuses them elsewhere) */
    OPS(OP_VDOT,   "vdot.f32",     F_RRR),
    OPS(OP_VDOTX,  "vdot.f32x16",  F_RRR),
    OPS(OP_VDOT2,  "vdot2.f32",    F_RRR),
    OPS(OP_VDOT2X, "vdot2.f32x16", F_RRR),
    /* the elements that pass (every engine) */
    OPS(OP_VSEL64, "vsel.i64", F_RRR),
    OPS(OP_VSELF,  "vsel.f64", F_RRR),
    /* elementwise (every engine) */
    OPS(OP_VMAP64, "vmap.i64", F_RRR),
    OPS(OP_VZIP64, "vzip.i64", F_RRR),
    /* a table counted and accumulated by key (float engines; the loader refuses it elsewhere) */
    OPS(OP_VGROUP, "vgroup.f64", F_RRR),
    OPS(OP_AHEAD,  "ahead",  F_RRR),
    OPS(OP_VMIN32, "vmin.i32", F_RRR),
    OPS(OP_VMAX32, "vmax.i32", F_RRR),
    OPS(OP_VSEL32, "vsel.i32", F_RRR),
    OPS(OP_VI2F32, "vi2f.i32", F_RRR),
    OPS(OP_VDOT2N, "vdot2n.f32x16", F_RRR),

    /* OP_SENTINEL is deliberately absent: form F_BAD, so the validator rejects
     * any image containing it and only the loader can place one. */
};

/* Which encoding bits each form uses. Everything outside the mask is proved
 * zero at load, so spare bits stay spare. */
uint32_t trine_form_mask(uint8_t form)
{
    switch (form) {
    case F_NONE:    return 0x000000FFu;                  /* opcode only     */
    case F_R:       return 0x00003FFFu;                  /* + a             */
    case F_RR:      return 0x000FFFFFu;                  /* + b             */
    case F_RRR:     return 0x03FFFFFFu;                  /* + c ; f spare   */
    case F_RRI:
    case F_MEM:     return 0xFFFFFFFFu;                  /* a, b, imm12     */
    case F_RI:
    case F_RTARGET:
    case F_CONST:
    case F_DATA:    return 0xFFFFFFFFu;                  /* a + imm18       */
    case F_TARGET:
    case F_IMM:     return 0xFFFFC0FFu;                  /* imm18; a spare  */
    default:        return 0xFFFFFFFFu;
    }
}

static const char *const TRAP_NAMES[TRAP__COUNT] = {
    "none", "user", "div-by-zero", "div-overflow", "call-depth",
    "ret-empty", "pc-overrun", "step-budget", "bad-opcode",
    "span", "gen", "epoch", "alloc", "slice", "free", "verb",
    "verb-alias", "float-domain", "save", "func", "host", "interrupt",
    "readonly"
};

const char *trine_trap_name(int trap)
{
    if (trap < 0 || trap >= TRAP__COUNT) return "unknown";
    return TRAP_NAMES[trap];
}

/* Byte 0: bit 0 admitted, 1 reads A, 2 reads B, 3 reads C, 4 writes A, 5 the clobbers depend on A's slot, 6 on
 * B's. Byte 1: the clobbers, low nibble with no slot, high with that slot: bit 0 rcx, 1 rdx, 2 r8-r11
 * (RA_DEREF's rest). */
#define TRINE_JIT_RA71 1
#include "../../src/jit_plan.c"
#include <stdio.h>
static unsigned cl4(uint32_t c) { return (c >> 1 & 1u) | (c >> 2 & 1u) << 1 | ((c & 0xF00u) ? 4u : 0u); }
int main(void)
{
    printf(".data t_rop\n");
    for (unsigned op = 0; op < 256; op++) {
        uint32_t w = op | 1u << 8 | 2u << 14 | 3u << 20;
        int s0[TRINE_NREG], sa[TRINE_NREG], sb[TRINE_NREG];
        for (int r = 0; r < TRINE_NREG; r++) s0[r] = sa[r] = sb[r] = -1;
        sa[1] = 0; sb[2] = 0;
        unsigned rd[RA_NRD]; int nrd, wr, wr2; uint32_t c0, ca, cb;
        int ok = ra_op(w, s0, &c0, rd, &nrd, &wr, &wr2);
        unsigned b0 = 0, b1 = 0;
        if (ok) {
            ra_op(w, sa, &ca, rd, &nrd, &wr, &wr2);
            ra_op(w, sb, &cb, rd, &nrd, &wr, &wr2);
            ra_op(w, s0, &c0, rd, &nrd, &wr, &wr2);
            b0 = 1;
            for (int k = 0; k < nrd; k++) {
                if (rd[k] == 1) b0 |= 2; else if (rd[k] == 2) b0 |= 4; else if (rd[k] == 3) b0 |= 8;
                else { fprintf(stderr, "op %u reads r%u\n", op, rd[k]); return 1; }
            }
            if (wr == 1) b0 |= 16; else if (wr >= 0 || wr2 >= 0) { fprintf(stderr, "op %u writes %d %d\n", op, wr, wr2); return 1; }
            if ((c0 & ~(uint32_t)RA_DEREF) || (ca & ~(uint32_t)RA_DEREF) || (cb & ~(uint32_t)RA_DEREF)) { fprintf(stderr, "op %u clob %x\n", op, c0); return 1; }
            if (((c0 >> 8) & 15u) && ((c0 >> 8) & 15u) != 15u) { fprintf(stderr, "op %u partial r8-r11\n", op); return 1; }
            unsigned hi = cl4(c0);
            if (ca != c0) { b0 |= 32; hi = cl4(ca); }
            if (cb != c0) { b0 |= 64; hi = cl4(cb); }
            if (ca != c0 && cb != c0) { fprintf(stderr, "op %u both\n", op); return 1; }
            b1 = cl4(c0) | hi << 4;
        }
        printf("%s0x%02X, 0x%02X%s", op % 8 ? "" : ".byte ", b0, b1, op % 8 == 7 ? "\n" : ", ");
    }
    return 0;
}

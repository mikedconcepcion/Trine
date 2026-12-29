/* Byte 0: bit 0 admitted, 1-3 ra_fuse (A, B, C used as floats). Byte 1, the registers read: bit 0 A, 1 A+1, 2
 * B, 3 B+1, 4 C, 5 C+1, 6 C+2. Byte 2, written: bit 0 A, 1 A+1, 2 C. Byte 3, the clobbers, low nibble with no
 * slot, high with that slot: bit 0 rcx, 1 rdx, 2 r8-r11, 3 rbp and r12-r14 (RA_ALL's rest). */
#include "../../src/jit_plan.c"
#include <stdio.h>
static unsigned cl4(uint32_t c)
{
    unsigned v = (c >> 1 & 1u) | (c >> 2 & 1u) << 1;
    if (c & 0xF00u) { if ((c & 0xF00u) != 0xF00u) { fprintf(stderr, "partial r8-r11\n"); exit(1); } v |= 4u; }
    if (c & 0x7020u) { if ((c & 0x7020u) != 0x7020u) { fprintf(stderr, "partial all\n"); exit(1); } v |= 8u; }
    if (c & ~(uint32_t)0x7F26u) { fprintf(stderr, "other clob %x\n", c); exit(1); }
    return v;
}
int main(void)
{
    printf(".data t_rop\n");
    for (unsigned op = 0; op < 256; op++) {
        uint32_t w = op | 10u << 8 | 20u << 14 | 30u << 20;     /* A 10, B 20, C 30: A+1 11, ..., C+2 32 */
        int s0[TRINE_NREG], sa[TRINE_NREG], sb[TRINE_NREG];
        for (int r = 0; r < TRINE_NREG; r++) s0[r] = sa[r] = sb[r] = -1;
        sa[10] = 0; sb[20] = 0;
        unsigned rd[RA_NRD]; int nrd, wr, wr2; uint32_t c0, ca, cb;
        unsigned b0 = 0, b1 = 0, b2 = 0, b3 = 0;
        if (ra_op(w, s0, &c0, rd, &nrd, &wr, &wr2)) {
            ra_op(w, sa, &ca, rd, &nrd, &wr, &wr2);
            ra_op(w, sb, &cb, rd, &nrd, &wr, &wr2);
            ra_op(w, s0, &c0, rd, &nrd, &wr, &wr2);
            b0 = 1 | ra_fuse(w) << 1;     /* the float uses, bits 1-3 */
            for (int k = 0; k < nrd; k++) {
                switch (rd[k]) {
                case 10: b1 |= 1; break; case 11: b1 |= 2; break; case 20: b1 |= 4; break; case 21: b1 |= 8; break;
                case 30: b1 |= 16; break; case 31: b1 |= 32; break; case 32: b1 |= 64; break;
                default: fprintf(stderr, "op %u reads r%u\n", op, rd[k]); return 1;
                }
            }
            int ws[2] = { wr, wr2 };
            for (int k = 0; k < 2; k++) {
                if (ws[k] < 0) continue;
                if (ws[k] == 10) b2 |= 1; else if (ws[k] == 11) b2 |= 2; else if (ws[k] == 30) b2 |= 4;
                else { fprintf(stderr, "op %u writes %d\n", op, ws[k]); return 1; }
            }
            unsigned hi = cl4(c0);
            if (ca != c0) { b0 |= 32; hi = cl4(ca); }
            if (cb != c0) { b0 |= 64; hi = cl4(cb); }
            if (ca != c0 && cb != c0) { fprintf(stderr, "op %u both\n", op); return 1; }
            b3 = cl4(c0) | hi << 4;
        }
        printf("%s0x%02X, 0x%02X, 0x%02X, 0x%02X%s", op % 4 ? "" : ".byte ", b0, b1, b2, b3, op % 4 == 3 ? "\n" : ", ");
    }
    return 0;
}

/* the dot-product instructions' reference loops. The interpreter runs these, and every compiled
 * vdot is held to them.
 *
 * Two orders, DOT32's byte for byte:
 *   S32     s = +0; then s = rnd(s + rnd(x[i] * y[i])) for i = 0..n-1. Nothing fused.
 *   S32X16  over each full block of 16: lanes l = 0..7, A[l] = fma(x[j+l], y[j+l], A[l]) and
 *           B[l] = fma(x[j+8+l], y[j+8+l], B[l]), from +0, one rounding each; then T[l] = A[l] + B[l];
 *           s = T[0] + T[1] + ... + T[7], left to right; then the rest as S32, from s.
 * The paired forms run the same order on x with itself beside it (four accumulators in S32X16).
 *
 * The fused multiply-add here is always the exact emulation, on every machine: the binary64 product of two
 * binary32 is exact (48 bits), the binary64 sum is rounded to ODD (its error is exact by TwoSum, so the odd
 * neighbour is known), and rounding that to binary32 is correct, since 53 >= 24 + 2 (Boldo and Melquiond).
 * A plain loop: the reference, not the fast path (the JIT's is). */
#include "trine_int.h"

#include <string.h>

static float f32_at(const uint8_t *p, uint64_t i)
{
    float f;
    memcpy(&f, p + 4 * i, 4);
    return f;
}

static float fma32(float a, float b, float c)
{
    double p = (double)a * (double)b;
    double s = p + (double)c;
#ifdef TRINE_VDOT_CTL_EMU
    return (float)s;          /* CONTROL ONLY: rounded twice. Must FAIL test_vdot's crafted cases. */
#else
    if (s - s == 0.0) {                         /* finite: inf and NaN need nothing */
        double bb = s - p;
        double err = (p - (s - bb)) + ((double)c - bb);
        if (err != 0.0) {
            uint64_t u;
            memcpy(&u, &s, 8);
            if ((u & 1u) == 0) {
                /* toward the exact value: away from zero when err has s's sign */
                if ((err > 0.0) == (s > 0.0)) u++; else u--;
                memcpy(&s, &u, 8);
            }
        }
    }
    return (float)s;
#endif
}

/* The binary32 widened to binary64, exactly; a NaN the canonical one (interp.c's F_CANON_NAN). */
static uint64_t wide(float f)
{
    double d = (double)f;
    uint64_t u = 0x7FF8000000000000ull;
    if (d == d) memcpy(&u, &d, 8);
    return u;
}

void trine_vdot(uint8_t op, const uint8_t *x, const uint8_t *y, uint64_t n, uint64_t out[2])
{
    float s = 0.0f, r = 0.0f;
    uint64_t j = 0;
    if (op == OP_VDOTX || op == OP_VDOT2X) {
        float A[8], B[8], C[8], D[8];
        for (int l = 0; l < 8; l++) A[l] = B[l] = C[l] = D[l] = 0.0f;
        for (; j + 16 <= n; j += 16)
            for (int l = 0; l < 8; l++) {
                float x0 = f32_at(x, j + (uint64_t)l), x1 = f32_at(x, j + 8 + (uint64_t)l);
                A[l] = fma32(x0, f32_at(y, j + (uint64_t)l), A[l]);
                B[l] = fma32(x1, f32_at(y, j + 8 + (uint64_t)l), B[l]);
                C[l] = fma32(x0, x0, C[l]);
                D[l] = fma32(x1, x1, D[l]);
            }
        float T[8], U[8];
        for (int l = 0; l < 8; l++) { T[l] = A[l] + B[l]; U[l] = C[l] + D[l]; }
        s = T[0];
        r = U[0];
        for (int l = 1; l < 8; l++) { s = s + T[l]; r = r + U[l]; }
    }
    for (; j < n; j++) {
        float a = f32_at(x, j);
        float p = a * f32_at(y, j);
        s = s + p;
        float q = a * a;
        r = r + q;
    }
    out[0] = wide(s);
    out[1] = wide(r);
}

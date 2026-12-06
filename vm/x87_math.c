/*
 * Clean-room IEEE-754 compliant x87 FPU math helpers for lb3-clean.
 */
#include "recomp_abi.h"

#include <limits.h>
#include <math.h>

void vm_fpu_init(X86Ctx *ctx) {
    for (int i = 0; i < 8; i++) {
        ctx->st[i] = 0.0;
    }
    ctx->fpu_cw = 0x037Fu;
    ctx->fpu_sw = 0u;
    ctx->fpu_top = 0u;
}

void vm_fpu_fxam(X86Ctx *ctx, double v) {
    uint16_t sw = (uint16_t)(ctx->fpu_sw & ~0x4700u);
    if (signbit(v)) {
        sw |= 0x0200u; /* C1 */
    }
    switch (fpclassify(v)) {
    case FP_NAN:
        sw |= 0x0100u; /* C0 */
        break;
    case FP_NORMAL:
        sw |= 0x0400u; /* C2 */
        break;
    case FP_INFINITE:
        sw |= 0x0500u; /* C2 | C0 */
        break;
    case FP_ZERO:
        sw |= 0x4000u; /* C3 */
        break;
    case FP_SUBNORMAL:
        sw |= 0x4400u; /* C3 | C2 */
        break;
    default:
        break;
    }
    ctx->fpu_sw = sw;
}

double vm_fpu_fprem(X86Ctx *ctx, double a, double b, bool ieee_rem) {
    double res = ieee_rem ? remainder(a, b) : fmod(a, b);
    uint16_t sw = (uint16_t)(ctx->fpu_sw & ~0x4700u); /* C2 = 0: complete reduction */
    if (isfinite(a) && isfinite(b) && b != 0.0) {
        double q = ieee_rem ? rint(a / b) : trunc(a / b);
        if (isfinite(q)) {
            int q3 = (int)fmod(fabs(q), 8.0);
            if (q3 & 1) {
                sw |= 0x0200u; /* C1 = Q0 */
            }
            if (q3 & 2) {
                sw |= 0x4000u; /* C3 = Q1 */
            }
            if (q3 & 4) {
                sw |= 0x0100u; /* C0 = Q2 */
            }
        }
    }
    ctx->fpu_sw = sw;
    return res;
}

double vm_fpu_f2xm1(double x) {
    return expm1(x * 0.69314718055994530941723212145818);
}

double vm_fpu_fyl2x(double y, double x) {
    return y * log2(x);
}

double vm_fpu_fscale(double st0, double st1) {
    if (isnan(st0) || isnan(st1)) {
        return st0 + st1;
    }
    if (isinf(st1)) {
        if (st1 > 0.0) {
            if (st0 == 0.0) {
                return (double)NAN;
            }
            return copysign(INFINITY, st0);
        } else {
            if (isinf(st0)) {
                return (double)NAN;
            }
            return copysign(0.0, st0);
        }
    }
    if (st0 == 0.0 || isinf(st0)) {
        return st0;
    }
    double n = trunc(st1);
    if (n > 2048.0) {
        n = 2048.0;
    } else if (n < -2048.0) {
        n = -2048.0;
    }
    return ldexp(st0, (int)n);
}

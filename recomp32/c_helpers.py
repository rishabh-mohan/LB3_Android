"""
Clean-room C11 inline helper header generator for lb3-clean static x86-32 recompilation.

Defines RECOMP_HELPERS_H and write_recomp_helpers_h(path) to emit generated/recomp_helpers.h.
"""

from pathlib import Path
from typing import Union

RECOMP_HELPERS_H: str = r"""/*
 * Auto-generated clean-room C11 inline helpers for x86-32 static recompilation.
 * Strict-aliasing-safe, UB-free across ARM64 (Android NDK clang) and host C11 compilers.
 */
#pragma once
#include "recomp_abi.h"
#include <math.h>
#include <limits.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Bitcasts (strict-aliasing-safe via memcpy)
 * ============================================================================ */

static inline float vm_u32_to_f32(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline uint32_t vm_f32_to_u32(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static inline double vm_u64_to_f64(uint64_t u) {
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

static inline uint64_t vm_f64_to_u64(double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    return u;
}

/* ============================================================================
 * 2. EFLAGS pack / unpack
 * ============================================================================ */

static inline uint32_t vm_eflags_pack(const X86Ctx *ctx) {
    return 0x00000202u /* bit 1 reserved=1, bit 9 IF=1 */
         | ((uint32_t)(ctx->cf != 0u) << 0)
         | ((uint32_t)(ctx->pf != 0u) << 2)
         | ((uint32_t)(ctx->af != 0u) << 4)
         | ((uint32_t)(ctx->zf != 0u) << 6)
         | ((uint32_t)(ctx->sf != 0u) << 7)
         | ((uint32_t)(ctx->df != 0u) << 10)
         | ((uint32_t)(ctx->of != 0u) << 11);
}

static inline void vm_eflags_unpack(X86Ctx *ctx, uint32_t f) {
    ctx->cf = (uint8_t)((f >> 0) & 1u);
    ctx->pf = (uint8_t)((f >> 2) & 1u);
    ctx->af = (uint8_t)((f >> 4) & 1u);
    ctx->zf = (uint8_t)((f >> 6) & 1u);
    ctx->sf = (uint8_t)((f >> 7) & 1u);
    ctx->df = (uint8_t)((f >> 10) & 1u);
    ctx->of = (uint8_t)((f >> 11) & 1u);
}

/* ============================================================================
 * 3. Rotates (ROL / ROR / RCL / RCR) & Double Shifts (SHLD / SHRD)
 * ============================================================================ */

static inline uint8_t vm_rol8(X86Ctx *ctx, uint8_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return v;
    uint32_t k = cnt & 7u;
    uint8_t res = (k == 0u)
        ? v
        : (uint8_t)(((uint32_t)v << k) | ((uint32_t)v >> (8u - k)));
    if (set_flags) {
        uint8_t cf = (uint8_t)(res & 1u);
        ctx->cf = cf;
        ctx->of = (uint8_t)(((res >> 7) ^ cf) & 1u);
    }
    return res;
}

static inline uint16_t vm_rol16(X86Ctx *ctx, uint16_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return v;
    uint32_t k = cnt & 15u;
    uint16_t res = (k == 0u)
        ? v
        : (uint16_t)(((uint32_t)v << k) | ((uint32_t)v >> (16u - k)));
    if (set_flags) {
        uint8_t cf = (uint8_t)(res & 1u);
        ctx->cf = cf;
        ctx->of = (uint8_t)(((res >> 15) ^ cf) & 1u);
    }
    return res;
}

static inline uint32_t vm_rol32(X86Ctx *ctx, uint32_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return v;
    uint32_t res = (v << cnt) | (v >> (32u - cnt));
    if (set_flags) {
        uint8_t cf = (uint8_t)(res & 1u);
        ctx->cf = cf;
        ctx->of = (uint8_t)(((res >> 31) ^ cf) & 1u);
    }
    return res;
}

static inline uint8_t vm_ror8(X86Ctx *ctx, uint8_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return v;
    uint32_t k = cnt & 7u;
    uint8_t res = (k == 0u)
        ? v
        : (uint8_t)(((uint32_t)v >> k) | ((uint32_t)v << (8u - k)));
    if (set_flags) {
        ctx->cf = (uint8_t)((res >> 7) & 1u);
        ctx->of = (uint8_t)(((res >> 7) ^ (res >> 6)) & 1u);
    }
    return res;
}

static inline uint16_t vm_ror16(X86Ctx *ctx, uint16_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return v;
    uint32_t k = cnt & 15u;
    uint16_t res = (k == 0u)
        ? v
        : (uint16_t)(((uint32_t)v >> k) | ((uint32_t)v << (16u - k)));
    if (set_flags) {
        ctx->cf = (uint8_t)((res >> 15) & 1u);
        ctx->of = (uint8_t)(((res >> 15) ^ (res >> 14)) & 1u);
    }
    return res;
}

static inline uint32_t vm_ror32(X86Ctx *ctx, uint32_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return v;
    uint32_t res = (v >> cnt) | (v << (32u - cnt));
    if (set_flags) {
        ctx->cf = (uint8_t)((res >> 31) & 1u);
        ctx->of = (uint8_t)(((res >> 31) ^ (res >> 30)) & 1u);
    }
    return res;
}

static inline uint8_t vm_rcl8(X86Ctx *ctx, uint8_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u) % 9u;
    if (cnt == 0u) return v;
    uint32_t val = v;
    uint32_t cf = ctx->cf & 1u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t next_cf = (val >> 7) & 1u;
        val = ((val << 1) | cf) & 0xFFu;
        cf = next_cf;
    }
    if (set_flags) {
        ctx->cf = (uint8_t)cf;
        ctx->of = (uint8_t)(((val >> 7) ^ cf) & 1u);
    }
    return (uint8_t)val;
}

static inline uint16_t vm_rcl16(X86Ctx *ctx, uint16_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u) % 17u;
    if (cnt == 0u) return v;
    uint32_t val = v;
    uint32_t cf = ctx->cf & 1u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t next_cf = (val >> 15) & 1u;
        val = ((val << 1) | cf) & 0xFFFFu;
        cf = next_cf;
    }
    if (set_flags) {
        ctx->cf = (uint8_t)cf;
        ctx->of = (uint8_t)(((val >> 15) ^ cf) & 1u);
    }
    return (uint16_t)val;
}

static inline uint32_t vm_rcl32(X86Ctx *ctx, uint32_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return v;
    uint32_t val = v;
    uint32_t cf = ctx->cf & 1u;
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t next_cf = (val >> 31) & 1u;
        val = (val << 1) | cf;
        cf = next_cf;
    }
    if (set_flags) {
        ctx->cf = (uint8_t)cf;
        ctx->of = (uint8_t)(((val >> 31) ^ cf) & 1u);
    }
    return val;
}

static inline uint8_t vm_rcr8(X86Ctx *ctx, uint8_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u) % 9u;
    if (cnt == 0u) return v;
    uint32_t val = v;
    uint32_t cf = ctx->cf & 1u;
    uint8_t of = (uint8_t)(((val >> 7) ^ cf) & 1u);
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t next_cf = val & 1u;
        val = (val >> 1) | (cf << 7);
        cf = next_cf;
    }
    if (set_flags) {
        ctx->cf = (uint8_t)cf;
        ctx->of = of;
    }
    return (uint8_t)val;
}

static inline uint16_t vm_rcr16(X86Ctx *ctx, uint16_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u) % 17u;
    if (cnt == 0u) return v;
    uint32_t val = v;
    uint32_t cf = ctx->cf & 1u;
    uint8_t of = (uint8_t)(((val >> 15) ^ cf) & 1u);
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t next_cf = val & 1u;
        val = (val >> 1) | (cf << 15);
        cf = next_cf;
    }
    if (set_flags) {
        ctx->cf = (uint8_t)cf;
        ctx->of = of;
    }
    return (uint16_t)val;
}

static inline uint32_t vm_rcr32(X86Ctx *ctx, uint32_t v, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return v;
    uint32_t val = v;
    uint32_t cf = ctx->cf & 1u;
    uint8_t of = (uint8_t)(((val >> 31) ^ cf) & 1u);
    for (uint32_t i = 0u; i < cnt; ++i) {
        uint32_t next_cf = val & 1u;
        val = (val >> 1) | (cf << 31);
        cf = next_cf;
    }
    if (set_flags) {
        ctx->cf = (uint8_t)cf;
        ctx->of = of;
    }
    return val;
}

static inline uint16_t vm_shld16(X86Ctx *ctx, uint16_t dst, uint16_t src, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return dst;
    uint64_t combined = ((uint64_t)dst << 32) | ((uint64_t)src << 16) | (uint64_t)dst;
    uint64_t shifted = combined << cnt;
    uint16_t res = (uint16_t)(shifted >> 32);
    if (set_flags) {
        ctx->cf = (uint8_t)((shifted >> 48) & 1u);
        ctx->of = (uint8_t)(((dst ^ res) >> 15) & 1u);
        ctx->zf = (uint8_t)(res == 0u);
        ctx->sf = (uint8_t)((res >> 15) & 1u);
        ctx->pf = vm_parity8((uint8_t)res);
    }
    return res;
}

static inline uint32_t vm_shld32(X86Ctx *ctx, uint32_t dst, uint32_t src, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return dst;
    uint64_t combined = ((uint64_t)dst << 32) | (uint64_t)src;
    uint32_t res = (uint32_t)((combined << cnt) >> 32);
    if (set_flags) {
        ctx->cf = (uint8_t)((dst >> (32u - cnt)) & 1u);
        ctx->of = (uint8_t)(((dst ^ res) >> 31) & 1u);
        ctx->zf = (uint8_t)(res == 0u);
        ctx->sf = (uint8_t)((res >> 31) & 1u);
        ctx->pf = vm_parity8((uint8_t)res);
    }
    return res;
}

static inline uint16_t vm_shrd16(X86Ctx *ctx, uint16_t dst, uint16_t src, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return dst;
    uint64_t combined = ((uint64_t)dst << 32) | ((uint64_t)src << 16) | (uint64_t)dst;
    uint16_t res = (uint16_t)(combined >> cnt);
    if (set_flags) {
        ctx->cf = (uint8_t)((combined >> (cnt - 1u)) & 1u);
        ctx->of = (uint8_t)(((dst ^ res) >> 15) & 1u);
        ctx->zf = (uint8_t)(res == 0u);
        ctx->sf = (uint8_t)((res >> 15) & 1u);
        ctx->pf = vm_parity8((uint8_t)res);
    }
    return res;
}

static inline uint32_t vm_shrd32(X86Ctx *ctx, uint32_t dst, uint32_t src, uint8_t c, bool set_flags) {
    uint32_t cnt = (uint32_t)(c & 31u);
    if (cnt == 0u) return dst;
    uint64_t combined = ((uint64_t)src << 32) | (uint64_t)dst;
    uint32_t res = (uint32_t)(combined >> cnt);
    if (set_flags) {
        ctx->cf = (uint8_t)((dst >> (cnt - 1u)) & 1u);
        ctx->of = (uint8_t)(((dst ^ res) >> 31) & 1u);
        ctx->zf = (uint8_t)(res == 0u);
        ctx->sf = (uint8_t)((res >> 31) & 1u);
        ctx->pf = vm_parity8((uint8_t)res);
    }
    return res;
}

/* ============================================================================
 * 4. Bit scan (BSF / BSR) & Byte swap (BSWAP)
 * ============================================================================ */

static inline uint16_t vm_bsf16(X86Ctx *ctx, uint16_t dst, uint16_t src) {
    if (src == 0u) {
        ctx->zf = 1u;
        return dst;
    }
    ctx->zf = 0u;
    return (uint16_t)__builtin_ctz((unsigned int)src);
}

static inline uint32_t vm_bsf32(X86Ctx *ctx, uint32_t dst, uint32_t src) {
    if (src == 0u) {
        ctx->zf = 1u;
        return dst;
    }
    ctx->zf = 0u;
    return (uint32_t)__builtin_ctz((unsigned int)src);
}

static inline uint16_t vm_bsr16(X86Ctx *ctx, uint16_t dst, uint16_t src) {
    if (src == 0u) {
        ctx->zf = 1u;
        return dst;
    }
    ctx->zf = 0u;
    return (uint16_t)((unsigned int)(sizeof(unsigned int) * CHAR_BIT - 1u)
                      - (unsigned int)__builtin_clz((unsigned int)src));
}

static inline uint32_t vm_bsr32(X86Ctx *ctx, uint32_t dst, uint32_t src) {
    if (src == 0u) {
        ctx->zf = 1u;
        return dst;
    }
    ctx->zf = 0u;
    return (uint32_t)((unsigned int)(sizeof(unsigned int) * CHAR_BIT - 1u)
                      - (unsigned int)__builtin_clz((unsigned int)src));
}

static inline uint32_t vm_bswap32(uint32_t v) {
    return ((v & 0x000000FFu) << 24)
         | ((v & 0x0000FF00u) << 8)
         | ((v & 0x00FF0000u) >> 8)
         | ((v & 0xFF000000u) >> 24);
}

/* ============================================================================
 * 5. Unsigned / Signed Division (DIV / IDIV)
 * ============================================================================ */

static inline void vm_div8(X86Ctx *ctx, uint8_t d) {
    if (d == 0u) {
        vm_panic("vm_div8: divide by zero");
    }
    uint32_t num = (uint32_t)vm_lo16(ctx->eax);
    uint32_t q = num / (uint32_t)d;
    uint32_t r = num % (uint32_t)d;
    ctx->eax = vm_set_lo8(ctx->eax, (uint8_t)q);
    ctx->eax = vm_set_hi8(ctx->eax, (uint8_t)r);
}

static inline void vm_idiv8(X86Ctx *ctx, int8_t d) {
    if (d == 0) {
        vm_panic("vm_idiv8: divide by zero");
    }
    int16_t num = (int16_t)vm_lo16(ctx->eax);
    if (num == INT16_MIN && d == -1) {
        vm_panic("vm_idiv8: signed division overflow");
    }
    int32_t q = (int32_t)num / (int32_t)d;
    int32_t r = (int32_t)num % (int32_t)d;
    ctx->eax = vm_set_lo8(ctx->eax, (uint8_t)q);
    ctx->eax = vm_set_hi8(ctx->eax, (uint8_t)r);
}

static inline void vm_div16(X86Ctx *ctx, uint16_t d) {
    if (d == 0u) {
        vm_panic("vm_div16: divide by zero");
    }
    uint32_t num = ((uint32_t)vm_lo16(ctx->edx) << 16) | (uint32_t)vm_lo16(ctx->eax);
    uint32_t q = num / (uint32_t)d;
    uint32_t r = num % (uint32_t)d;
    ctx->eax = vm_set_lo16(ctx->eax, (uint16_t)q);
    ctx->edx = vm_set_lo16(ctx->edx, (uint16_t)r);
}

static inline void vm_idiv16(X86Ctx *ctx, int16_t d) {
    if (d == 0) {
        vm_panic("vm_idiv16: divide by zero");
    }
    int32_t num = (int32_t)(((uint32_t)vm_lo16(ctx->edx) << 16) | (uint32_t)vm_lo16(ctx->eax));
    if (num == INT32_MIN && d == -1) {
        vm_panic("vm_idiv16: signed division overflow");
    }
    int32_t q = num / (int32_t)d;
    int32_t r = num % (int32_t)d;
    ctx->eax = vm_set_lo16(ctx->eax, (uint16_t)q);
    ctx->edx = vm_set_lo16(ctx->edx, (uint16_t)r);
}

static inline void vm_div32(X86Ctx *ctx, uint32_t d) {
    if (d == 0u) {
        vm_panic("vm_div32: divide by zero");
    }
    uint64_t num = ((uint64_t)ctx->edx << 32) | (uint64_t)ctx->eax;
    uint64_t q = num / (uint64_t)d;
    uint64_t r = num % (uint64_t)d;
    ctx->eax = (uint32_t)q;
    ctx->edx = (uint32_t)r;
}

static inline void vm_idiv32(X86Ctx *ctx, int32_t d) {
    if (d == 0) {
        vm_panic("vm_idiv32: divide by zero");
    }
    int64_t num = (int64_t)(((uint64_t)ctx->edx << 32) | (uint64_t)ctx->eax);
    if (num == INT64_MIN && d == -1) {
        vm_panic("vm_idiv32: signed division overflow");
    }
    int64_t q = num / (int64_t)d;
    int64_t r = num % (int64_t)d;
    ctx->eax = (uint32_t)q;
    ctx->edx = (uint32_t)r;
}

/* ============================================================================
 * 6. MMX register helpers (aliased cleanly onto ctx->st[0..7] via memcpy)
 * ============================================================================ */

static inline uint64_t vm_mm_get(const X86Ctx *ctx, int idx) {
    uint64_t v;
    memcpy(&v, &ctx->st[idx & 7], sizeof(v));
    return v;
}

static inline void vm_mm_set(X86Ctx *ctx, int idx, uint64_t v) {
    memcpy(&ctx->st[idx & 7], &v, sizeof(v));
}

static inline XmmReg vm_mm_as_xmm(const X86Ctx *ctx, int idx) {
    XmmReg r;
    r.u64[0] = vm_mm_get(ctx, idx);
    r.u64[1] = 0ull;
    return r;
}

static inline void vm_mm_from_xmm(X86Ctx *ctx, int idx, XmmReg v) {
    vm_mm_set(ctx, idx, v.u64[0]);
}

static inline void vm_emms(X86Ctx *ctx) {
    ctx->fpu_top = 0u;
    ctx->fpu_sw &= (uint16_t)~0x3800u;
}

/* ============================================================================
 * 7. x87 80-bit extended float, rounding, environment/state, and FPREM
 * ============================================================================ */

static inline double vm_rf80(uint32_t va) {
    uint64_t mant = vm_r64(va);
    uint16_t se   = vm_r16(va + 8u);
    uint64_t sign = (uint64_t)((se >> 15) & 1u) << 63;
    uint32_t exp  = (uint32_t)(se & 0x7FFFu);

    if (exp == 0u) {
        /* Signed zero or x87 subnormal (magnitude < 2^-16381, underflows double to signed 0) */
        return vm_u64_to_f64(sign);
    }

    if (exp == 0x7FFFu) {
        if ((mant & 0x7FFFFFFFFFFFFFFFull) == 0ull) {
            /* +/- Infinity */
            return vm_u64_to_f64(sign | 0x7FF0000000000000ull);
        }
        /* NaN: preserve upper payload bits and guarantee non-zero fraction */
        uint64_t payload = (mant >> 11) & 0x000FFFFFFFFFFFFFull;
        if (payload == 0ull) {
            payload = 0x0008000000000000ull;
        }
        return vm_u64_to_f64(sign | 0x7FF0000000000000ull | payload);
    }

    if (mant == 0ull) {
        return vm_u64_to_f64(sign);
    }

    int32_t e = (int32_t)exp - 16383;
    if ((mant & 0x8000000000000000ull) == 0ull) {
        /* Normalize unnormal x87 significand */
        int lz = __builtin_clzll(mant);
        mant <<= lz;
        e -= lz;
    }

    int32_t d_exp = e + 1023;
    if (d_exp >= 2047) {
        return vm_u64_to_f64(sign | 0x7FF0000000000000ull);
    }

    if (d_exp >= 1) {
        /* Normal IEEE-754 double with round-to-nearest-even */
        uint64_t sig = mant >> 11;
        uint64_t rem = mant & 0x7FFull;
        if (rem > 0x400ull || (rem == 0x400ull && (sig & 1ull))) {
            sig++;
            if (sig == (1ull << 53)) {
                sig >>= 1;
                d_exp++;
                if (d_exp >= 2047) {
                    return vm_u64_to_f64(sign | 0x7FF0000000000000ull);
                }
            }
        }
        return vm_u64_to_f64(sign | ((uint64_t)d_exp << 52) | (sig & 0x000FFFFFFFFFFFFFull));
    }

    /* Subnormal IEEE-754 double (d_exp <= 0) */
    if (d_exp < -52) {
        return vm_u64_to_f64(sign);
    }
    if (d_exp == -52) {
        uint64_t sig = (mant > 0x8000000000000000ull) ? 1ull : 0ull;
        return vm_u64_to_f64(sign | sig);
    }

    uint32_t shift = (uint32_t)(12 - d_exp); /* 12 .. 63 */
    uint64_t sig   = mant >> shift;
    uint64_t half  = 1ull << (shift - 1u);
    uint64_t mask  = (1ull << shift) - 1ull;
    uint64_t rem   = mant & mask;
    if (rem > half || (rem == half && (sig & 1ull))) {
        sig++;
    }
    return vm_u64_to_f64(sign | sig);
}

static inline void vm_wf80(uint32_t va, double d) {
    uint64_t bits = vm_f64_to_u64(d);
    uint16_t sign = (uint16_t)((bits >> 63) & 1u);
    uint32_t exp  = (uint32_t)((bits >> 52) & 0x7FFu);
    uint64_t frac = bits & 0x000FFFFFFFFFFFFFull;

    uint64_t mant;
    uint16_t se;

    if (exp == 0u) {
        if (frac == 0ull) {
            mant = 0ull;
            se   = (uint16_t)(sign << 15);
        } else {
            /* Double subnormal becomes normal in 80-bit extended */
            int lz = __builtin_clzll(frac); /* 12 .. 63 */
            mant = frac << lz;
            uint16_t exp80 = (uint16_t)(15372 - lz);
            se = (uint16_t)((sign << 15) | exp80);
        }
    } else if (exp == 0x7FFu) {
        mant = 0x8000000000000000ull | (frac << 11);
        se   = (uint16_t)((sign << 15) | 0x7FFFu);
    } else {
        mant = 0x8000000000000000ull | (frac << 11);
        se   = (uint16_t)((sign << 15) | (uint16_t)(exp + 15360u));
    }

    vm_w64(va, mant);
    vm_w16(va + 8u, se);
}

static inline int16_t vm_fpu_round_i16(const X86Ctx *ctx, double v) {
    if (isnan(v) || !isfinite(v) || v < -32769.0 || v > 32768.0) {
        return INT16_MIN;
    }
    int64_t r = vm_fpu_round_int(ctx, v);
    if (r < (int64_t)INT16_MIN || r > (int64_t)INT16_MAX) {
        return INT16_MIN;
    }
    return (int16_t)r;
}

static inline int32_t vm_fpu_round_i32(const X86Ctx *ctx, double v) {
    if (isnan(v) || !isfinite(v) || v < -2147483649.0 || v > 2147483648.0) {
        return INT32_MIN;
    }
    int64_t r = vm_fpu_round_int(ctx, v);
    if (r < (int64_t)INT32_MIN || r > (int64_t)INT32_MAX) {
        return INT32_MIN;
    }
    return (int32_t)r;
}

static inline int64_t vm_fpu_round_i64(const X86Ctx *ctx, double v) {
    if (!(v >= -0x1p63 && v < 0x1p63)) {
        return INT64_MIN;
    }
    return vm_fpu_round_int(ctx, v);
}

static inline int16_t vm_fpu_trunc_i16(double v) {
    if (isnan(v) || !isfinite(v)) {
        return INT16_MIN;
    }
    double t = trunc(v);
    if (t < -32768.0 || t > 32767.0) {
        return INT16_MIN;
    }
    return (int16_t)t;
}

static inline int32_t vm_fpu_trunc_i32(double v) {
    if (isnan(v) || !isfinite(v)) {
        return INT32_MIN;
    }
    double t = trunc(v);
    if (t < -2147483648.0 || t > 2147483647.0) {
        return INT32_MIN;
    }
    return (int32_t)t;
}

static inline int64_t vm_fpu_trunc_i64(double v) {
    if (!(v >= -0x1p63 && v < 0x1p63)) {
        return INT64_MIN;
    }
    return (int64_t)trunc(v);
}

static inline void vm_fpu_fprem_op(X86Ctx *ctx, bool ieee_rem) {
    double a = vm_fpu_get(ctx, 0);
    double b = vm_fpu_get(ctx, 1);
    double r = vm_fpu_fprem(ctx, a, b, ieee_rem);
    vm_fpu_set(ctx, 0, r);
    /* Clear C3 (bit 14), C2 (bit 10), C1 (bit 9), C0 (bit 8) */
    ctx->fpu_sw &= (uint16_t)~0x4700u;
    if (isfinite(a) && isfinite(b) && b != 0.0) {
        uint32_t qlow = 0u;
        if (ieee_rem) {
            int quo = 0;
            (void)remquo(fabs(a), fabs(b), &quo);
            qlow = (uint32_t)(quo < 0 ? -quo : quo) & 7u;
        } else {
            double qd = fabs(a / b);
            if (isfinite(qd)) {
                qlow = (uint32_t)fmod(trunc(qd), 8.0) & 7u;
            }
        }
        if (qlow & 1u) ctx->fpu_sw |= 0x0200u; /* C1 = Q0 */
        if (qlow & 2u) ctx->fpu_sw |= 0x4000u; /* C3 = Q1 */
        if (qlow & 4u) ctx->fpu_sw |= 0x0100u; /* C0 = Q2 */
    }
}

static inline void vm_fpu_fnstenv(const X86Ctx *ctx, uint32_t va) {
    uint16_t sw = (uint16_t)((ctx->fpu_sw & (uint16_t)~0x3800u)
                             | ((uint16_t)(ctx->fpu_top & 7u) << 11));
    vm_w32(va + 0u,  (uint32_t)ctx->fpu_cw);
    vm_w32(va + 4u,  (uint32_t)sw);
    vm_w32(va + 8u,  0u);
    vm_w32(va + 12u, 0u);
    vm_w32(va + 16u, 0u);
    vm_w32(va + 20u, 0u);
    vm_w32(va + 24u, 0u);
}

static inline void vm_fpu_fldenv(X86Ctx *ctx, uint32_t va) {
    ctx->fpu_cw  = vm_r16(va + 0u);
    uint16_t sw  = vm_r16(va + 4u);
    ctx->fpu_sw  = sw;
    ctx->fpu_top = (uint8_t)((sw >> 11) & 7u);
}

static inline void vm_fpu_fnsave(X86Ctx *ctx, uint32_t va) {
    vm_fpu_fnstenv(ctx, va);
    for (int i = 0; i < 8; ++i) {
        vm_wf80(va + 28u + (uint32_t)i * 10u, vm_fpu_get(ctx, i));
    }
    ctx->fpu_cw  = 0x037Fu;
    ctx->fpu_sw  = 0u;
    ctx->fpu_top = 0u;
}

static inline void vm_fpu_frstor(X86Ctx *ctx, uint32_t va) {
    vm_fpu_fldenv(ctx, va);
    for (int i = 0; i < 8; ++i) {
        vm_fpu_set(ctx, i, vm_rf80(va + 28u + (uint32_t)i * 10u));
    }
}

/* ============================================================================
 * 8. SSE / SSE2 helpers
 * ============================================================================ */

static inline int32_t vm_sse_round_i32(const X86Ctx *ctx, double v) {
    if (__builtin_expect(__builtin_isnan(v) || v < -2147483649.0 || v > 2147483648.0, 0)) {
        return INT32_MIN;
    }
    unsigned rm = (ctx->mxcsr >> 13) & 3u;
    double r;
    if (__builtin_expect(rm == 0u, 1)) {
        r = rint(v);
    } else if (rm == 1u) {
        r = floor(v);
    } else if (rm == 2u) {
        r = ceil(v);
    } else {
        r = trunc(v);
    }
    if (__builtin_expect(r < -2147483648.0 || r > 2147483647.0, 0)) {
        return INT32_MIN;
    }
    return (int32_t)r;
}

static inline int32_t vm_sse_trunc_i32(double v) {
    if (__builtin_expect(__builtin_isnan(v) || v < -2147483649.0 || v > 2147483648.0, 0)) {
        return INT32_MIN;
    }
    double t = trunc(v);
    if (__builtin_expect(t < -2147483648.0 || t > 2147483647.0, 0)) {
        return INT32_MIN;
    }
    return (int32_t)t;
}

static inline void vm_sse_comiss(X86Ctx *ctx, float a, float b) {
    ctx->of = 0u;
    ctx->sf = 0u;
    ctx->af = 0u;
    if (isnan(a) || isnan(b)) {
        ctx->zf = 1u;
        ctx->pf = 1u;
        ctx->cf = 1u;
    } else if (a < b) {
        ctx->zf = 0u;
        ctx->pf = 0u;
        ctx->cf = 1u;
    } else if (a == b) {
        ctx->zf = 1u;
        ctx->pf = 0u;
        ctx->cf = 0u;
    } else {
        ctx->zf = 0u;
        ctx->pf = 0u;
        ctx->cf = 0u;
    }
}

static inline void vm_sse_comisd(X86Ctx *ctx, double a, double b) {
    ctx->of = 0u;
    ctx->sf = 0u;
    ctx->af = 0u;
    if (isnan(a) || isnan(b)) {
        ctx->zf = 1u;
        ctx->pf = 1u;
        ctx->cf = 1u;
    } else if (a < b) {
        ctx->zf = 0u;
        ctx->pf = 0u;
        ctx->cf = 1u;
    } else if (a == b) {
        ctx->zf = 1u;
        ctx->pf = 0u;
        ctx->cf = 0u;
    } else {
        ctx->zf = 0u;
        ctx->pf = 0u;
        ctx->cf = 0u;
    }
}

static inline uint32_t vm_sse_cmpf32(float a, float b, int pred) {
    bool res = false;
    switch (pred & 7) {
        case 0: res = (a == b); break;
        case 1: res = (a < b); break;
        case 2: res = (a <= b); break;
        case 3: res = (isnan(a) || isnan(b)); break;
        case 4: res = !(a == b); break;
        case 5: res = !(a < b); break;
        case 6: res = !(a <= b); break;
        case 7: res = (!isnan(a) && !isnan(b)); break;
        default: break;
    }
    return res ? 0xFFFFFFFFu : 0u;
}

static inline uint64_t vm_sse_cmpf64(double a, double b, int pred) {
    bool res = false;
    switch (pred & 7) {
        case 0: res = (a == b); break;
        case 1: res = (a < b); break;
        case 2: res = (a <= b); break;
        case 3: res = (isnan(a) || isnan(b)); break;
        case 4: res = !(a == b); break;
        case 5: res = !(a < b); break;
        case 6: res = !(a <= b); break;
        case 7: res = (!isnan(a) && !isnan(b)); break;
        default: break;
    }
    return res ? 0xFFFFFFFFFFFFFFFFull : 0ull;
}

static inline float vm_sse_minf32(float a, float b) {
    return (a < b) ? a : b;
}

static inline float vm_sse_maxf32(float a, float b) {
    return (a > b) ? a : b;
}

static inline double vm_sse_minf64(double a, double b) {
    return (a < b) ? a : b;
}

static inline double vm_sse_maxf64(double a, double b) {
    return (a > b) ? a : b;
}

static inline int8_t vm_sat_i8(int32_t v) {
    if (v < -128) return (int8_t)-128;
    if (v > 127)  return (int8_t)127;
    return (int8_t)v;
}

static inline uint8_t vm_sat_u8(int32_t v) {
    if (v < 0)   return (uint8_t)0u;
    if (v > 255) return (uint8_t)255u;
    return (uint8_t)v;
}

static inline int16_t vm_sat_i16(int32_t v) {
    if (v < -32768) return (int16_t)-32768;
    if (v > 32767)  return (int16_t)32767;
    return (int16_t)v;
}

static inline uint16_t vm_sat_u16(int32_t v) {
    if (v < 0)     return (uint16_t)0u;
    if (v > 65535) return (uint16_t)65535u;
    return (uint16_t)v;
}

/* ============================================================================
 * 9. CPUID & RDTSC
 * ============================================================================ */

static inline void vm_cpuid(X86Ctx *ctx) {
    uint32_t leaf = ctx->eax;
    switch (leaf) {
        case 0u:
            ctx->eax = 1u;
            ctx->ebx = 0x756E6547u; /* "Genu" */
            ctx->edx = 0x49656E69u; /* "ineI" */
            ctx->ecx = 0x6C65746Eu; /* "ntel" */
            break;
        case 1u:
            ctx->eax = 0x00000F41u; /* Pentium 4 */
            ctx->ebx = 0x00010800u;
            ctx->ecx = 0x00000000u;
            ctx->edx = 0x07808111u; /* FPU|TSC|CX8|CMOV|MMX|FXSR|SSE|SSE2 */
            break;
        case 0x80000000u:
            ctx->eax = 0x80000004u;
            ctx->ebx = 0u;
            ctx->ecx = 0u;
            ctx->edx = 0u;
            break;
        case 0x80000001u:
            ctx->eax = 0u;
            ctx->ebx = 0u;
            ctx->ecx = 0u;
            ctx->edx = 0u;
            break;
        case 0x80000002u:
        case 0x80000003u:
        case 0x80000004u: {
            static const char brand[48] = "Virtual x86-32 ARM64 Recomp CPU";
            uint32_t off = (leaf - 0x80000002u) * 16u;
            memcpy(&ctx->eax, brand + off + 0u,  4u);
            memcpy(&ctx->ebx, brand + off + 4u,  4u);
            memcpy(&ctx->ecx, brand + off + 8u,  4u);
            memcpy(&ctx->edx, brand + off + 12u, 4u);
            break;
        }
        default:
            ctx->eax = 0u;
            ctx->ebx = 0u;
            ctx->ecx = 0u;
            ctx->edx = 0u;
            break;
    }
}

static inline void vm_rdtsc(X86Ctx *ctx) {
    uint64_t t;
#if (defined(__unix__) || defined(__ANDROID__)) && defined(CLOCK_MONOTONIC)
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        t = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    } else {
        static uint64_t fallback_tsc = 1000000ull;
        fallback_tsc += 100ull;
        t = fallback_tsc;
    }
#else
    static uint64_t fallback_tsc = 1000000ull;
    fallback_tsc += 100ull;
    t = fallback_tsc;
#endif
    ctx->eax = (uint32_t)(t & 0xFFFFFFFFull);
    ctx->edx = (uint32_t)(t >> 32);
}

#ifdef __cplusplus
}
#endif
"""


def write_recomp_helpers_h(path: Union[str, Path]) -> None:
    """Write the generated recomp_helpers.h C11 header to `path`."""
    out = Path(path)
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(RECOMP_HELPERS_H)

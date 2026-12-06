/*
 * Native ARM64 NEON & host C accelerators for hot LEGO Batman 3 routines.
 * Cleanly adapted to the lb3-clean X86Ctx / recomp_abi.h VM contract.
 * Includes BSD-3-Clause Xiph.org libvorbis mdct_backward implementation.
 */
#include "recomp_abi.h"

#include <math.h>
#include <stddef.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static VmFunc s_orig_5C2E80  = NULL;
static VmFunc s_orig_5C5870  = NULL;
static VmFunc s_orig_639850  = NULL;
static VmFunc s_orig_1121C80 = NULL;
static VmFunc s_orig_1136A30 = NULL;
static VmFunc s_orig_1136CF0 = NULL;
static VmFunc s_orig_1136D9B = NULL;
static VmFunc s_fn_6C7D20    = NULL;
static VmFunc s_fn_1110840   = NULL;
static VmFunc s_fn_1113240   = NULL;
static VmFunc s_fn_11140F0   = NULL;
static VmFunc s_fn_1114140   = NULL;

static inline uint32_t lb3_bitreverse32(uint32_t x) {
#if defined(__has_builtin)
#if __has_builtin(__builtin_bitreverse32)
    return __builtin_bitreverse32(x);
#endif
#endif
    x = ((x & 0x55555555u) << 1) | ((x >> 1) & 0x55555555u);
    x = ((x & 0x33333333u) << 2) | ((x >> 2) & 0x33333333u);
    x = ((x & 0x0F0F0F0Fu) << 4) | ((x >> 4) & 0x0F0F0F0Fu);
    x = ((x & 0x00FF00FFu) << 8) | ((x >> 8) & 0x00FF00FFu);
    return (x << 16) | (x >> 16);
}

/* Return-0 leaf */
static void accel_40B400(X86Ctx *ctx) {
    ctx->eax = 0u;
    ctx->esp += 4u;
}

/* Bitset128::From2Bits(out, bit1_ptr, bit2_ptr): cdecl, eax = out */
static void accel_4B1260(X86Ctx *ctx) {
    uint32_t out = vm_arg(ctx, 0u);
    uint32_t p1  = vm_arg(ctx, 1u);
    uint32_t p2  = vm_arg(ctx, 2u);
    vm_w32(out + 0u,  0u);
    vm_w32(out + 4u,  0u);
    vm_w32(out + 8u,  0u);
    vm_w32(out + 12u, 0u);
    uint32_t b1 = vm_r32(p1);
    uint32_t a1 = out + (b1 >> 5) * 4u;
    vm_w32(a1, vm_r32(a1) | (1u << (b1 & 31u)));
    uint32_t b2 = vm_r32(p2);
    uint32_t a2 = out + (b2 >> 5) * 4u;
    vm_w32(a2, vm_r32(a2) | (1u << (b2 & 31u)));
    vm_ret_cdecl(ctx, out);
}

/* NuMtxTranslate(M, v): cdecl; adds v.xyz to M.row3.xyz */
static void accel_5A3230(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    float *M       = (float *)(mem + vm_arg(ctx, 0u));
    const float *V = (const float *)(mem + vm_arg(ctx, 1u));
    M[12] += V[0];
    M[13] += V[1];
    M[14] += V[2];
    ctx->esp += 4u;
}

/* NuMtxScale(M, s): cdecl; scales rows 0..2 xyz by s[0..2] */
static void accel_5A47C0(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    float *M       = (float *)(mem + vm_arg(ctx, 0u));
    const float *S = (const float *)(mem + vm_arg(ctx, 1u));
    float sx = S[0], sy = S[1], sz = S[2];
    M[0] *= sx; M[1] *= sx; M[2]  *= sx;
    M[4] *= sy; M[5] *= sy; M[6]  *= sy;
    M[8] *= sz; M[9] *= sz; M[10] *= sz;
    ctx->esp += 4u;
}

/* LCG helper matching NuRand (0x19660D * s + 0x3C6EF35F) -> float in [0, 1) */
static inline float lb3_lcg_step(uint32_t seed_addr) {
    uint32_t s = vm_r32(seed_addr) * 0x19660Du + 0x3C6EF35Fu;
    vm_w32(seed_addr, s);
    union { uint32_t u; float f; } u;
    u.u = (s & 0x7FFFFFu) | 0x3F800000u;
    return (float)((double)u.f - 1.0);
}

/* NuRandSeedFloat(uint32_t *seed): cdecl, ST(0) */
static void accel_5A5470(X86Ctx *ctx) {
    vm_fpu_push(ctx, (double)lb3_lcg_step(vm_arg(ctx, 0u)));
    ctx->esp += 4u;
}

/* NuRandFloat(): cdecl, ST(0) */
static void accel_5A54B0(X86Ctx *ctx) {
    vm_fpu_push(ctx, (double)lb3_lcg_step(0x1C4106Cu));
    ctx->esp += 4u;
}

/* NuRandRangeF(float lo, float hi): cdecl, ST(0) */
static void accel_5A54F0(X86Ctx *ctx) {
    double lo = (double)vm_argf(ctx, 0u);
    double hi = (double)vm_argf(ctx, 1u);
    double r  = (double)lb3_lcg_step(0x1C4106Cu);
    vm_fpu_push(ctx, (double)(float)((hi - lo) * r + lo));
    ctx->esp += 4u;
}

/* NuRandRangeI(int lo, int hi): cdecl, eax */
static void accel_5A5580(X86Ctx *ctx) {
    uint32_t lo = vm_arg(ctx, 0u);
    uint32_t hi = vm_arg(ctx, 1u);
    double r = (double)lb3_lcg_step(0x1C4106Cu);
    double span = (double)(uint32_t)(hi - lo + 1u);
    uint32_t off = (uint32_t)(int64_t)(r * span);
    vm_ret_cdecl(ctx, lo + off);
}

/* Exact polynomial matching NuTrigSin (0x005A5A50) */
static inline float lb3_trig_sin(uint32_t angle) {
    uint32_t a = angle & 0xFFFFu;
    int32_t q;
    if (a > 0xC000u)      q = (int32_t)(a - 0xC000u);
    else if (a > 0x4000u) q = (int32_t)(0xC000u - a);
    else                  q = (int32_t)(a + 0x4000u);
    float t = (float)((double)q * 9.5873801910784096e-05);
    float x = (float)((double)t - 1.5707963705062866);
    double xd = (double)x;
    double x2 = xd * xd;
    double x3 = x2 * xd;
    double x5 = x3 * x2;
    double x7 = x5 * x2;
    double x9 = x7 * x2;
    return (float)(xd + x3 * (-0.16666656732559204)
                      + x5 * ( 0.0083330255001783371)
                      + x7 * (-0.00019807413627859205)
                      + x9 * ( 2.601886990305502e-06));
}

/* NuTrigSin(uint16 angle): cdecl, ST(0) */
static void accel_5A5A50(X86Ctx *ctx) {
    vm_fpu_push(ctx, (double)lb3_trig_sin(vm_arg(ctx, 0u)));
    ctx->esp += 4u;
}

/* NuVecMtxRotate(out, v, M): cdecl, alias-safe */
static void accel_5A5D00(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    float *O       = (float *)(mem + vm_arg(ctx, 0u));
    const float *V = (const float *)(mem + vm_arg(ctx, 1u));
    const float *M = (const float *)(mem + vm_arg(ctx, 2u));
    float vx = V[0], vy = V[1], vz = V[2];
    float rx = vx * M[0] + vy * M[4] + vz * M[8];
    float ry = vx * M[1] + vy * M[5] + vz * M[9];
    float rz = vx * M[2] + vy * M[6] + vz * M[10];
    O[0] = rx; O[1] = ry; O[2] = rz;
    ctx->esp += 4u;
}

/* NuVecAdd(out, a, b): cdecl, alias-safe */
static void accel_5A5E00(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    float *O       = (float *)(mem + vm_arg(ctx, 0u));
    const float *A = (const float *)(mem + vm_arg(ctx, 1u));
    const float *B = (const float *)(mem + vm_arg(ctx, 2u));
    float rx = A[0] + B[0], ry = A[1] + B[1], rz = A[2] + B[2];
    O[0] = rx; O[1] = ry; O[2] = rz;
    ctx->esp += 4u;
}

/* NuVecSub(out, a, b): cdecl, alias-safe */
static void accel_5A5E30(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    float *O       = (float *)(mem + vm_arg(ctx, 0u));
    const float *A = (const float *)(mem + vm_arg(ctx, 1u));
    const float *B = (const float *)(mem + vm_arg(ctx, 2u));
    float rx = A[0] - B[0], ry = A[1] - B[1], rz = A[2] - B[2];
    O[0] = rx; O[1] = ry; O[2] = rz;
    ctx->esp += 4u;
}

/* NuVecScale(out, v, float s): cdecl, alias-safe */
static void accel_5A5E60(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    float *O       = (float *)(mem + vm_arg(ctx, 0u));
    const float *V = (const float *)(mem + vm_arg(ctx, 1u));
    float s        = vm_argf(ctx, 2u);
    float rx = V[0] * s, ry = V[1] * s, rz = V[2] * s;
    O[0] = rx; O[1] = ry; O[2] = rz;
    ctx->esp += 4u;
}

/* NuVecDot(a, b): cdecl, ST(0) */
static void accel_5A5F50(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    const float *A = (const float *)(mem + vm_arg(ctx, 0u));
    const float *B = (const float *)(mem + vm_arg(ctx, 1u));
    float d = A[0] * B[0] + A[1] * B[1] + A[2] * B[2];
    vm_fpu_push(ctx, (double)d);
    ctx->esp += 4u;
}

/* NuVecDistSqr(a, b, opt_diff): cdecl, ST(0) */
static void accel_5A60B0(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    const float *A = (const float *)(mem + vm_arg(ctx, 0u));
    const float *B = (const float *)(mem + vm_arg(ctx, 1u));
    uint32_t d_addr = vm_arg(ctx, 2u);
    float dx = A[0] - B[0];
    float dy = A[1] - B[1];
    float dz = A[2] - B[2];
    if (d_addr) {
        float *D = (float *)(mem + d_addr);
        D[0] = dx; D[1] = dy; D[2] = dz;
    }
    vm_fpu_push(ctx, (double)(dx * dx + dy * dy + dz * dz));
    ctx->esp += 4u;
}

/* NuVecMtxTransform(out, v, M): cdecl, alias-safe */
static void accel_5A63D0(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    float *O       = (float *)(mem + vm_arg(ctx, 0u));
    const float *V = (const float *)(mem + vm_arg(ctx, 1u));
    const float *M = (const float *)(mem + vm_arg(ctx, 2u));
    float vx = V[0], vy = V[1], vz = V[2];
    float rx = vx * M[0] + vy * M[4] + vz * M[8]  + M[12];
    float ry = vx * M[1] + vy * M[5] + vz * M[9]  + M[13];
    float rz = vx * M[2] + vy * M[6] + vz * M[10] + M[14];
    O[0] = rx; O[1] = ry; O[2] = rz;
    ctx->esp += 4u;
}

/* 4-wide SSE sincos_ps (NuSinCos4): ecx = const float[4] in, arg0 = float[4] out_sin,
 * arg1 = float[4] out_cos, thiscall ret 8. Exact Cody-Waite + minimax poly match. */
static void accel_5A65B0(X86Ctx *ctx) {
    uint8_t *mem = vm_arena();
    uint32_t in_addr  = ctx->ecx;
    uint32_t sin_addr = vm_arg(ctx, 0u);
    uint32_t cos_addr = vm_arg(ctx, 1u);

    /* Preserve one-time lazy static init at 0x1C41360 in case sibling routines read 0x1C41320..50 */
    uint32_t init_flags = vm_r32(0x01C41360u);
    if (__builtin_expect((init_flags & 0xFu) != 0xFu, 0)) {
        if (!(init_flags & 1u)) { memcpy(mem + 0x01C41350u, mem + 0x014CA240u, 16u); init_flags |= 1u; }
        if (!(init_flags & 2u)) { memcpy(mem + 0x01C41340u, mem + 0x014CA250u, 16u); init_flags |= 2u; }
        if (!(init_flags & 4u)) { memcpy(mem + 0x01C41330u, mem + 0x014CA260u, 16u); init_flags |= 4u; }
        if (!(init_flags & 8u)) { memcpy(mem + 0x01C41320u, mem + 0x014CA270u, 16u); init_flags |= 8u; }
        vm_w32(0x01C41360u, init_flags);
    }

#if defined(__aarch64__)
    float32x4_t x       = vld1q_f32((const float *)(mem + in_addr));
    float32x4_t y       = vmulq_f32(x, vdupq_n_f32(0.6366197466850281f));
    uint32x4_t  signmsk = vdupq_n_u32(0x80000000u);
    uint32x4_t  half_u  = vreinterpretq_u32_f32(vdupq_n_f32(0.5f));
    float32x4_t bias    = vreinterpretq_f32_u32(vorrq_u32(vandq_u32(vreinterpretq_u32_f32(y), signmsk), half_u));
    int32x4_t   qi      = vcvtq_s32_f32(vaddq_f32(y, bias));
    float32x4_t qf      = vcvtq_f32_s32(qi);

    float32x4_t r  = vsubq_f32(x, vmulq_f32(qf, vdupq_n_f32(1.570796251296997f)));
    r              = vsubq_f32(r, vmulq_f32(qf, vdupq_n_f32(7.549790126404332e-08f)));
    float32x4_t r2 = vmulq_f32(r, r);

    float32x4_t c = vfmaq_f32(vdupq_n_f32(0.04165669530630112f),  r2, vdupq_n_f32(-0.0013602249091491103f));
    c             = vfmaq_f32(vdupq_n_f32(-0.4999990165233612f),  r2, c);
    c             = vfmaq_f32(vdupq_n_f32(1.0f),                  r2, c);

    float32x4_t s = vfmaq_f32(vdupq_n_f32(0.00833207555115223f),  r2, vdupq_n_f32(-0.0001950727018993348f));
    s             = vfmaq_f32(vdupq_n_f32(-0.16666652262210846f), r2, s);
    s             = vfmaq_f32(r, vmulq_f32(r2, r), s);

    uint32x4_t q_sin = vandq_u32(vreinterpretq_u32_s32(qi), vdupq_n_u32(3u));
    uint32x4_t q_cos = vaddq_u32(q_sin, vdupq_n_u32(1u));
    uint32x4_t one_u = vdupq_n_u32(1u);
    uint32x4_t two_u = vdupq_n_u32(2u);
    uint32x4_t z_u   = vdupq_n_u32(0u);

    uint32x4_t m_sin = vceqq_u32(vandq_u32(q_sin, one_u), z_u);
    uint32x4_t m_cos = vceqq_u32(vandq_u32(q_cos, one_u), z_u);
    float32x4_t res_sin = vbslq_f32(m_sin, s, c);
    float32x4_t res_cos = vbslq_f32(m_cos, s, c);

    uint32x4_t sgn_sin = vshlq_n_u32(vandq_u32(q_sin, two_u), 30);
    uint32x4_t sgn_cos = vshlq_n_u32(vandq_u32(q_cos, two_u), 30);
    res_sin = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(res_sin), sgn_sin));
    res_cos = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(res_cos), sgn_cos));

    vst1q_f32((float *)(mem + sin_addr), res_sin);
    vst1q_f32((float *)(mem + cos_addr), res_cos);
#else
    float xin[4], sout[4], cout[4];
    memcpy(xin, mem + in_addr, 16u);
    for (int i = 0; i < 4; i++) {
        float y = xin[i] * 0.6366197466850281f;
        int32_t q = (int32_t)(y + copysignf(0.5f, y));
        float r = (xin[i] - (float)q * 1.570796251296997f) - (float)q * 7.549790126404332e-08f;
        float r2 = r * r;
        float c = ((-0.0013602249091491103f * r2 + 0.04165669530630112f) * r2 - 0.4999990165233612f) * r2 + 1.0f;
        float s = ((-0.0001950727018993348f * r2 + 0.00833207555115223f) * r2 - 0.16666652262210846f) * (r2 * r) + r;
        uint32_t qs = (uint32_t)q & 3u, qc = qs + 1u;
        float rs = ((qs & 1u) == 0u) ? s : c;
        float rc = ((qc & 1u) == 0u) ? s : c;
        sout[i] = (qs & 2u) ? -rs : rs;
        cout[i] = (qc & 2u) ? -rc : rc;
    }
    memcpy(mem + sin_addr, sout, 16u);
    memcpy(mem + cos_addr, cout, 16u);
#endif

    ctx->eax = sin_addr;
    ctx->ecx = cos_addr;
    ctx->esp += 12u;
}

/* 4x4 matrix multiply: out = (*this) * (*B), alias-safe, thiscall ret 8, eax = out */
static void accel_5A6880(X86Ctx *ctx) {
    uint8_t *mem      = vm_arena();
    uint32_t a_addr   = ctx->ecx;
    uint32_t out_addr = vm_arg(ctx, 0u);
    uint32_t b_addr   = vm_arg(ctx, 1u);
    const float *A = (const float *)(mem + a_addr);
    const float *B = (const float *)(mem + b_addr);
    float *O       = (float *)(mem + out_addr);
#if defined(__aarch64__)
    float32x4_t b0 = vld1q_f32(B + 0);
    float32x4_t b1 = vld1q_f32(B + 4);
    float32x4_t b2 = vld1q_f32(B + 8);
    float32x4_t b3 = vld1q_f32(B + 12);
    float32x4_t a0 = vld1q_f32(A + 0);
    float32x4_t a1 = vld1q_f32(A + 4);
    float32x4_t a2 = vld1q_f32(A + 8);
    float32x4_t a3 = vld1q_f32(A + 12);
    float32x4_t r0 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(b0, a0, 0), b1, a0, 1), b2, a0, 2), b3, a0, 3);
    float32x4_t r1 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(b0, a1, 0), b1, a1, 1), b2, a1, 2), b3, a1, 3);
    float32x4_t r2 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(b0, a2, 0), b1, a2, 1), b2, a2, 2), b3, a2, 3);
    float32x4_t r3 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(b0, a3, 0), b1, a3, 1), b2, a3, 2), b3, a3, 3);
    vst1q_f32(O + 0,  r0);
    vst1q_f32(O + 4,  r1);
    vst1q_f32(O + 8,  r2);
    vst1q_f32(O + 12, r3);
#else
    float tmp[16];
    for (int i = 0; i < 4; i++) {
        float ax = A[4*i+0], ay = A[4*i+1], az = A[4*i+2], aw = A[4*i+3];
        for (int j = 0; j < 4; j++)
            tmp[4*i+j] = ax*B[j] + ay*B[4+j] + az*B[8+j] + aw*B[12+j];
    }
    memcpy(O, tmp, sizeof tmp);
#endif
    ctx->eax = out_addr;
    ctx->esp += 12u;
}

/* 4x4 orthonormal rigid-transform inverse: out = inv(*this), alias-safe, thiscall ret 4, eax = out */
static void accel_5A69A0(X86Ctx *ctx) {
    uint8_t *mem      = vm_arena();
    uint32_t m_addr   = ctx->ecx;
    uint32_t out_addr = vm_arg(ctx, 0u);
    const float *M = (const float *)(mem + m_addr);
    float m00 = M[0], m01 = M[1], m02 = M[2];
    float m10 = M[4], m11 = M[5], m12 = M[6];
    float m20 = M[8], m21 = M[9], m22 = M[10];
    float tx  = -M[12], ty = -M[13], tz = -M[14];
    float *O  = (float *)(mem + out_addr);
    O[0]  = m00; O[1]  = m10; O[2]  = m20; O[3]  = 0.0f;
    O[4]  = m01; O[5]  = m11; O[6]  = m21; O[7]  = 0.0f;
    O[8]  = m02; O[9]  = m12; O[10] = m22; O[11] = 0.0f;
    O[12] = tx * m00 + ty * m01 + tz * m02;
    O[13] = tx * m10 + ty * m11 + tz * m12;
    O[14] = tx * m20 + ty * m21 + tz * m22;
    O[15] = 1.0f;
    ctx->eax = out_addr;
    ctx->esp += 8u;
}

/* 4x4 matrix transpose: out = transpose(*this), alias-safe, thiscall ret 4, eax = out */
static void accel_5A6A60(X86Ctx *ctx) {
    uint8_t *mem      = vm_arena();
    uint32_t m_addr   = ctx->ecx;
    uint32_t out_addr = vm_arg(ctx, 0u);
    const float *M = (const float *)(mem + m_addr);
    float *O       = (float *)(mem + out_addr);
#if defined(__aarch64__)
    float32x4_t r0 = vld1q_f32(M + 0);
    float32x4_t r1 = vld1q_f32(M + 4);
    float32x4_t r2 = vld1q_f32(M + 8);
    float32x4_t r3 = vld1q_f32(M + 12);
    float32x4_t t0 = vzip1q_f32(r0, r2);
    float32x4_t t1 = vzip2q_f32(r0, r2);
    float32x4_t t2 = vzip1q_f32(r1, r3);
    float32x4_t t3 = vzip2q_f32(r1, r3);
    vst1q_f32(O + 0,  vzip1q_f32(t0, t2));
    vst1q_f32(O + 4,  vzip2q_f32(t0, t2));
    vst1q_f32(O + 8,  vzip1q_f32(t1, t3));
    vst1q_f32(O + 12, vzip2q_f32(t1, t3));
#else
    float tmp[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            tmp[4*j+i] = M[4*i+j];
    memcpy(O, tmp, sizeof tmp);
#endif
    ctx->eax = out_addr;
    ctx->esp += 8u;
}

/* 4D quaternion/vector normalize: edx = normalize(ecx), alias-safe, ret 0 */
static void accel_5A6AB0(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    const float *S = (const float *)(mem + ctx->ecx);
    float *D       = (float *)(mem + ctx->edx);
    float x = S[0], y = S[1], z = S[2], w = S[3];
    float d2 = x * x + y * y + z * z + w * w;
    float inv = (d2 > 0.0f) ? (1.0f / sqrtf(d2)) : 0.0f;
    D[0] = x * inv;
    D[1] = y * inv;
    D[2] = z * inv;
    D[3] = w * inv;
    ctx->esp += 4u;
}

/* Matrix 3x3 row lengths (scale extraction): out[i] = |row_i.xyz|, cdecl, eax = out */
static void accel_5A70D0(X86Ctx *ctx) {
    uint8_t *mem      = vm_arena();
    uint32_t out_addr = vm_arg(ctx, 0u);
    uint32_t m_addr   = vm_arg(ctx, 1u);
    const float *M = (const float *)(mem + m_addr);
    float *O       = (float *)(mem + out_addr);
    float d0 = M[0] * M[0] + M[1] * M[1] + M[2] * M[2];
    float d1 = M[4] * M[4] + M[5] * M[5] + M[6] * M[6];
    float d2 = M[8] * M[8] + M[9] * M[9] + M[10] * M[10];
    O[0] = (d0 > 0.0f) ? sqrtf(d0) : 0.0f;
    O[1] = (d1 > 0.0f) ? sqrtf(d1) : 0.0f;
    O[2] = (d2 > 0.0f) ? sqrtf(d2) : 0.0f;
    vm_ret_cdecl(ctx, out_addr);
}

/* NuMtxSetRotationXYZ(mat4 *out, int32_t *angles3): cdecl; Rx(a0)*Ry(a1)*Rz(a2) */
static void accel_5A7660(X86Ctx *ctx) {
    float *M     = (float *)(vm_arena() + vm_arg(ctx, 0u));
    uint32_t ang = vm_arg(ctx, 1u);
    uint32_t ax  = vm_r32(ang + 0u);
    uint32_t ay  = vm_r32(ang + 4u);
    uint32_t az  = vm_r32(ang + 8u);
    float cx = lb3_trig_sin(ax + 0x4000u), sx = lb3_trig_sin(ax);
    float cy = lb3_trig_sin(ay + 0x4000u), sy = lb3_trig_sin(ay);
    float cz = lb3_trig_sin(az + 0x4000u), sz = lb3_trig_sin(az);
    double sysx = (double)sy * (double)sx;
    double sycx = (double)sy * (double)cx;
    M[0]  = (float)((double)cz * (double)cy);
    M[1]  = (float)((double)sz * (double)cy);
    M[2]  = -sy;
    M[3]  = 0.0f;
    M[4]  = (float)(sysx * (double)cz - (double)sz * (double)cx);
    M[5]  = (float)((double)cz * (double)cx + (double)sz * sysx);
    M[6]  = (float)((double)cy * (double)sx);
    M[7]  = 0.0f;
    M[8]  = (float)((double)sz * (double)sx + (double)cz * sycx);
    M[9]  = (float)((double)sz * sycx - (double)sx * (double)cz);
    M[10] = (float)((double)cy * (double)cx);
    M[11] = 0.0f;
    M[12] = 0.0f;
    M[13] = 0.0f;
    M[14] = 0.0f;
    M[15] = 1.0f;
    ctx->esp += 4u;
}

/* 4x3 affine matrix multiply (column 3 = [0,0,0,1]): thiscall, ret 8, alias-safe */
static void accel_60B8F0(X86Ctx *ctx) {
    uint8_t *mem      = vm_arena();
    uint32_t a_addr   = ctx->ecx;
    uint32_t out_addr = vm_arg(ctx, 0u);
    uint32_t b_addr   = vm_arg(ctx, 1u);
    const float *A = (const float *)(mem + a_addr);
    const float *B = (const float *)(mem + b_addr);
    float *O       = (float *)(mem + out_addr);
#if defined(__aarch64__)
    float32x4_t b0 = vld1q_f32(B + 0);
    float32x4_t b1 = vld1q_f32(B + 4);
    float32x4_t b2 = vld1q_f32(B + 8);
    float32x4_t b3 = vld1q_f32(B + 12);
    float32x4_t a0 = vld1q_f32(A + 0);
    float32x4_t a1 = vld1q_f32(A + 4);
    float32x4_t a2 = vld1q_f32(A + 8);
    float32x4_t a3 = vld1q_f32(A + 12);
    float32x4_t r0 = vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(b0, a0, 0), b1, a0, 1), b2, a0, 2);
    float32x4_t r1 = vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(b0, a1, 0), b1, a1, 1), b2, a1, 2);
    float32x4_t r2 = vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(b0, a2, 0), b1, a2, 1), b2, a2, 2);
    float32x4_t r3 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(b3, b0, a3, 0), b1, a3, 1), b2, a3, 2);
    r0 = vsetq_lane_f32(0.0f, r0, 3);
    r1 = vsetq_lane_f32(0.0f, r1, 3);
    r2 = vsetq_lane_f32(0.0f, r2, 3);
    r3 = vsetq_lane_f32(1.0f, r3, 3);
    vst1q_f32(O + 0,  r0);
    vst1q_f32(O + 4,  r1);
    vst1q_f32(O + 8,  r2);
    vst1q_f32(O + 12, r3);
#else
    float t[16];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++)
            t[4*i+j] = A[4*i+0]*B[j] + A[4*i+1]*B[4+j] + A[4*i+2]*B[8+j];
        t[4*i+3] = 0.0f;
    }
    for (int j = 0; j < 3; j++)
        t[12+j] = A[12]*B[j] + A[13]*B[4+j] + A[14]*B[8+j] + B[12+j];
    t[15] = 1.0f;
    memcpy(O, t, sizeof t);
#endif
    ctx->eax = out_addr;
    ctx->esp += 12u;
}

/* NuAtan2(float y, float x): cdecl, ST(0) */
static void accel_5AA010(X86Ctx *ctx) {
    float y = vm_argf(ctx, 0u);
    float x = vm_argf(ctx, 1u);
    float r;
    if (y == 0.0f) r = (x < 0.0f) ? 3.1415927410125732f : 0.0f;
    else           r = atan2f(y, x);
    vm_fpu_push(ctx, (double)r);
    ctx->esp += 4u;
}

/* NuVecRotateY(out, v, uint16 angle): cdecl, alias-safe */
static void accel_5AA3F0(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    float *O       = (float *)(mem + vm_arg(ctx, 0u));
    const float *V = (const float *)(mem + vm_arg(ctx, 1u));
    uint32_t ang   = vm_arg(ctx, 2u);
    float cs = lb3_trig_sin(ang + 0x4000u);
    float sn = lb3_trig_sin(ang);
    float vx = V[0], vy = V[1], vz = V[2];
    O[0] = vx * cs + vz * sn;
    O[1] = vy;
    O[2] = vz * cs - vx * sn;
    ctx->esp += 4u;
}

/* NuVecNorm(out, v): cdecl, alias-safe, hardware fsqrt */
static void accel_5AA660(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    float *O       = (float *)(mem + vm_arg(ctx, 0u));
    const float *V = (const float *)(mem + vm_arg(ctx, 1u));
    float vx = V[0], vy = V[1], vz = V[2];
    float d2 = vx * vx + vy * vy + vz * vz;
    float inv = (d2 > 0.0f) ? (float)(1.0 / (double)sqrtf(d2)) : 0.0f;
    O[0] = vx * inv;
    O[1] = vy * inv;
    O[2] = vz * inv;
    ctx->esp += 4u;
}

static inline uint8_t lb3_toupper(uint8_t ch) {
    if ((uint8_t)(ch - 0x61u) <= 0x19u || ch >= 0xE0u)
        ch = (uint8_t)(ch - 0x20u);
    return ch;
}

/* NuStrIStr(haystack, needle): case-insensitive substring match */
static void accel_5AEF60(X86Ctx *ctx) {
    uint8_t *mem    = vm_arena();
    uint32_t h_addr = vm_arg(ctx, 0u);
    uint32_t n_addr = vm_arg(ctx, 1u);
    const uint8_t *h0 = (const uint8_t *)(mem + h_addr);
    if (*h0 == 0u) { vm_ret_cdecl(ctx, 0u); return; }
    const uint8_t *n = (const uint8_t *)(mem + n_addr);
    uint8_t n0 = *n;
    if (n0 == 0u) { vm_ret_cdecl(ctx, h_addr); return; }
    uint8_t n0u = lb3_toupper(n0);
    for (const uint8_t *h = h0; *h != 0u; h++) {
        if (lb3_toupper(*h) != n0u) continue;
        size_t i = 1;
        for (;;) {
            uint8_t nc = n[i];
            if (nc == 0u) { vm_ret_cdecl(ctx, h_addr + (uint32_t)(h - h0)); return; }
            uint8_t hc = h[i];
            if (hc == 0u) { vm_ret_cdecl(ctx, 0u); return; }
            if (lb3_toupper(hc) != lb3_toupper(nc)) break;
            i++;
        }
    }
    vm_ret_cdecl(ctx, 0u);
}

/* NuStrICmp(a, b): null-safe case-insensitive compare */
static void accel_5AEFD0(X86Ctx *ctx) {
    uint8_t *mem    = vm_arena();
    uint32_t a_addr = vm_arg(ctx, 0u);
    uint32_t b_addr = vm_arg(ctx, 1u);
    if (!a_addr) { vm_ret_cdecl(ctx, 0xFFFFFFFFu); return; }
    if (!b_addr) { vm_ret_cdecl(ctx, 1u); return; }
    const uint8_t *pa = (const uint8_t *)(mem + a_addr);
    const uint8_t *pb = (const uint8_t *)(mem + b_addr);
    for (;;) {
        uint8_t ca = *pa++;
        uint8_t cb = *pb++;
        if ((uint8_t)(ca - 0x61u) <= 0x19u || ca >= 0xE0u) ca = (uint8_t)(ca - 0x20u);
        if ((uint8_t)(cb - 0x61u) <= 0x19u || cb >= 0xE0u) cb = (uint8_t)(cb - 0x20u);
        if ((int8_t)ca > (int8_t)cb) { vm_ret_cdecl(ctx, 1u); return; }
        if ((int8_t)ca < (int8_t)cb) { vm_ret_cdecl(ctx, 0xFFFFFFFFu); return; }
        if (ca == 0u) { vm_ret_cdecl(ctx, 0u); return; }
    }
}

/* NuStrHashI(s, seed): case-insensitive FNV-1a */
static void accel_5AF1D0(X86Ctx *ctx) {
    uint32_t s_addr = vm_arg(ctx, 0u);
    uint32_t h      = vm_arg(ctx, 1u);
    if (s_addr) {
        const uint8_t *p = (const uint8_t *)(vm_arena() + s_addr);
        uint8_t ch;
        while ((ch = *p++) != 0u) {
            int32_t v = (int8_t)ch;
            if ((uint32_t)(v - 0x61) <= 0x19u) v -= 0x20;
            h = (h * 0x01000193u) ^ (uint32_t)v;
        }
    }
    vm_ret_cdecl(ctx, h);
}

/* NuMemory::GetCurrentManager(): fast path once TLS slot assigned */
static void accel_5C2E80(X86Ctx *ctx) {
    uint32_t self = ctx->ecx;
    uint32_t slot = vm_r32(self + 0x1Cu);
    if (__builtin_expect(slot != 0xFFFFFFFFu, 1)) {
        uint32_t tls_idx = vm_r32(0x1DEB10Cu);
        uint32_t tls_arr = ctx->teb_va ? vm_r32(ctx->teb_va + 0x2Cu) : 0u;
        if (__builtin_expect(tls_arr != 0u, 1)) {
            uint32_t tls_blk = vm_r32(tls_arr + tls_idx * 4u);
            if (__builtin_expect(tls_blk != 0u, 1)) {
                uint32_t mgr_tbl = vm_r32(tls_blk + 0x8u);
                uint32_t mgr = mgr_tbl ? vm_r32(mgr_tbl + slot * 4u + 0x28u) : 0u;
                if (!mgr) mgr = vm_r32(self + 0x8u);
                ctx->eax = mgr;
                ctx->esp += 4u;
                return;
            }
        }
    }
    if (s_orig_5C2E80) {
        s_orig_5C2E80(ctx);
    } else {
        vm_panic("accel_5C2E80: missing fallback function");
    }
}

/* NuMemory::GetInstance(): fast path once initialized */
static void accel_5C5870(X86Ctx *ctx) {
    uint32_t inst = vm_r32(0x1C52974u);
    if (__builtin_expect(inst != 0u, 1)) {
        ctx->eax = inst;
        ctx->esp += 4u;
        return;
    }
    if (s_orig_5C5870) {
        s_orig_5C5870(ctx);
    } else {
        vm_panic("accel_5C5870: missing fallback function");
    }
}

/* Skeletal animation helpers (0x614AA0, 0x6144D0, 0x614740, 0x614B60) */
static inline float lb3_614AA0(uint32_t anim, float t) {
    uint32_t nframes = vm_r16(anim + 6u);
    if (nframes == 1u) return 0.0f;
    if (vm_r8(anim + 0x13u) & 0x80u) {
        t = (float)((double)t - (double)vm_rf32(anim + 0x4Cu));
        t = (float)((double)t * (double)vm_rf32(anim + 0x48u));
    } else {
        int32_t start_f = (int16_t)vm_r16(anim + 0x0Eu);
        uint32_t span = vm_r16(anim + 0x0Au);
        t = (float)((double)t - (double)start_f);
        t = (float)((double)t * (double)(int32_t)(nframes - 1u));
        if (span > 1u)
            t = (float)((double)t / (double)(int32_t)(span - 1u));
    }
    if (t < 0.0f) return 0.0f;
    float max_f = (float)(int32_t)(nframes - 1u);
    if (t > max_f) return max_f;
    return t;
}

static inline float lb3_6144D0(uint32_t sub, uint32_t scale_ptr, uint32_t stride,
                               uint32_t ptr, float frac) {
    static const double kInv4095 = 1.0 / 4095.0;
    if (sub > 3u) return 0.0f;
    float sc  = vm_rf32(scale_ptr);
    float off = vm_rf32(scale_ptr + 4u);
    uint32_t k0 = vm_r16(ptr);
    uint32_t k1 = vm_r16(ptr + stride);
    if (sub < 3u) {
        uint32_t a, b;
        if (sub == 0u) {
            a = vm_r16(ptr + 2u) & 0xFFFu;
            b = vm_r16(ptr + 4u) & 0xFFFu;
        } else if (sub == 1u) {
            a = vm_r16(ptr + 4u) & 0xFFFu;
            b = vm_r16(ptr + 6u) & 0xFFFu;
        } else {
            uint32_t w6 = vm_r16(ptr + 6u);
            a = w6 & 0xFFFu;
            b = (uint32_t)(vm_r8(ptr + 5u) & 0xF0u)
              | (uint32_t)(vm_r16(ptr + 2u) >> 12)
              | ((w6 >> 4) & 0xF00u);
        }
        float w = (float)(((double)(int32_t)(b - a) * (double)frac + (double)(int32_t)a) * kInv4095);
        double v = (double)w * (double)(int32_t)(k1 - k0) + (double)(int32_t)k0;
        return (float)(v * (double)sc + (double)off);
    } else {
        uint32_t a3 = (uint32_t)((((vm_r16(ptr + 6u) & 0xF00Fu) | (uint32_t)vm_r8(ptr + 3u)) >> 4)
                               | ((uint32_t)vm_r8(ptr + 5u) & 0xF0u));
        float v3 = (float)((double)(int32_t)a3 * (double)(int32_t)(k1 - k0) * kInv4095 + (double)(int32_t)k0);
        if (frac == 0.0f)
            return (float)((double)sc * (double)v3 + (double)off);
        uint32_t k2 = vm_r16(ptr + stride * 2u);
        uint32_t an = vm_r16(ptr + stride + 2u) & 0xFFFu;
        float vn = (float)((double)(int32_t)(k2 - k1) * (double)(int32_t)an * kInv4095 + (double)(int32_t)k1);
        double v = ((double)vn - (double)v3) * (double)frac + (double)v3;
        return (float)(v * (double)sc + (double)off);
    }
}

static inline float lb3_614740(uint32_t ptr, uint32_t scale_ptr, uint32_t stride,
                               uint32_t sub, float frac) {
    static const double kInv63 = 0.01587301678955555;
    uint32_t w0 = vm_r32(ptr);
    uint32_t w1 = vm_r32(ptr + stride);
    float k0 = (float)(int32_t)(w0 & 0xFFu);
    float k1 = (float)(int32_t)(w1 & 0xFFu);
    uint32_t shift = sub * 6u;
    uint32_t q0 = ((w0 >> 8) >> shift) & 0x3Fu;
    float f0 = (float)((double)(int32_t)q0 * kInv63);
    float sc  = vm_rf32(scale_ptr);
    float off = vm_rf32(scale_ptr + 4u);
    if (frac == 0.0f) {
        double v = ((double)k1 - (double)k0) * (double)f0 + (double)k0;
        return (float)(v * (double)sc + (double)off);
    }
    if ((int32_t)sub < 3) {
        uint32_t q1 = ((w0 >> 8) >> (shift + 6u)) & 0x3Fu;
        float f1 = (float)((double)(int32_t)q1 * kInv63);
        float fl = (float)(((double)f1 - (double)f0) * (double)frac + (double)f0);
        double v = ((double)k1 - (double)k0) * (double)fl + (double)k0;
        return (float)(v * (double)sc + (double)off);
    } else {
        float v0 = (float)(((double)k1 - (double)k0) * (double)f0 + (double)k0);
        float k2 = (float)(int32_t)vm_r8(ptr + stride * 2u);
        uint32_t qn = (w1 >> 8) & 0x3Fu;
        float fn = (float)((double)(int32_t)qn * kInv63);
        float v1 = (float)(((double)k2 - (double)k1) * (double)fn + (double)k1);
        double v = ((double)v1 - (double)v0) * (double)frac + (double)v0;
        return (float)(v * (double)sc + (double)off);
    }
}

static void accel_614AA0(X86Ctx *ctx) {
    float r = lb3_614AA0(ctx->eax, vm_argf(ctx, 0u));
    vm_fpu_push(ctx, (double)r);
    ctx->esp += 4u;
}

static void accel_6144D0(X86Ctx *ctx) {
    float r = lb3_6144D0(ctx->eax, ctx->edx, ctx->esi, vm_arg(ctx, 0u), vm_argf(ctx, 1u));
    vm_fpu_push(ctx, (double)r);
    ctx->esp += 4u;
}

static void accel_614740(X86Ctx *ctx) {
    float r = lb3_614740(ctx->esi, ctx->edi, vm_arg(ctx, 1u), vm_arg(ctx, 0u), vm_argf(ctx, 2u));
    vm_fpu_push(ctx, (double)r);
    ctx->esp += 4u;
}

static void accel_614B60(X86Ctx *ctx) {
    static const uint8_t kDataStep[14]  = {3, 4, 0, 3, 4, 3, 4, 8, 4, 8, 4, 16, 0, 0};
    static const uint8_t kScaleStep[14] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,  0, 0};

    uint32_t anim     = vm_arg(ctx, 0u);
    float    in_time  = vm_argf(ctx, 1u);
    uint32_t out_buf  = vm_arg(ctx, 2u);
    int32_t  node_idx = (int32_t)vm_arg(ctx, 3u);
    uint32_t mask_ptr = vm_arg(ctx, 4u);

    int32_t num_nodes = (int32_t)vm_r16(anim + 4u);
    int32_t num_ch    = (int32_t)vm_r16(anim + 0xCu);
    if (node_idx >= num_nodes) {
        ctx->esp += 4u;
        return;
    }

    float t;
    if (vm_r8(0x1C6DA54u) != 0u && vm_r8(anim + 0x10u) != 0u) {
        t = (float)(int32_t)(vm_r16(anim + 6u) + vm_r8(anim + 0x10u) - 4u);
    } else {
        t = lb3_614AA0(anim, in_time);
    }

    uint8_t flags12 = vm_r8(anim + 0x12u);
    uint32_t ptr_scale, ptr_const, ptr_types, ptr_data;
    if (flags12 & 4u) {
        uint32_t p = vm_r32(anim + 0x28u);
        ptr_scale = vm_r32(p + 0u);
        ptr_const = vm_r32(p + 4u);
        ptr_types = vm_r32(p + 8u);
        ptr_data  = vm_r32(p + 12u);
    } else if (flags12 & 1u) {
        ptr_scale = vm_r32(anim + 0x24u);
        ptr_const = vm_r32(anim + 0x28u);
        ptr_types = vm_r32(anim + 0x2Cu);
        ptr_data  = vm_r32(anim + 0x30u);
    } else {
        ptr_scale = anim + vm_r32(anim + 0x24u);
        ptr_const = anim + vm_r32(anim + 0x28u);
        ptr_types = anim + vm_r32(anim + 0x2Cu);
        ptr_data  = anim + vm_r32(anim + 0x30u);
    }

    int32_t frame_i = (int32_t)trunc((double)t);
    float frac = (float)((double)t - (double)frame_i);
    uint32_t sub = (uint32_t)frame_i & 3u;
    int32_t blk = frame_i / 4;
    uint32_t stride = vm_r16(anim + 8u);

    uint32_t flag_ptr  = ptr_types + (uint32_t)(num_nodes * num_ch) * 2u;
    uint32_t const_hi  = ptr_const + (uint32_t)vm_r8(anim + 0x11u) * 2u;
    uint8_t  flags13   = vm_r8(anim + 0x13u);
    uint32_t f32_tbl   = (flags13 & 0x10u) ? (((const_hi + 3u) & ~3u) - 0x40u) : 0u;
    uint32_t u16_tbl   = const_hi - 0x20u;
    uint8_t  packed    = (flags13 >> 5) & 1u;

    ptr_data += (uint32_t)((int32_t)stride * blk);

    if (node_idx > 0 && num_ch > 0) {
        int32_t skip = node_idx * num_ch;
        const uint16_t *tp = (const uint16_t *)(vm_arena() + ptr_types);
        if (packed) {
            for (int32_t i = 0; i < skip; i++) {
                uint32_t ty = tp[i] & 0x7FFFu;
                if (ty < 14u) {
                    ptr_data  += kDataStep[ty];
                    ptr_scale += (uint32_t)kScaleStep[ty] * 8u;
                }
            }
        } else {
            for (int32_t i = 0; i < skip; i++) {
                uint32_t ty = tp[i];
                if (ty < 14u) {
                    ptr_data  += kDataStep[ty];
                    ptr_scale += (uint32_t)kScaleStep[ty] * 8u;
                }
            }
            flag_ptr += (uint32_t)skip;
        }
        ptr_types += (uint32_t)skip * 2u;
    }

    if (num_ch > 0) {
        float scale20 = vm_rf32(anim + 0x20u);
        float off1c   = vm_rf32(anim + 0x1Cu);
        uint32_t out  = out_buf;
        for (int32_t ch = 0; ch < num_ch; ch++, out += 4u) {
            uint32_t ty = vm_r16(ptr_types);
            ptr_types += 2u;
            uint32_t snap;
            if (packed) {
                snap = ty & 0x8000u;
                ty  &= 0x7FFFu;
            } else {
                snap = vm_r8(flag_ptr++) & 1u;
            }
            if (mask_ptr != 0u) {
                if (ch == (int32_t)(int8_t)vm_r8(mask_ptr)) {
                    mask_ptr++;
                } else {
                    if (ty == 6u)       { ptr_data += 4u;  ptr_scale += 8u; }
                    else if (ty == 7u)  { ptr_data += 8u;  ptr_scale += 8u; }
                    else if (ty == 8u || ty == 10u) { ptr_data += 4u; }
                    else if (ty == 11u) { ptr_data += 16u; }
                    continue;
                }
            }
            float cf = snap ? 0.0f : frac;
            switch (ty) {
            case 6u:
                vm_wf32(out, lb3_614740(ptr_data, ptr_scale, stride, sub, cf));
                ptr_data  += 4u;
                ptr_scale += 8u;
                break;
            case 7u:
                vm_wf32(out, lb3_6144D0(sub, ptr_scale, stride, ptr_data, cf));
                ptr_data  += 8u;
                ptr_scale += 8u;
                break;
            case 8u:
                vm_wf32(out, (float)(int32_t)(int16_t)vm_r16(ptr_const + (uint32_t)vm_r8(ptr_data + sub) * 2u));
                ptr_data += 4u;
                break;
            case 10u: {
                uint32_t a = ptr_const + (uint32_t)vm_r8(ptr_data + sub) * 2u;
                vm_w32(out, (((uint32_t)(int16_t)vm_r16(a)) << 16) | (uint32_t)vm_r16(a + 2u));
                ptr_data += 4u;
                break;
            }
            case 11u: {
                float v0 = vm_rf32(ptr_data + sub * 4u);
                float v1 = (sub == 3u) ? vm_rf32(ptr_data + stride) : vm_rf32(ptr_data + sub * 4u + 4u);
                vm_wf32(out, (float)(((double)v1 - (double)v0) * (double)cf + (double)v0));
                ptr_data += 16u;
                break;
            }
            case 14u:
                vm_wf32(out, 0.0f);
                break;
            case 15u:
                vm_wf32(out, 1.0f);
                break;
            default:
                if (packed) {
                    vm_wf32(out, (float)((double)scale20 * (double)(int32_t)ty + (double)off1c));
                } else if (f32_tbl != 0u) {
                    vm_wf32(out, vm_rf32(f32_tbl + ty * 4u));
                } else {
                    vm_wf32(out, (float)((double)(int32_t)vm_r16(u16_tbl + ty * 2u) * (double)scale20 + (double)off1c));
                }
                break;
            }
        }
    }
    ctx->esp += 4u;
}

/* Unpack 16 u8s / 255.0 via ARM64 NEON + update header & call 0x006C7D20 (thiscall, ret 28) */
static void accel_62DF10(X86Ctx *ctx) {
    uint8_t *mem  = vm_arena();
    uint32_t ecx  = ctx->ecx;
    uint32_t esp  = ctx->esp;
    uint8_t  flag = vm_r8(esp + 4u);
    float    f1   = vm_rf32(esp + 8u);
    float    f2   = vm_rf32(esp + 12u);
    float    f3   = vm_rf32(esp + 16u);
    float    f4   = vm_rf32(esp + 20u);
    float    f5   = vm_rf32(esp + 24u);
    uint32_t src  = vm_r32(esp + 28u);
    vm_wf32(ecx + 0x0Cu, f1);
    vm_wf32(ecx + 0x10u, f2);
    vm_wf32(ecx + 0x14u, f3);
    vm_wf32(ecx + 0x18u, f4);
    if (src != 0u) {
        const uint8_t *s = (const uint8_t *)(mem + src);
        float *dst = (float *)(mem + ecx + 0x1Cu);
#if defined(__aarch64__)
        uint8x16_t b = vld1q_u8(s);
        uint16x8_t lo16 = vmovl_u8(vget_low_u8(b));
        uint16x8_t hi16 = vmovl_u8(vget_high_u8(b));
        float32x4_t inv = vdupq_n_f32(1.0f / 255.0f);
        vst1q_f32(dst + 0,  vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(lo16))),  inv));
        vst1q_f32(dst + 4,  vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(lo16))), inv));
        vst1q_f32(dst + 8,  vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(hi16))),  inv));
        vst1q_f32(dst + 12, vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(hi16))), inv));
#else
        for (int i = 0; i < 16; i++) dst[i] = (float)((double)s[i] / 255.0);
#endif
    }
    vm_w8(ecx + 0xB0u, (uint8_t)(vm_r8(ecx + 0xB0u) | flag));
    vm_wf32(ecx + 0x9Cu, (f5 >= 0.0f) ? f5 : f4);
    ctx->ecx = ecx;
    ctx->esp = esp - 4u;
    vm_w32(ctx->esp, 0x0062E083u);
    if (s_fn_6C7D20) {
        s_fn_6C7D20(ctx);
    } else {
        vm_icall(ctx, 0x006C7D20u);
    }
    ctx->esp = esp + 32u;
}

/* Bitset128::WithBit(out, src, bit_ptr): cdecl, eax = out */
static void accel_7FD910(X86Ctx *ctx) {
    uint32_t out = vm_arg(ctx, 0u);
    uint32_t src = vm_arg(ctx, 1u);
    uint32_t bp  = vm_arg(ctx, 2u);
    uint32_t w0 = vm_r32(src + 0u);
    uint32_t w1 = vm_r32(src + 4u);
    uint32_t w2 = vm_r32(src + 8u);
    uint32_t w3 = vm_r32(src + 12u);
    vm_w32(out + 0u,  w0);
    vm_w32(out + 4u,  w1);
    vm_w32(out + 8u,  w2);
    vm_w32(out + 12u, w3);
    uint32_t b = vm_r32(bp);
    uint32_t a = out + (b >> 5) * 4u;
    vm_w32(a, vm_r32(a) | (1u << (b & 31u)));
    vm_ret_cdecl(ctx, out);
}

/* GetPtr(): thiscall, eax = *(uint32_t*)this */
static void accel_8BFB70(X86Ctx *ctx) {
    ctx->eax = vm_r32(ctx->ecx);
    ctx->esp += 4u;
}

/* GetObjData(): thiscall */
static void accel_A22BD0(X86Ctx *ctx) {
    uint32_t ecx = ctx->ecx;
    ctx->eax = (vm_r32(ecx + 0x168u) == vm_r32(ecx + 0x2FCu))
               ? (vm_r32(ecx + 0x164u) + 0x9Cu)
               : 0x1DA12D8u;
    ctx->esp += 4u;
}

/* Stripped profiler no-op */
static void accel_F07900(X86Ctx *ctx) {
    ctx->esp += 4u;
}

/* Native ARM64 C float libvorbis mdct_backward (0x01121C80, BSD-3-Clause Xiph.org algorithm). */
static inline void vorbis_mdct_bf8(float *x) {
    float r0 = x[6] + x[2];
    float r1 = x[6] - x[2];
    float r2 = x[4] + x[0];
    float r3 = x[4] - x[0];
    x[6] = r0 + r2;
    x[4] = r0 - r2;
    r0 = x[5] - x[1];
    r2 = x[7] - x[3];
    x[0] = r1 + r0;
    x[2] = r1 - r0;
    r0 = x[5] + x[1];
    r1 = x[7] + x[3];
    x[3] = r2 + r3;
    x[1] = r2 - r3;
    x[7] = r1 + r0;
    x[5] = r1 - r0;
}

static inline void vorbis_mdct_bf16(float *x) {
    const float cPI2_8 = 0.70710678118654752441f;
    float r0 = x[1] - x[9];
    float r1 = x[0] - x[8];
    x[8] += x[0];
    x[9] += x[1];
    x[0] = (r0 + r1) * cPI2_8;
    x[1] = (r0 - r1) * cPI2_8;

    r0 = x[3] - x[11];
    r1 = x[10] - x[2];
    x[10] += x[2];
    x[11] += x[3];
    x[2] = r0;
    x[3] = r1;

    r0 = x[12] - x[4];
    r1 = x[13] - x[5];
    x[12] += x[4];
    x[13] += x[5];
    x[4] = (r0 - r1) * cPI2_8;
    x[5] = (r0 + r1) * cPI2_8;

    r0 = x[14] - x[6];
    r1 = x[15] - x[7];
    x[14] += x[6];
    x[15] += x[7];
    x[6] = r0;
    x[7] = r1;

    vorbis_mdct_bf8(x);
    vorbis_mdct_bf8(x + 8);
}

static void vorbis_mdct_bf32(float *x) {
    const float cPI1_8 = 0.92387953251128675613f;
    const float cPI2_8 = 0.70710678118654752441f;
    const float cPI3_8 = 0.38268343236508977175f;
    float r0, r1;

    r0 = x[30] - x[14]; r1 = x[31] - x[15];
    x[30] += x[14];     x[31] += x[15];
    x[14] = r0;         x[15] = r1;

    r0 = x[28] - x[12]; r1 = x[29] - x[13];
    x[28] += x[12];     x[29] += x[13];
    x[12] = r0 * cPI1_8 - r1 * cPI3_8;
    x[13] = r0 * cPI3_8 + r1 * cPI1_8;

    r0 = x[26] - x[10]; r1 = x[27] - x[11];
    x[26] += x[10];     x[27] += x[11];
    x[10] = (r0 - r1) * cPI2_8;
    x[11] = (r0 + r1) * cPI2_8;

    r0 = x[24] - x[8];  r1 = x[25] - x[9];
    x[24] += x[8];      x[25] += x[9];
    x[8]  = r0 * cPI3_8 - r1 * cPI1_8;
    x[9]  = r1 * cPI3_8 + r0 * cPI1_8;

    r0 = x[22] - x[6];  r1 = x[7] - x[23];
    x[22] += x[6];      x[23] += x[7];
    x[6]  = r1;         x[7]  = r0;

    r0 = x[4] - x[20];  r1 = x[5] - x[21];
    x[20] += x[4];      x[21] += x[5];
    x[4]  = r1 * cPI1_8 + r0 * cPI3_8;
    x[5]  = r1 * cPI3_8 - r0 * cPI1_8;

    r0 = x[2] - x[18];  r1 = x[3] - x[19];
    x[18] += x[2];      x[19] += x[3];
    x[2]  = (r1 + r0) * cPI2_8;
    x[3]  = (r1 - r0) * cPI2_8;

    r0 = x[0] - x[16];  r1 = x[1] - x[17];
    x[16] += x[0];      x[17] += x[1];
    x[0]  = r1 * cPI3_8 + r0 * cPI1_8;
    x[1]  = r1 * cPI1_8 - r0 * cPI3_8;

    vorbis_mdct_bf16(x);
    vorbis_mdct_bf16(x + 16);
}

static void vorbis_mdct_bf_first(const float *T, float *x, int points) {
    float *x1 = x + points - 8;
    float *x2 = x + (points >> 1) - 8;
    do {
        float r0 = x1[6] - x2[6], r1 = x1[7] - x2[7];
        x1[6] += x2[6]; x1[7] += x2[7];
        x2[6] = r1 * T[1] + r0 * T[0];
        x2[7] = r1 * T[0] - r0 * T[1];

        r0 = x1[4] - x2[4]; r1 = x1[5] - x2[5];
        x1[4] += x2[4]; x1[5] += x2[5];
        x2[4] = r1 * T[5] + r0 * T[4];
        x2[5] = r1 * T[4] - r0 * T[5];

        r0 = x1[2] - x2[2]; r1 = x1[3] - x2[3];
        x1[2] += x2[2]; x1[3] += x2[3];
        x2[2] = r1 * T[9] + r0 * T[8];
        x2[3] = r1 * T[8] - r0 * T[9];

        r0 = x1[0] - x2[0]; r1 = x1[1] - x2[1];
        x1[0] += x2[0]; x1[1] += x2[1];
        x2[0] = r1 * T[13] + r0 * T[12];
        x2[1] = r1 * T[12] - r0 * T[13];

        x1 -= 8; x2 -= 8; T += 16;
    } while (x2 >= x);
}

static void vorbis_mdct_bf_generic(const float *T, float *x, int points, int trigint) {
    float *x1 = x + points - 8;
    float *x2 = x + (points >> 1) - 8;
    do {
        float r0 = x1[6] - x2[6], r1 = x1[7] - x2[7];
        x1[6] += x2[6]; x1[7] += x2[7];
        x2[6] = r1 * T[1] + r0 * T[0];
        x2[7] = r1 * T[0] - r0 * T[1];
        T += trigint;

        r0 = x1[4] - x2[4]; r1 = x1[5] - x2[5];
        x1[4] += x2[4]; x1[5] += x2[5];
        x2[4] = r1 * T[1] + r0 * T[0];
        x2[5] = r1 * T[0] - r0 * T[1];
        T += trigint;

        r0 = x1[2] - x2[2]; r1 = x1[3] - x2[3];
        x1[2] += x2[2]; x1[3] += x2[3];
        x2[2] = r1 * T[1] + r0 * T[0];
        x2[3] = r1 * T[0] - r0 * T[1];
        T += trigint;

        r0 = x1[0] - x2[0]; r1 = x1[1] - x2[1];
        x1[0] += x2[0]; x1[1] += x2[1];
        x2[0] = r1 * T[1] + r0 * T[0];
        x2[1] = r1 * T[0] - r0 * T[1];
        T += trigint;

        x1 -= 8; x2 -= 8;
    } while (x2 >= x);
}

static void accel_1121C80(X86Ctx *ctx) {
    uint8_t *mem       = vm_arena();
    uint32_t init_addr = vm_arg(ctx, 0u);
    uint32_t in_addr   = vm_arg(ctx, 1u);
    uint32_t out_addr  = vm_arg(ctx, 2u);
    int n     = (int)vm_r32(init_addr + 0x00u);
    int log2n = (int)vm_r32(init_addr + 0x04u);
    if (__builtin_expect(n < 64 || (n & 31) != 0, 0)) {
        if (s_orig_1121C80) {
            s_orig_1121C80(ctx);
        } else {
            vm_panic("accel_1121C80: missing fallback function");
        }
        return;
    }
    const float *trig   = (const float *)(mem + vm_r32(init_addr + 0x08u));
    const int   *bitrev = (const int   *)(mem + vm_r32(init_addr + 0x0Cu));
    const float *in     = (const float *)(mem + in_addr);
    float       *out    = (float       *)(mem + out_addr);

    int n2 = n >> 1;
    int n4 = n >> 2;

    /* 1. Pre-rotate */
    const float *iX = in + n2 - 7;
    float       *oX = out + n2 + n4;
    const float *T  = trig + n4;
    do {
        oX -= 4;
        oX[0] = -iX[2] * T[3] - iX[0] * T[2];
        oX[1] =  iX[0] * T[3] - iX[2] * T[2];
        oX[2] = -iX[6] * T[1] - iX[4] * T[0];
        oX[3] =  iX[4] * T[1] - iX[6] * T[0];
        iX -= 8;
        T  += 4;
    } while (iX >= in);

    iX = in + n2 - 8;
    oX = out + n2 + n4;
    T  = trig + n4;
    do {
        T -= 4;
        oX[0] =  iX[4] * T[3] + iX[6] * T[2];
        oX[1] =  iX[4] * T[2] - iX[6] * T[3];
        oX[2] =  iX[0] * T[1] + iX[2] * T[0];
        oX[3] =  iX[0] * T[0] - iX[2] * T[1];
        iX -= 8;
        oX += 4;
    } while (iX >= in);

    /* 2. Butterflies */
    float *x = out + n2;
    int stages = log2n - 5;
    if (--stages > 0) vorbis_mdct_bf_first(trig, x, n2);
    for (int i = 1; --stages > 0; i++) {
        int step = n2 >> i;
        int trigint = 4 << i;
        for (int j = 0; j < (1 << i); j++)
            vorbis_mdct_bf_generic(trig, x + step * j, step, trigint);
    }
    for (int j = 0; j < n2; j += 32)
        vorbis_mdct_bf32(x + j);

    /* 3. Bit-reverse */
    const int   *bit = bitrev;
    float       *w0  = out;
    float       *w1  = out + n2;
    const float *x0  = w1;
    T = trig + n;
    do {
        const float *a = x0 + bit[0];
        const float *b = x0 + bit[1];
        float r0 = a[1] - b[1];
        float r1 = a[0] + b[0];
        float r2 = r1 * T[0] + r0 * T[1];
        float r3 = r1 * T[1] - r0 * T[0];
        w1 -= 4;
        r0 = 0.5f * (a[1] + b[1]);
        r1 = 0.5f * (a[0] - b[0]);
        w0[0] = r0 + r2;
        w1[2] = r0 - r2;
        w0[1] = r1 + r3;
        w1[3] = r3 - r1;

        a = x0 + bit[2];
        b = x0 + bit[3];
        r0 = a[1] - b[1];
        r1 = a[0] + b[0];
        r2 = r1 * T[2] + r0 * T[3];
        r3 = r1 * T[3] - r0 * T[2];
        r0 = 0.5f * (a[1] + b[1]);
        r1 = 0.5f * (a[0] - b[0]);
        w0[2] = r0 + r2;
        w1[0] = r0 - r2;
        w0[3] = r1 + r3;
        w1[1] = r3 - r1;

        T   += 4;
        bit += 4;
        w0  += 4;
    } while (w0 < w1);

    /* 4. Post-rotate */
    float *oX1 = out + n2 + n4;
    float *oX2 = out + n2 + n4;
    float *iXf = out;
    T = trig + n2;
    do {
        oX1 -= 4;
        oX1[3] =  iXf[0] * T[1] - iXf[1] * T[0];
        oX2[0] = -(iXf[0] * T[0] + iXf[1] * T[1]);
        oX1[2] =  iXf[2] * T[3] - iXf[3] * T[2];
        oX2[1] = -(iXf[2] * T[2] + iXf[3] * T[3]);
        oX1[1] =  iXf[4] * T[5] - iXf[5] * T[4];
        oX2[2] = -(iXf[4] * T[4] + iXf[5] * T[5]);
        oX1[0] =  iXf[6] * T[7] - iXf[7] * T[6];
        oX2[3] = -(iXf[6] * T[6] + iXf[7] * T[7]);
        oX2 += 4;
        iXf += 8;
        T   += 8;
    } while (iXf < oX1);

    /* 5. Unfold */
    iXf = out + n2 + n4;
    oX1 = out + n4;
    oX2 = oX1;
    do {
        oX1 -= 4;
        iXf -= 4;
        oX2[0] = -(oX1[3] = iXf[3]);
        oX2[1] = -(oX1[2] = iXf[2]);
        oX2[2] = -(oX1[1] = iXf[1]);
        oX2[3] = -(oX1[0] = iXf[0]);
        oX2 += 4;
    } while (oX2 < iXf);

    iXf = out + n2 + n4;
    oX1 = out + n2 + n4;
    oX2 = out + n2;
    do {
        oX1 -= 4;
        oX1[0] = iXf[3];
        oX1[1] = iXf[2];
        oX1[2] = iXf[1];
        oX1[3] = iXf[0];
        iXf += 4;
    } while (oX1 > oX2);

    ctx->esp += 4u;
}

/* _CIsqrt(): replaces ST(0) with hardware fsqrt(ST(0)) */
static void accel_1136A30(X86Ctx *ctx) {
    double v = vm_fpu_get(ctx, 0);
    if (__builtin_expect(v >= 0.0 && isfinite(v), 1)) {
        vm_fpu_set(ctx, 0, sqrt(v));
        ctx->esp += 4u;
        return;
    }
    if (s_orig_1136A30) {
        s_orig_1136A30(ctx);
    } else {
        vm_panic("accel_1136A30: missing fallback function");
    }
}

/* _ftol2_sse(): converts ST(0) -> int32 eax and pops x87 stack */
static void accel_1136CF0(X86Ctx *ctx) {
    if (__builtin_expect(vm_r32(0x1DEC780u) != 0u, 1)) {
        double v = vm_fpu_pop(ctx);
        ctx->eax = (uint32_t)(int32_t)trunc(v);
        ctx->esp += 4u;
        return;
    }
    if (s_orig_1136CF0) {
        s_orig_1136CF0(ctx);
    } else {
        vm_panic("accel_1136CF0: missing fallback function");
    }
}

/* __security_check_cookie: preserves eax */
static void accel_1136D9B(X86Ctx *ctx) {
    if (__builtin_expect(ctx->ecx == vm_r32(0x0190A488u), 1)) {
        ctx->esp += 4u;
        return;
    }
    if (s_orig_1136D9B) {
        s_orig_1136D9B(ctx);
    } else {
        vm_panic("accel_1136D9B: missing fallback function");
    }
}

static void accel_1137370(X86Ctx *ctx) {
    uint32_t dst = vm_arg(ctx, 0u);
    uint32_t val = vm_arg(ctx, 1u);
    uint32_t n   = vm_arg(ctx, 2u);
    if (n) memset(vm_arena() + dst, (int)(val & 0xFFu), n);
    vm_ret_cdecl(ctx, dst);
}

/* _allmul(uint64_t a, uint64_t b), stdcall ret 16 */
static void accel_11373F0(X86Ctx *ctx) {
    uint64_t a = (uint64_t)vm_arg(ctx, 0u) | ((uint64_t)vm_arg(ctx, 1u) << 32);
    uint64_t b = (uint64_t)vm_arg(ctx, 2u) | ((uint64_t)vm_arg(ctx, 3u) << 32);
    uint64_t r = a * b;
    ctx->eax = (uint32_t)r;
    ctx->edx = (uint32_t)(r >> 32);
    ctx->esp += 20u;
}

/* Scene-graph recursive visibility/dirty propagation (0x011752C0, thiscall ret 8) */
static uint8_t lb3_11752C0_rec(X86Ctx *ctx, uint32_t node, uint32_t arg0, uint32_t arg1) {
    uint32_t flags = vm_r32(node + 0x94u);
    if ((flags & 0x20001u) != 1u) {
        uint32_t ch = vm_r32(node + 0x9Cu);
        while (ch != 0u) {
            vm_w32(ch + 0x94u, vm_r32(ch + 0x94u) & ~2u);
            ch = vm_r32(ch + 0xA0u);
        }
        vm_w32(node + 0x94u, flags & ~2u);
        return 0u;
    }
    uint8_t frame_id = (uint8_t)vm_r32(0x1C5299Cu);
    if (vm_r8(node + 0xB0u) != frame_id) {
        flags &= ~2u;
        vm_w32(node + 0x94u, flags);
        vm_w8(node + 0xB0u, frame_id);
    }
    uint8_t dirty = (uint8_t)((flags >> 1) & 1u);
    uint32_t ch = vm_r32(node + 0x9Cu);
    while (ch != 0u) {
        uint32_t next = vm_r32(ch + 0xA0u);
        uint32_t fn   = vm_r32(vm_r32(ch) + 4u);
        if (__builtin_expect(fn == 0x11752C0u, 1)) {
            dirty |= lb3_11752C0_rec(ctx, ch, arg0, arg1);
        } else {
            uint32_t esp = ctx->esp - 12u;
            vm_w32(esp + 8u, arg1);
            vm_w32(esp + 4u, arg0);
            vm_w32(esp + 0u, 0x1175323u);
            ctx->esp = esp;
            ctx->ecx = ch;
            vm_icall(ctx, fn);
            dirty |= (uint8_t)ctx->eax;
        }
        ch = next;
    }
    if (dirty != 0u) vm_w32(node + 0x94u, vm_r32(node + 0x94u) |  2u);
    else             vm_w32(node + 0x94u, vm_r32(node + 0x94u) & ~2u);
    return dirty;
}

static void accel_11752C0(X86Ctx *ctx) {
    uint32_t node = ctx->ecx;
    uint32_t esp  = ctx->esp;
    uint32_t arg0 = vm_r32(esp + 4u);
    uint32_t arg1 = vm_r32(esp + 8u);
    uint8_t dirty = lb3_11752C0_rec(ctx, node, arg0, arg1);
    ctx->eax = (ctx->eax & 0xFFFFFF00u) | (uint32_t)dirty;
    ctx->esp = esp + 12u;
}

/* Float fabsf(float x) [cdecl, ST(0)] */
static void accel_D58D70(X86Ctx *ctx) {
    uint32_t esp = ctx->esp;
    float x = vm_rf32(esp + 4u);
    float v = (x < 0.0f) ? -x : x;
    vm_wf32(esp + 4u, v);
    vm_fpu_push(ctx, (double)v);
    ctx->esp = esp + 4u;
}

/* 4-lane SSE ray-AABB slab intersection [cdecl] */
static void accel_10E4D80(X86Ctx *ctx) {
    uint8_t *mem   = vm_arena();
    uint32_t esp   = ctx->esp;
    uint32_t out_a = vm_r32(esp + 4u);
    uint32_t min_a = vm_r32(esp + 8u);
    uint32_t max_a = vm_r32(esp + 12u);
    uint32_t org_a = vm_r32(esp + 16u);
    uint32_t dir_a = vm_r32(esp + 20u);
    if (__builtin_expect(!(vm_r8(0x1C413A0u) & 1u), 0)) {
        vm_w32(0x1C413A0u, vm_r32(0x1C413A0u) | 1u);
        memcpy(mem + 0x1C41390u, mem + 0x15F46A0u, 16);
    }
#if defined(__aarch64__)
    float32x4_t one = vld1q_f32((const float *)(mem + 0x15F4570u));
    float32x4_t dir = vld1q_f32((const float *)(mem + dir_a));
    float32x4_t org = vld1q_f32((const float *)(mem + org_a));
    float32x4_t bmn = vld1q_f32((const float *)(mem + min_a));
    float32x4_t bmx = vld1q_f32((const float *)(mem + max_a));
    float32x4_t inv = vdivq_f32(one, dir);
    float32x4_t t0  = vmulq_f32(vsubq_f32(bmn, org), inv);
    float32x4_t t1  = vmulq_f32(vsubq_f32(bmx, org), inv);
    float32x4_t lo  = vbslq_f32(vcltq_f32(t0, t1), t0, t1);
    float32x4_t hi  = vbslq_f32(vcgtq_f32(t0, t1), t0, t1);
    float32x4_t lo1 = vdupq_laneq_f32(lo, 1);
    float32x4_t hi1 = vdupq_laneq_f32(hi, 1);
    float32x4_t m3  = vbslq_f32(vcgtq_f32(lo1, lo), lo1, lo);
    float32x4_t m2  = vbslq_f32(vcltq_f32(hi1, hi), hi1, hi);
    float32x4_t lo2 = vdupq_laneq_f32(lo, 2);
    float32x4_t hi2 = vdupq_laneq_f32(hi, 2);
    lo = vbslq_f32(vcgtq_f32(lo2, m3), lo2, m3);
    hi = vbslq_f32(vcltq_f32(hi2, m2), hi2, m2);
    float32x4_t zero = vdupq_n_f32(0.0f);
    lo = vbslq_f32(vcgtq_f32(zero, lo), zero, lo);
    uint32x4_t miss = vcltq_f32(zero, vsubq_f32(lo, hi));
    float32x4_t mv  = vld1q_f32((const float *)(mem + 0x1C41390u));
    vst1q_f32((float *)(mem + out_a), vbslq_f32(miss, mv, lo));
#else
    const float *one = (const float *)(mem + 0x15F4570u);
    const float *dir = (const float *)(mem + dir_a);
    const float *org = (const float *)(mem + org_a);
    const float *bmn = (const float *)(mem + min_a);
    const float *bmx = (const float *)(mem + max_a);
    const float *mv  = (const float *)(mem + 0x1C41390u);
    float lo[4], hi[4], m3[4], m2[4], out[4];
    for (int k = 0; k < 4; k++) {
        float inv = one[k] / dir[k];
        float a = (bmn[k] - org[k]) * inv, b = (bmx[k] - org[k]) * inv;
        lo[k] = a < b ? a : b;
        hi[k] = a > b ? a : b;
    }
    for (int k = 0; k < 4; k++) {
        m3[k] = lo[1] > lo[k] ? lo[1] : lo[k];
        m2[k] = hi[1] < hi[k] ? hi[1] : hi[k];
    }
    for (int k = 0; k < 4; k++) {
        float l = lo[2] > m3[k] ? lo[2] : m3[k];
        float h = hi[2] < m2[k] ? hi[2] : m2[k];
        l = 0.0f > l ? 0.0f : l;
        out[k] = (0.0f < (l - h)) ? mv[k] : l;
    }
    memcpy(mem + out_a, out, 16);
#endif
    vm_ret_cdecl(ctx, out_a);
}

/* 8-corner SOA AABB frustum/occluder plane test [thiscall ret 12] */
static void accel_639850(X86Ctx *ctx) {
#if defined(__aarch64__)
    uint8_t *mem  = vm_arena();
    uint32_t esp  = ctx->esp;
    uint32_t box0 = vm_r32(esp + 4u);
    uint32_t box1 = vm_r32(esp + 8u);
    uint32_t idx  = vm_r32(esp + 12u);
    uint32_t slot = vm_r32(0x1C6ECF4u);
    uint32_t arr  = vm_r32(ctx->ecx + slot * 4u + 0x6E0u);
    if (__builtin_expect(arr == 0u, 0)) {
        if (s_orig_639850) {
            s_orig_639850(ctx);
            return;
        }
        vm_panic("accel_639850: missing fallback function");
    }
    uint32_t obj  = vm_r32(arr + idx * 4u);
    uint32_t n0   = vm_r32(obj + 0x230u);
    uint32_t n1   = vm_r32(obj + 0x234u);
    uint32_t ret  = 1u;
    if (n0 != 0u || n1 != 0u) {
        const float *B = (const float *)(mem + box0);
        const float *A = (const float *)(mem + box1);
        float32x4_t b0 = vld1q_f32(B + 0),  b1 = vld1q_f32(B + 4);
        float32x4_t b2 = vld1q_f32(B + 8),  b3 = vld1q_f32(B + 12);
        float32x4_t a0 = vld1q_f32(A + 0),  a1 = vld1q_f32(A + 4);
        float32x4_t a2 = vld1q_f32(A + 8),  a3 = vld1q_f32(A + 12);
        uint32x4_t  c5 = vld1q_u32((const uint32_t *)(mem + 0x14D4200u));
        float32x4_t z  = vdupq_n_f32(0.0f);
        if (n0 != 0u) {
            const float *pl = (const float *)(mem + obj + 0x170u);
            for (uint32_t i = 0; i < n0; i++, pl += 4) {
                float32x4_t p  = vld1q_f32(pl);
                float32x4_t d0 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(b0, p, 0), b1, p, 1), b2, p, 2), b3, p, 3);
                float32x4_t d1 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(a0, p, 0), a1, p, 1), a2, p, 2), a3, p, 3);
                float32x4_t m1 = vreinterpretq_f32_u32(vandq_u32(vcltq_f32(z, d1), c5));
                float32x4_t m0 = vreinterpretq_f32_u32(vandq_u32(vcltq_f32(z, d0), c5));
                if (vmaxvq_u32(vcltq_f32(z, vaddq_f32(m1, m0))) == 0u) {
                    ctx->eax = 0u;
                    ctx->esp = esp + 16u;
                    return;
                }
                if (vminvq_u32(vcltq_f32(z, vmulq_f32(m1, m0))) == 0u)
                    ret = 2u;
            }
            if (ret == 2u) {
                ctx->eax = 2u;
                ctx->esp = esp + 16u;
                return;
            }
        }
        if (n1 != 0u) {
            const float *pl = (const float *)(mem + obj + ((n0 + 0x17u) << 4));
            uint32_t occ = 0u;
            for (uint32_t i = 0; i < n1; i++, pl += 4) {
                float32x4_t p  = vld1q_f32(pl);
                float32x4_t d0 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(b0, p, 0), b1, p, 1), b2, p, 2), b3, p, 3);
                float32x4_t d1 = vfmaq_laneq_f32(vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(a0, p, 0), a1, p, 1), a2, p, 2), a3, p, 3);
                float32x4_t m1 = vreinterpretq_f32_u32(vandq_u32(vcltq_f32(z, d1), c5));
                float32x4_t m0 = vreinterpretq_f32_u32(vandq_u32(vcltq_f32(z, d0), c5));
                if (vminvq_u32(vcltq_f32(z, vmulq_f32(m1, m0))) == 0u) {
                    uint32_t any = vmaxvq_u32(vcltq_f32(z, vaddq_f32(m1, m0))) != 0u;
                    ctx->eax = any + 1u;
                    ctx->esp = esp + 16u;
                    return;
                }
                occ++;
            }
            if ((int32_t)n1 > 0 && occ == n1) ret = 0u;
        }
    }
    ctx->eax = ret;
    ctx->esp = esp + 16u;
#else
    if (s_orig_639850) {
        s_orig_639850(ctx);
    } else {
        vm_panic("accel_639850: missing fallback function");
    }
#endif
}

/* libogg oggpack_look / oggpack_adv + libvorbis vorbis_book_decodevv_add */
static inline int32_t lb3_oggpack_look(uint32_t b, int32_t bits) {
    if (b == 0u || (uint32_t)bits > 32u) return -1;
    uint32_t mask    = vm_r32(0x1633B00u + (uint32_t)bits * 4u);
    int32_t  endbyte = (int32_t)vm_r32(b + 0x0u);
    int32_t  endbit  = (int32_t)vm_r32(b + 0x4u);
    uint32_t ptr     = vm_r32(b + 0xCu);
    int32_t  storage = (int32_t)vm_r32(b + 0x10u);
    if (endbyte < 0 || endbit < 0 || endbit >= 8 || ptr == 0u) return -1;
    int32_t  total   = bits + endbit;
    if (__builtin_expect(endbyte < storage - 8, 1)) {
        uint64_t w = vm_r64(ptr);
        return (int32_t)(((uint32_t)(w >> endbit)) & mask);
    }
    if (endbyte >= storage - 4) {
        if (endbyte > storage - ((total + 7) >> 3)) return -1;
        if (!total) return 0;
    }
    uint32_t ret = (uint32_t)vm_r8(ptr) >> (endbit & 31);
    if (total > 8) {
        ret |= (uint32_t)vm_r8(ptr + 1u) << (8 - endbit);
        if (total > 16) {
            ret |= (uint32_t)vm_r8(ptr + 2u) << (16 - endbit);
            if (total > 24) {
                ret |= (uint32_t)vm_r8(ptr + 3u) << (24 - endbit);
                if (total > 32 && endbit)
                    ret |= (uint32_t)vm_r8(ptr + 4u) << (32 - endbit);
            }
        }
    }
    return (int32_t)(ret & mask);
}

static inline void lb3_oggpack_adv(uint32_t b, int32_t bits) {
    int32_t endbyte = (int32_t)vm_r32(b + 0x0u);
    int32_t endbit  = (int32_t)vm_r32(b + 0x4u);
    int32_t storage = (int32_t)vm_r32(b + 0x10u);
    int32_t total   = bits + endbit;
    if (__builtin_expect(endbyte > storage - ((total + 7) >> 3), 0)) {
        vm_w32(b + 0xCu, 0u);
        vm_w32(b + 0x4u, 1u);
        vm_w32(b + 0x0u, (uint32_t)storage);
        return;
    }
    int32_t adv = total / 8;
    vm_w32(b + 0xCu, vm_r32(b + 0xCu) + (uint32_t)adv);
    vm_w32(b + 0x0u, (uint32_t)(endbyte + adv));
    vm_w32(b + 0x4u, (uint32_t)(total & 7));
}

static void accel_117C880(X86Ctx *ctx) {
    vm_ret_cdecl(ctx, (uint32_t)lb3_oggpack_look(vm_arg(ctx, 0u), (int32_t)vm_arg(ctx, 1u)));
}

static void accel_117C940(X86Ctx *ctx) {
    lb3_oggpack_adv(vm_arg(ctx, 0u), (int32_t)vm_arg(ctx, 1u));
    ctx->esp += 4u;
}

/* Shared libvorbis decode_packed_entry_number(codebook *book, oggpack_buffer *b) */
static inline int32_t lb3_vorbis_decode_packed_entry(uint32_t book, uint32_t b) {
    uint8_t *mem         = vm_arena();
    int32_t  used_entries = (int32_t)vm_r32(book + 0x8u);
    uint32_t clist_va     = vm_r32(book + 0x14u);
    uint32_t clens_va     = vm_r32(book + 0x1Cu);
    uint32_t ftab_va      = vm_r32(book + 0x20u);
    int32_t  ftablen      = (int32_t)vm_r32(book + 0x24u);
    int32_t  maxlen       = (int32_t)vm_r32(book + 0x28u);
    if (used_entries <= 0 || !clist_va || !clens_va || !ftab_va) return -1;

    const uint32_t *clist = (const uint32_t *)(mem + clist_va);
    const int8_t   *clens = (const int8_t *)(mem + clens_va);
    const uint32_t *ftab  = (const uint32_t *)(mem + ftab_va);

    int32_t lo, hi;
    int32_t lok = lb3_oggpack_look(b, ftablen);
    if (lok >= 0) {
        uint32_t entry = ftab[(uint32_t)lok];
        if (!(entry & 0x80000000u)) {
            if (entry == 0u || entry - 1u >= (uint32_t)used_entries) return -1;
            lb3_oggpack_adv(b, clens[entry - 1u]);
            return (int32_t)entry - 1;
        }
        lo = (int32_t)((entry >> 15) & 0x7FFFu);
        hi = used_entries - (int32_t)(entry & 0x7FFFu);
        if (lo < 0 || lo >= used_entries || hi <= lo || hi > used_entries) return -1;
    } else {
        lo = 0;
        hi = used_entries;
    }

    int32_t read = maxlen;
    lok = lb3_oggpack_look(b, read);
    while (lok < 0 && read > 1) lok = lb3_oggpack_look(b, --read);
    if (lok < 0) return -1;

    uint32_t tw = lb3_bitreverse32((uint32_t)lok);
    while (hi - lo > 1) {
        int32_t p = (hi - lo) >> 1;
        if (tw < clist[lo + p]) hi -= p;
        else                    lo += p;
    }
    if (lo < 0 || lo >= used_entries) return -1;
    int32_t len = clens[lo];
    if (len > read) {
        lb3_oggpack_adv(b, read);
        return -1;
    }
    lb3_oggpack_adv(b, len);
    return lo;
}

/* libvorbis decode_packed_entry_number(codebook *book, oggpack_buffer *b): cdecl */
static void accel_111E100(X86Ctx *ctx) {
    uint32_t book = vm_arg(ctx, 0u);
    uint32_t b    = vm_arg(ctx, 1u);
    if (!book || !b) {
        vm_ret_cdecl(ctx, ~0u);
        return;
    }
    int32_t res = lb3_vorbis_decode_packed_entry(book, b);
    vm_ret_cdecl(ctx, (uint32_t)res);
}

/* libvorbis vorbis_book_decodev_add(codebook *book, float *a, oggpack_buffer *b, int n): cdecl */
static void accel_111E520(X86Ctx *ctx) {
    uint8_t *mem  = vm_arena();
    uint32_t book = vm_arg(ctx, 0u);
    uint32_t a_va = vm_arg(ctx, 1u);
    uint32_t b    = vm_arg(ctx, 2u);
    int32_t  n    = (int32_t)vm_arg(ctx, 3u);

    if (!book || !b || !a_va) {
        vm_ret_cdecl(ctx, ~0u);
        return;
    }
    int32_t used_entries = (int32_t)vm_r32(book + 0x8u);
    if (used_entries <= 0 || n <= 0) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    int32_t  dim      = (int32_t)vm_r32(book + 0x0u);
    uint32_t vlist_va = vm_r32(book + 0x10u);
    if (dim <= 0 || !vlist_va) {
        vm_ret_cdecl(ctx, ~0u);
        return;
    }
    const float *vlist = (const float *)(mem + vlist_va);
    float       *a     = (float *)(mem + a_va);

    int32_t i = 0;
    while (i < n) {
        int32_t entry = lb3_vorbis_decode_packed_entry(book, b);
        if (entry < 0) {
            vm_ret_cdecl(ctx, ~0u);
            return;
        }
        const float *t = vlist + (ptrdiff_t)entry * dim;
        for (int32_t j = 0; j < dim; j++) {
            a[i++] += t[j];
        }
    }
    vm_ret_cdecl(ctx, 0u);
}

/* libvorbisfile ov_read_filter(vf, buffer, length, bigendianp, word, sgned, bitstream, filter, param):
 * cdecl. Accelerates float32 PCM -> interleaved int16/uint16/int8/uint8 with ARM64 NEON
 * vcvtnq_s32_f32 + vqmovn_s32 + vst2_s16. */
static void accel_1111E30(X86Ctx *ctx) {
    uint32_t orig_esp    = ctx->esp;
    uint32_t vf_va       = vm_arg(ctx, 0u);
    uint32_t buf_va      = vm_arg(ctx, 1u);
    int32_t  length      = (int32_t)vm_arg(ctx, 2u);
    int32_t  bigendianp  = (int32_t)vm_arg(ctx, 3u);
    int32_t  word        = (int32_t)vm_arg(ctx, 4u);
    int32_t  sgned       = (int32_t)vm_arg(ctx, 5u);
    uint32_t bitstream_va = vm_arg(ctx, 6u);
    uint32_t filter_va   = vm_arg(ctx, 7u);
    uint32_t filter_param = vm_arg(ctx, 8u);

    if ((int32_t)vm_r32(vf_va + 0x58u) < 2) {
        vm_ret_cdecl(ctx, 0xFFFFFF7Du); /* OV_EINVAL */
        return;
    }

    /* Scratch guest stack slot for float **pcm output of vorbis_synthesis_pcmout */
    ctx->esp -= 8u;
    uint32_t pcm_ptr_va = ctx->esp;
    int32_t  samples    = 0;

    for (;;) {
        if (vm_r32(vf_va + 0x58u) == 4u) {
            vm_push32(ctx, pcm_ptr_va);
            vm_push32(ctx, vf_va + 0x1E0u);
            vm_push32(ctx, VM_SENTINEL_RET);
            s_fn_11140F0(ctx);
            ctx->esp += 8u;
            samples = (int32_t)ctx->eax;
            if (samples != 0) break;
        }
        /* sub_01110840 takes vf in EAX + 3 stack args (0, 1, 1) */
        vm_push32(ctx, 1u);
        vm_push32(ctx, 1u);
        vm_push32(ctx, 0u);
        ctx->eax = vf_va;
        vm_push32(ctx, VM_SENTINEL_RET);
        s_fn_1110840(ctx);
        ctx->esp += 12u;
        int32_t ret = (int32_t)ctx->eax;
        if (ret == -2) {
            ctx->esp = orig_esp;
            vm_ret_cdecl(ctx, 0u);
            return;
        }
        if (ret <= 0) {
            ctx->esp = orig_esp;
            vm_ret_cdecl(ctx, (uint32_t)ret);
            return;
        }
    }

    if (samples <= 0) {
        ctx->esp = orig_esp;
        vm_ret_cdecl(ctx, (uint32_t)samples);
        return;
    }

    uint32_t vi_va = vm_r32(vf_va + 0x48u);
    if (vm_r32(vf_va + 0x4u) != 0u && (int32_t)vm_r32(vf_va + 0x58u) >= 3) {
        vi_va += vm_r32(vf_va + 0x60u) << 5;
    }
    int32_t channels = (int32_t)vm_r32(vi_va + 0x4u);
    int32_t frame_bytes = channels * word;
    int32_t max_samples = (frame_bytes > 0) ? (length / frame_bytes) : 0;
    if (samples > max_samples) samples = max_samples;
    if (samples <= 0) {
        ctx->esp = orig_esp;
        vm_ret_cdecl(ctx, 0xFFFFFF7Du); /* OV_EINVAL */
        return;
    }

    uint32_t pcm_arr_va = vm_r32(pcm_ptr_va);
    if (filter_va != 0u) {
        uint32_t fargs[4] = { pcm_arr_va, (uint32_t)channels, (uint32_t)samples, filter_param };
        (void)vm_call_guest_cdecl(ctx, filter_va, 4, fargs);
    }

    uint8_t *mem = vm_arena();
    if (word == 1) {
        int32_t off = sgned ? 0 : 128;
        uint8_t *out = mem + buf_va;
        for (int32_t j = 0; j < samples; j++) {
            for (int32_t c = 0; c < channels; c++) {
                const float *ch = (const float *)(mem + vm_r32(pcm_arr_va + (uint32_t)c * 4u));
                int32_t v = (int32_t)lrint((double)ch[j] * 128.0);
                if (v > 127) v = 127;
                else if (v < -128) v = -128;
                *out++ = (uint8_t)(v + off);
            }
        }
    } else if (bigendianp == 0 && sgned != 0) {
        /* Hot path: 16-bit signed little-endian PCM */
        int16_t *out = (int16_t *)(mem + buf_va);
        if (channels == 2) {
            const float *ch0 = (const float *)(mem + vm_r32(pcm_arr_va + 0u));
            const float *ch1 = (const float *)(mem + vm_r32(pcm_arr_va + 4u));
            int32_t j = 0;
#if defined(__aarch64__)
            float32x4_t scale = vdupq_n_f32(32768.0f);
            for (; j + 4 <= samples; j += 4) {
                int32x4_t i0 = vcvtnq_s32_f32(vmulq_f32(vld1q_f32(ch0 + j), scale));
                int32x4_t i1 = vcvtnq_s32_f32(vmulq_f32(vld1q_f32(ch1 + j), scale));
                int16x4x2_t st;
                st.val[0] = vqmovn_s32(i0);
                st.val[1] = vqmovn_s32(i1);
                vst2_s16(out + j * 2, st);
            }
#endif
            for (; j < samples; j++) {
                int32_t v0 = (int32_t)lrint((double)ch0[j] * 32768.0);
                if (v0 > 32767) v0 = 32767; else if (v0 < -32768) v0 = -32768;
                int32_t v1 = (int32_t)lrint((double)ch1[j] * 32768.0);
                if (v1 > 32767) v1 = 32767; else if (v1 < -32768) v1 = -32768;
                out[j * 2 + 0] = (int16_t)v0;
                out[j * 2 + 1] = (int16_t)v1;
            }
        } else if (channels == 1) {
            const float *ch0 = (const float *)(mem + vm_r32(pcm_arr_va + 0u));
            int32_t j = 0;
#if defined(__aarch64__)
            float32x4_t scale = vdupq_n_f32(32768.0f);
            for (; j + 4 <= samples; j += 4) {
                int32x4_t i0 = vcvtnq_s32_f32(vmulq_f32(vld1q_f32(ch0 + j), scale));
                vst1_s16(out + j, vqmovn_s32(i0));
            }
#endif
            for (; j < samples; j++) {
                int32_t v0 = (int32_t)lrint((double)ch0[j] * 32768.0);
                if (v0 > 32767) v0 = 32767; else if (v0 < -32768) v0 = -32768;
                out[j] = (int16_t)v0;
            }
        } else {
            for (int32_t c = 0; c < channels; c++) {
                const float *ch = (const float *)(mem + vm_r32(pcm_arr_va + (uint32_t)c * 4u));
                int16_t *dst = out + c;
                for (int32_t j = 0; j < samples; j++) {
                    int32_t v = (int32_t)lrint((double)ch[j] * 32768.0);
                    if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
                    *dst = (int16_t)v;
                    dst += channels;
                }
            }
        }
    } else if (bigendianp == 0) {
        /* 16-bit unsigned little-endian PCM */
        uint16_t *out = (uint16_t *)(mem + buf_va);
        for (int32_t c = 0; c < channels; c++) {
            const float *ch = (const float *)(mem + vm_r32(pcm_arr_va + (uint32_t)c * 4u));
            uint16_t *dst = out + c;
            for (int32_t j = 0; j < samples; j++) {
                int32_t v = (int32_t)lrint((double)ch[j] * 32768.0);
                if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
                *dst = (uint16_t)(v + 32768);
                dst += channels;
            }
        }
    } else {
        /* 16-bit big-endian PCM */
        int32_t off = sgned ? 0 : 32768;
        uint8_t *out = mem + buf_va;
        for (int32_t j = 0; j < samples; j++) {
            for (int32_t c = 0; c < channels; c++) {
                const float *ch = (const float *)(mem + vm_r32(pcm_arr_va + (uint32_t)c * 4u));
                int32_t v = (int32_t)lrint((double)ch[j] * 32768.0);
                if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
                int32_t val = v + off;
                out[0] = (uint8_t)(val >> 8);
                out[1] = (uint8_t)(val & 0xFF);
                out += 2;
            }
        }
    }

    /* Advance Vorbis synthesis buffer and update 64-bit pcm_offset */
    vm_push32(ctx, (uint32_t)samples);
    vm_push32(ctx, vf_va + 0x1E0u);
    vm_push32(ctx, VM_SENTINEL_RET);
    s_fn_1114140(ctx);
    ctx->esp += 8u;

    vm_push32(ctx, vm_r32(vf_va + 0x48u));
    vm_push32(ctx, VM_SENTINEL_RET);
    s_fn_1113240(ctx);
    ctx->esp += 4u;

    uint32_t shift = ctx->eax & 31u;
    int64_t  delta = (int64_t)(int32_t)((uint32_t)samples << shift);
    vm_w64(vf_va + 0x50u, vm_r64(vf_va + 0x50u) + (uint64_t)delta);

    if (bitstream_va != 0u) {
        vm_w32(bitstream_va, vm_r32(vf_va + 0x60u));
    }

    ctx->esp = orig_esp;
    vm_ret_cdecl(ctx, (uint32_t)(frame_bytes * samples));
}

static void accel_111E860(X86Ctx *ctx) {
    uint8_t *mem    = vm_arena();
    uint32_t book   = vm_arg(ctx, 0u);
    uint32_t a      = vm_arg(ctx, 1u);
    int32_t  offset = (int32_t)vm_arg(ctx, 2u);
    int32_t  ch     = (int32_t)vm_arg(ctx, 3u);
    uint32_t b      = vm_arg(ctx, 4u);
    int32_t  n      = (int32_t)vm_arg(ctx, 5u);

    if (book == 0u || b == 0u) {
        vm_ret_cdecl(ctx, ~0u);
        return;
    }

    int32_t dim          = (int32_t)vm_r32(book + 0x0u);
    int32_t used_entries = (int32_t)vm_r32(book + 0x8u);
    if (used_entries <= 0 || ch <= 0 || dim <= 0) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }
    int32_t i   = offset / ch;
    int32_t end = (offset + n) / ch;
    if (i < 0 || i >= end) {
        vm_ret_cdecl(ctx, 0u);
        return;
    }

    uint32_t vlist_va = vm_r32(book + 0x10u);
    uint32_t clist_va = vm_r32(book + 0x14u);
    uint32_t clens_va = vm_r32(book + 0x1Cu);
    uint32_t ftab_va  = vm_r32(book + 0x20u);
    if (vlist_va == 0u || clist_va == 0u || clens_va == 0u || ftab_va == 0u || a == 0u) {
        vm_ret_cdecl(ctx, ~0u);
        return;
    }

    const float    *vlist = (const float *)(mem + vlist_va);
    const uint32_t *clist = (const uint32_t *)(mem + clist_va);
    const int8_t   *clens = (const int8_t *)(mem + clens_va);
    const uint32_t *ftab  = (const uint32_t *)(mem + ftab_va);
    int32_t  ftablen      = (int32_t)vm_r32(book + 0x24u);
    int32_t  maxlen       = (int32_t)vm_r32(book + 0x28u);
    int32_t  chptr        = 0;

    while (i < end) {
        int32_t idx;
        int32_t lok = lb3_oggpack_look(b, ftablen);
        if (lok >= 0) {
            uint32_t entry = ftab[(uint32_t)lok];
            if (!(entry & 0x80000000u)) {
                if (entry == 0u || entry - 1u >= (uint32_t)used_entries) {
                    vm_ret_cdecl(ctx, ~0u);
                    return;
                }
                lb3_oggpack_adv(b, clens[entry - 1u]);
                idx = (int32_t)entry - 1;
                goto have_idx;
            }
            int32_t lo = (int32_t)((entry >> 15) & 0x7FFFu);
            int32_t hi = used_entries - (int32_t)(entry & 0x7FFFu);
            if (lo < 0 || lo >= used_entries || hi <= lo || hi > used_entries) {
                vm_ret_cdecl(ctx, ~0u);
                return;
            }
            int32_t read = maxlen;
            lok = lb3_oggpack_look(b, read);
            while (lok < 0 && read > 1) lok = lb3_oggpack_look(b, --read);
            if (lok < 0) { vm_ret_cdecl(ctx, ~0u); return; }
            uint32_t tw = lb3_bitreverse32((uint32_t)lok);
            while (hi - lo > 1) {
                int32_t p = (hi - lo) >> 1;
                if (tw < clist[lo + p]) hi -= p;
                else                    lo += p;
            }
            if (lo < 0 || lo >= used_entries) { vm_ret_cdecl(ctx, ~0u); return; }
            int32_t len = clens[lo];
            if (len > read) { lb3_oggpack_adv(b, read); vm_ret_cdecl(ctx, ~0u); return; }
            lb3_oggpack_adv(b, len);
            idx = lo;
        } else {
            int32_t lo = 0, hi = used_entries, read = maxlen;
            lok = lb3_oggpack_look(b, read);
            while (lok < 0 && read > 1) lok = lb3_oggpack_look(b, --read);
            if (lok < 0) { vm_ret_cdecl(ctx, ~0u); return; }
            uint32_t tw = lb3_bitreverse32((uint32_t)lok);
            while (hi - lo > 1) {
                int32_t p = (hi - lo) >> 1;
                if (tw < clist[lo + p]) hi -= p;
                else                    lo += p;
            }
            if (lo < 0 || lo >= used_entries) { vm_ret_cdecl(ctx, ~0u); return; }
            int32_t len = clens[lo];
            if (len > read) { lb3_oggpack_adv(b, read); vm_ret_cdecl(ctx, ~0u); return; }
            lb3_oggpack_adv(b, len);
            idx = lo;
        }
    have_idx:
        if (idx < 0 || idx >= used_entries) { vm_ret_cdecl(ctx, ~0u); return; }
        const float *t = vlist + (ptrdiff_t)idx * dim;
        for (int32_t j = 0; j < dim && i < end; j++) {
            uint32_t chbuf_va = vm_r32(a + (uint32_t)chptr * 4u);
            if (chbuf_va == 0u) { vm_ret_cdecl(ctx, ~0u); return; }
            float *chbuf = (float *)(mem + chbuf_va);
            chbuf[i] += t[j];
            if (++chptr == ch) { chptr = 0; i++; }
        }
    }
    vm_ret_cdecl(ctx, 0u);
}

/* _aulldiv(uint64_t a, uint64_t b), stdcall ret 16 */
static void accel_1137430(X86Ctx *ctx) {
    uint64_t a = (uint64_t)vm_arg(ctx, 0u) | ((uint64_t)vm_arg(ctx, 1u) << 32);
    uint64_t b = (uint64_t)vm_arg(ctx, 2u) | ((uint64_t)vm_arg(ctx, 3u) << 32);
    uint64_t q = b ? (a / b) : 0u;
    ctx->eax = (uint32_t)q;
    ctx->edx = (uint32_t)(q >> 32);
    ctx->esp += 20u;
}

static void accel_1137520(X86Ctx *ctx) {
    uint32_t dst = vm_arg(ctx, 0u);
    uint32_t src = vm_arg(ctx, 1u);
    uint32_t n   = vm_arg(ctx, 2u);
    if (n) memmove(vm_arena() + dst, vm_arena() + src, n);
    vm_ret_cdecl(ctx, dst);
}

static void accel_1138520(X86Ctx *ctx) {
    uint32_t dst = vm_arg(ctx, 0u);
    uint32_t src = vm_arg(ctx, 1u);
    uint32_t n   = vm_arg(ctx, 2u);
    if (n) memmove(vm_arena() + dst, vm_arena() + src, n);
    vm_ret_cdecl(ctx, dst);
}

static void accel_9167A0(X86Ctx *ctx) {
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
    uint8_t *mem   = vm_arena();
    const float *n  = (const float *)(mem + vm_arg(ctx, 0u));
    const float *p0 = (const float *)(mem + vm_arg(ctx, 1u));
    const float *p1 = (const float *)(mem + vm_arg(ctx, 2u));
    const float *p2 = (const float *)(mem + vm_arg(ctx, 3u));

    /* Strict non-FMA orientation predicate: ((p1 - p0) x (p2 - p0)) . n.
     * Disabling FP contraction preserves exact anti-symmetry orient(u,v) == -orient(v,u)
     * required by navmesh triangle walking (sub_0092AB50) and funnel smoothing. */
    float ux = (float)((double)p1[0] - (double)p0[0]);
    float uy = (float)((double)p1[1] - (double)p0[1]);
    float uz = (float)((double)p1[2] - (double)p0[2]);
    float vx = (float)((double)p2[0] - (double)p0[0]);
    float vy = (float)((double)p2[1] - (double)p0[1]);
    float vz = (float)((double)p2[2] - (double)p0[2]);

    double t0 = (double)uy * (double)vz;
    double t1 = (double)uz * (double)vy;
    float cx  = (float)(t0 - t1);

    double t2 = (double)uz * (double)vx;
    double t3 = (double)ux * (double)vz;
    float cy  = (float)(t2 - t3);

    double t4 = (double)ux * (double)vy;
    double t5 = (double)uy * (double)vx;
    float cz  = (float)(t4 - t5);

    double d0 = (double)n[1] * (double)cy;
    double d1 = (double)n[0] * (double)cx;
    double d2 = (double)n[2] * (double)cz;
    float res = (float)((d0 + d1) + d2);

    vm_fpu_push(ctx, (double)res);
    ctx->esp += 4u;
}

static void accel_1138C30(X86Ctx *ctx) {
    uint32_t dst = vm_arg(ctx, 0u);
    uint32_t src = vm_arg(ctx, 1u);
    uint32_t n   = vm_arg(ctx, 2u);
    if (n) strncpy((char *)(vm_arena() + dst), (const char *)(vm_arena() + src), n);
    vm_ret_cdecl(ctx, dst);
}

/* Linker --wrap original lifted entrypoints for the 7 fallback-chained accels */
extern void __real_sub_005C2E80(X86Ctx *ctx);
extern void __real_sub_005C5870(X86Ctx *ctx);
extern void __real_sub_00639850(X86Ctx *ctx);
extern void __real_sub_01121C80(X86Ctx *ctx);
extern void __real_sub_01136A30(X86Ctx *ctx);
extern void __real_sub_01136CF0(X86Ctx *ctx);
extern void __real_sub_01136D9B(X86Ctx *ctx);

/* Linker --wrap trampolines intercepting direct sub_<VA>(ctx) calls in lb3game */
#define DEFINE_ACCEL_WRAP(hex8, fn) \
    void __wrap_sub_##hex8(X86Ctx *ctx) { fn(ctx); }

DEFINE_ACCEL_WRAP(0040B400, accel_40B400)
DEFINE_ACCEL_WRAP(004B1260, accel_4B1260)
DEFINE_ACCEL_WRAP(005A3230, accel_5A3230)
DEFINE_ACCEL_WRAP(005A47C0, accel_5A47C0)
DEFINE_ACCEL_WRAP(005A5470, accel_5A5470)
DEFINE_ACCEL_WRAP(005A54B0, accel_5A54B0)
DEFINE_ACCEL_WRAP(005A54F0, accel_5A54F0)
DEFINE_ACCEL_WRAP(005A5580, accel_5A5580)
DEFINE_ACCEL_WRAP(005A5A50, accel_5A5A50)
DEFINE_ACCEL_WRAP(005A5D00, accel_5A5D00)
DEFINE_ACCEL_WRAP(005A5E00, accel_5A5E00)
DEFINE_ACCEL_WRAP(005A5E30, accel_5A5E30)
DEFINE_ACCEL_WRAP(005A5E60, accel_5A5E60)
DEFINE_ACCEL_WRAP(005A5F50, accel_5A5F50)
DEFINE_ACCEL_WRAP(005A60B0, accel_5A60B0)
DEFINE_ACCEL_WRAP(005A63D0, accel_5A63D0)
DEFINE_ACCEL_WRAP(005A65B0, accel_5A65B0)
DEFINE_ACCEL_WRAP(005A6880, accel_5A6880)
DEFINE_ACCEL_WRAP(005A69A0, accel_5A69A0)
DEFINE_ACCEL_WRAP(005A6A60, accel_5A6A60)
DEFINE_ACCEL_WRAP(005A6AB0, accel_5A6AB0)
DEFINE_ACCEL_WRAP(005A70D0, accel_5A70D0)
DEFINE_ACCEL_WRAP(005A7660, accel_5A7660)
DEFINE_ACCEL_WRAP(005AA010, accel_5AA010)
DEFINE_ACCEL_WRAP(005AA3F0, accel_5AA3F0)
DEFINE_ACCEL_WRAP(005AA660, accel_5AA660)
DEFINE_ACCEL_WRAP(005AEF60, accel_5AEF60)
DEFINE_ACCEL_WRAP(005AEFD0, accel_5AEFD0)
DEFINE_ACCEL_WRAP(005AF1D0, accel_5AF1D0)
DEFINE_ACCEL_WRAP(005C2E80, accel_5C2E80)
DEFINE_ACCEL_WRAP(005C5870, accel_5C5870)
DEFINE_ACCEL_WRAP(0060B8F0, accel_60B8F0)
DEFINE_ACCEL_WRAP(006144D0, accel_6144D0)
DEFINE_ACCEL_WRAP(00614740, accel_614740)
DEFINE_ACCEL_WRAP(00614AA0, accel_614AA0)
DEFINE_ACCEL_WRAP(00614B60, accel_614B60)
DEFINE_ACCEL_WRAP(0062DF10, accel_62DF10)
DEFINE_ACCEL_WRAP(00639850, accel_639850)
DEFINE_ACCEL_WRAP(007FD910, accel_7FD910)
DEFINE_ACCEL_WRAP(008BFB70, accel_8BFB70)
DEFINE_ACCEL_WRAP(009167A0, accel_9167A0)
DEFINE_ACCEL_WRAP(00A22BD0, accel_A22BD0)
DEFINE_ACCEL_WRAP(00D58D70, accel_D58D70)
DEFINE_ACCEL_WRAP(00F07900, accel_F07900)
DEFINE_ACCEL_WRAP(010E4D80, accel_10E4D80)
DEFINE_ACCEL_WRAP(01111E30, accel_1111E30)
DEFINE_ACCEL_WRAP(0111E100, accel_111E100)
DEFINE_ACCEL_WRAP(0111E520, accel_111E520)
DEFINE_ACCEL_WRAP(0111E860, accel_111E860)
DEFINE_ACCEL_WRAP(01121C80, accel_1121C80)
DEFINE_ACCEL_WRAP(01136A30, accel_1136A30)
DEFINE_ACCEL_WRAP(01136CF0, accel_1136CF0)
DEFINE_ACCEL_WRAP(01136D9B, accel_1136D9B)
DEFINE_ACCEL_WRAP(01137370, accel_1137370)
DEFINE_ACCEL_WRAP(011373F0, accel_11373F0)
DEFINE_ACCEL_WRAP(01137430, accel_1137430)
DEFINE_ACCEL_WRAP(01137520, accel_1137520)
DEFINE_ACCEL_WRAP(01138520, accel_1138520)
DEFINE_ACCEL_WRAP(01138C30, accel_1138C30)
DEFINE_ACCEL_WRAP(011752C0, accel_11752C0)
DEFINE_ACCEL_WRAP(0117C880, accel_117C880)
DEFINE_ACCEL_WRAP(0117C940, accel_117C940)

void vm_register_native_accels(void) {
    /* Bind original lifted functions via linker __real_ symbols before overriding */
    s_orig_5C2E80  = __real_sub_005C2E80;
    s_orig_5C5870  = __real_sub_005C5870;
    s_orig_639850  = __real_sub_00639850;
    s_orig_1121C80 = __real_sub_01121C80;
    s_orig_1136A30 = __real_sub_01136A30;
    s_orig_1136CF0 = __real_sub_01136CF0;
    s_orig_1136D9B = __real_sub_01136D9B;
    s_fn_6C7D20    = vm_dispatch_lookup(0x006C7D20u);
    s_fn_1110840   = vm_dispatch_lookup(0x01110840u);
    s_fn_1113240   = vm_dispatch_lookup(0x01113240u);
    s_fn_11140F0   = vm_dispatch_lookup(0x011140F0u);
    s_fn_1114140   = vm_dispatch_lookup(0x01114140u);

    static const VmFuncEntry kAccels[] = {
        { 0x0040B400u, accel_40B400  },
        { 0x004B1260u, accel_4B1260  },
        { 0x005A3230u, accel_5A3230  },
        { 0x005A47C0u, accel_5A47C0  },
        { 0x005A5470u, accel_5A5470  },
        { 0x005A54B0u, accel_5A54B0  },
        { 0x005A54F0u, accel_5A54F0  },
        { 0x005A5580u, accel_5A5580  },
        { 0x005A5A50u, accel_5A5A50  },
        { 0x005A5D00u, accel_5A5D00  },
        { 0x005A5E00u, accel_5A5E00  },
        { 0x005A5E30u, accel_5A5E30  },
        { 0x005A5E60u, accel_5A5E60  },
        { 0x005A5F50u, accel_5A5F50  },
        { 0x005A60B0u, accel_5A60B0  },
        { 0x005A63D0u, accel_5A63D0  },
        { 0x005A65B0u, accel_5A65B0  },
        { 0x005A6880u, accel_5A6880  },
        { 0x005A69A0u, accel_5A69A0  },
        { 0x005A6A60u, accel_5A6A60  },
        { 0x005A6AB0u, accel_5A6AB0  },
        { 0x005A70D0u, accel_5A70D0  },
        { 0x005A7660u, accel_5A7660  },
        { 0x005AA010u, accel_5AA010  },
        { 0x005AA3F0u, accel_5AA3F0  },
        { 0x005AA660u, accel_5AA660  },
        { 0x005AEF60u, accel_5AEF60  },
        { 0x005AEFD0u, accel_5AEFD0  },
        { 0x005AF1D0u, accel_5AF1D0  },
        { 0x005C2E80u, accel_5C2E80  },
        { 0x005C5870u, accel_5C5870  },
        { 0x0060B8F0u, accel_60B8F0  },
        { 0x006144D0u, accel_6144D0  },
        { 0x00614740u, accel_614740  },
        { 0x00614AA0u, accel_614AA0  },
        { 0x00614B60u, accel_614B60  },
        { 0x0062DF10u, accel_62DF10  },
        { 0x00639850u, accel_639850  },
        { 0x007FD910u, accel_7FD910  },
        { 0x008BFB70u, accel_8BFB70  },
        { 0x009167A0u, accel_9167A0  },
        { 0x00A22BD0u, accel_A22BD0  },
        { 0x00D58D70u, accel_D58D70  },
        { 0x00F07900u, accel_F07900  },
        { 0x010E4D80u, accel_10E4D80 },
        { 0x01111E30u, accel_1111E30 },
        { 0x0111E100u, accel_111E100 },
        { 0x0111E520u, accel_111E520 },
        { 0x0111E860u, accel_111E860 },
        { 0x01121C80u, accel_1121C80 },
        { 0x01136A30u, accel_1136A30 },
        { 0x01136CF0u, accel_1136CF0 },
        { 0x01136D9Bu, accel_1136D9B },
        { 0x01137370u, accel_1137370 },
        { 0x011373F0u, accel_11373F0 },
        { 0x01137430u, accel_1137430 },
        { 0x01137520u, accel_1137520 },
        { 0x01138520u, accel_1138520 },
        { 0x01138C30u, accel_1138C30 },
        { 0x011752C0u, accel_11752C0 },
        { 0x0117C880u, accel_117C880 },
        { 0x0117C940u, accel_117C940 },
    };

    const size_t count = sizeof(kAccels) / sizeof(kAccels[0]);
    for (size_t i = 0; i < count; i++) {
        vm_dispatch_override(kAccels[i].va, kAccels[i].fn);
    }
    VM_LOG("[native_accel] registered %zu ARM64/NEON overrides", count);
}

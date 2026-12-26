// SPDX-License-Identifier: GPL-3.0-or-later
/* DolphinXR: the guest's floating point on values instead of registers of CPUState, for code that
 * keeps the guest registers in C locals (Tools/StaticRecomp/locals.py).
 *
 * An ordinary result (finite; for the compares, not NaN) is computed here, with the bits the exact
 * helpers give. Anything else goes to gx_fp_slow and its neighbours (cpu_interpreter_float.c), which
 * run the exact helpers. As in Dolphin's JITs, an ordinary result leaves FPSCR's FPRF, FI, FR and XX
 * alone: a game whose settings maintain FPRF (Core.FPRF) needs the CPUState form of the code. */
#ifndef GXRUNTIME_CPU_VALUES_H
#define GXRUNTIME_CPU_VALUES_H

#include <math.h>
#include <string.h>

#include "core/cpu.h"
#include "core/cpu_fast_fp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GXV static inline __attribute__((always_inline, unused))
#define GXV_LIKELY(x) __builtin_expect(!!(x), 1)
#define GXV_UNLIKELY(x) __builtin_expect(!!(x), 0)

typedef enum GXFpOp {
    GX_FP_ADD,
    GX_FP_SUB,
    GX_FP_MUL, /* a * c */
    GX_FP_DIV,
    GX_FP_MADD, /* a * c + b */
    GX_FP_MSUB, /* a * c - b */
    GX_FP_ROUND /* a, rounded to single */
} GXFpOp;

/* The exact operation, rounded to single when `single`. */
GXRUNTIME_COLD f64 gx_fp_slow(CPUState* cpu, GXFpOp op, bool single, f64 a, f64 c, f64 b);
GXRUNTIME_COLD f64 gx_fctiw_slow(CPUState* cpu, f64 value, bool toward_zero);
GXRUNTIME_COLD f64 gx_f32_from_bits_slow(u32 bits);
GXRUNTIME_COLD u32 gx_f32_to_bits_slow(f64 value);
GXRUNTIME_COLD u32 gx_f32_to_bits_ftz_slow(f64 value);
f64 gx_fres_value(CPUState* cpu, f64 value);
f64 gx_frsqrte_value(CPUState* cpu, f64 value);
/* lmw, stmw and the store-multiple of a block that is not plain memory. */
GXRUNTIME_COLD void gx_lmw_slow(CPUState* cpu, u32 cia, u32 ea, u32* values, u32 count);
GXRUNTIME_COLD void gx_stmw_slow(CPUState* cpu, u32 cia, u32 ea, const u32* values, u32 count);

/* A single widened: normal numbers and zeros inline. */
GXV f64 gxv_from_f32(u32 bits) {
    if (GXV_LIKELY(((bits >> 23) & 0xFFu) - 1u < 254u || (bits << 1) == 0u))
        return (f64)f32_value(bits);
    return gx_f32_from_bits_slow(bits);
}

/* stfs: a value that is a single converts exactly; the others keep Gekko's bit pattern rules. */
GXV u32 gxv_to_f32(f64 value) {
    const f32 single = (f32)value;
    if (GXV_LIKELY((f64)single == value))
        return gxfp_f32_bits(single);
    return gx_f32_to_bits_slow(value);
}

/* psq_st of floats: subnormals become zero. */
GXV u32 gxv_to_f32_ftz(f64 value) {
    const f32 single = (f32)value;
    const u32 bits = gxfp_f32_bits(single);
    if (GXV_LIKELY((f64)single == value && ((bits & 0x7F800000u) != 0u || (bits << 1) == 0u)))
        return bits;
    return gx_f32_to_bits_ftz_slow(value);
}

GXV f64 gxv_round(const CPUState* cpu, f64 value) {
    return (f64)gxfp_round_single(cpu, value);
}

GXV f64 gxv_frsp(CPUState* cpu, f64 value) {
    if (GXV_UNLIKELY(__builtin_isnan(value)))
        return gx_fp_slow(cpu, GX_FP_ROUND, true, value, 0.0, 0.0);
    return gxv_round(cpu, value);
}

#define GXV_ORDINARY(result, op, single, a, c, b)                                         \
    if (GXV_UNLIKELY(!__builtin_isfinite(result)))                                        \
        return gx_fp_slow(cpu, op, single, a, c, b);

GXV f64 gxv_adds(CPUState* cpu, f64 a, f64 b) {
    const f64 r = a + b;
    GXV_ORDINARY(r, GX_FP_ADD, true, a, 0.0, b)
    return gxv_round(cpu, r);
}
GXV f64 gxv_subs(CPUState* cpu, f64 a, f64 b) {
    const f64 r = a - b;
    GXV_ORDINARY(r, GX_FP_SUB, true, a, 0.0, b)
    return gxv_round(cpu, r);
}
/* `c` has its mantissa rounded to 25 bits by the caller (gxfp_c25, not needed on a single). */
GXV f64 gxv_muls(CPUState* cpu, f64 a, f64 c) {
    const f64 r = a * c;
    GXV_ORDINARY(r, GX_FP_MUL, true, a, c, 0.0)
    return gxv_round(cpu, r);
}
GXV f64 gxv_divs(CPUState* cpu, f64 a, f64 b) {
    const f64 r = a / b;
    GXV_ORDINARY(r, GX_FP_DIV, true, a, 0.0, b)
    return gxv_round(cpu, r);
}
GXV f64 gxv_add(CPUState* cpu, f64 a, f64 b) {
    const f64 r = a + b;
    GXV_ORDINARY(r, GX_FP_ADD, false, a, 0.0, b)
    return r;
}
GXV f64 gxv_sub(CPUState* cpu, f64 a, f64 b) {
    const f64 r = a - b;
    GXV_ORDINARY(r, GX_FP_SUB, false, a, 0.0, b)
    return r;
}
GXV f64 gxv_mul(CPUState* cpu, f64 a, f64 c) {
    const f64 r = a * c;
    GXV_ORDINARY(r, GX_FP_MUL, false, a, c, 0.0)
    return r;
}
GXV f64 gxv_div(CPUState* cpu, f64 a, f64 b) {
    const f64 r = a / b;
    GXV_ORDINARY(r, GX_FP_DIV, false, a, 0.0, b)
    return r;
}

/* The single multiply-adds (`c` rounded by the caller, see gxv_muls): the fused result, corrected
 * when it lies halfway between two singles (gxfp_madd_single), then rounded. */
GXV f64 gxv_madds(CPUState* cpu, f64 a, f64 c, f64 b, bool subtract, bool negative) {
    const f64 b_sign = subtract ? -b : b;
    const f64 r = fma(a, c, b_sign);
    f64 single;
    if (GXV_UNLIKELY(!__builtin_isfinite(r) ||
                     (f64_bits(r) & 0x000000001FFFFFFFull) == 0x0000000010000000ull))
        single = gx_fp_slow(cpu, subtract ? GX_FP_MSUB : GX_FP_MADD, true, a, c, b);
    else
        single = gxv_round(cpu, r);
    /* A NaN keeps its sign. */
    if (negative)
        single = __builtin_isnan(single) ? single : -single;
    return single;
}
GXV f64 gxv_madd(CPUState* cpu, f64 a, f64 c, f64 b, bool subtract, bool negative) {
    f64 r = fma(a, c, subtract ? -b : b);
    if (GXV_UNLIKELY(!__builtin_isfinite(r)))
        r = gx_fp_slow(cpu, subtract ? GX_FP_MSUB : GX_FP_MADD, false, a, c, b);
    if (negative)
        r = __builtin_isnan(r) ? r : -r;
    return r;
}

GXV f64 gxv_neg(f64 value) { return f64_value(f64_bits(value) ^ 0x8000000000000000ull); }
GXV f64 gxv_abs(f64 value) { return f64_value(f64_bits(value) & 0x7FFFFFFFFFFFFFFFull); }
GXV f64 gxv_nabs(f64 value) { return f64_value(f64_bits(value) | 0x8000000000000000ull); }

/* fctiwz: the result's bits. (0.0 keeps the operand's sign in bit 32.) */
GXV f64 gxv_fctiwz(CPUState* cpu, f64 value) {
    if (GXV_LIKELY(value > -2147483649.0 && value < 2147483648.0)) {
        const u32 result = (u32)(s32)value;
        const u64 sign = result != 0u ? 0u : (f64_bits(value) >> 63) << 32;
        return f64_value(0xFFF8000000000000ull | sign | result);
    }
    return gx_fctiw_slow(cpu, value, true);
}

/* psq_l and psq_st of plain floats (GQR type 0); the caller calls the exact helper otherwise. */
#define GXV_PSQ_LOAD_FLOAT(cpu, i) GXV_LIKELY(((cpu)->gqr[i] & 0x00070000u) == 0u)
#define GXV_PSQ_STORE_FLOAT(cpu, i) GXV_LIKELY(((cpu)->gqr[i] & 0x00000007u) == 0u)

/* The host address of `size` bytes of plain guest memory, or NULL. */
GXV u8* gxv_block_read(const CPUState* cpu, u32 ea, u32 size) {
    const u32 segment = ea >> 28;
    if (GXV_LIKELY(ea < cpu->mem_read_end[segment] && size <= cpu->mem_read_end[segment] - ea))
        return (u8*)(uintptr_t)(cpu->mem_read_bias[segment] + ea);
    return NULL;
}
GXV u8* gxv_block_write(const CPUState* cpu, u32 ea, u32 size) {
    const u32 segment = ea >> 28;
    if (GXV_LIKELY(ea < cpu->mem_write_end[segment] && size <= cpu->mem_write_end[segment] - ea))
        return (u8*)(uintptr_t)(cpu->mem_write_bias[segment] + ea);
    return NULL;
}

#undef GXV_ORDINARY

#ifdef __cplusplus
}
#endif

#endif /* GXRUNTIME_CPU_VALUES_H */

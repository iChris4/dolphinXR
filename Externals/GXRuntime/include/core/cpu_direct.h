// SPDX-License-Identifier: GPL-3.0-or-later
/* DolphinXR: what the fast copies of the guest functions are made of (Tools/StaticRecomp/locals.py).
 *
 * A fast copy reads and writes guest memory at gxv_memory + address, without a check: the host maps
 * the guest's address space there, and handles the access itself when it faults (a hardware register,
 * a page that is not mapped). For that, each access is one instruction of a few known forms: on
 * arm64, a load or a store of one register of up to 8 bytes, whatever its addressing.
 * Its floating point is what Dolphin's JITs compute: no FPSCR status, no special case for NaNs. */
#ifndef GXRUNTIME_CPU_DIRECT_H
#define GXRUNTIME_CPU_DIRECT_H

#include "core/cpu_host.h"
#include "core/cpu_values.h"
#include <string.h>
#if defined(__x86_64__)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The convention of the fast copies: no register to save for the caller but a few integer ones. (The
 * Windows one saves ten vector registers.) */
#if defined(__x86_64__)
#define GXV_CC __attribute__((sysv_abi))
#else
#define GXV_CC
#endif
#if defined(_WIN32)
#define GXV_COLD __attribute__((cold, section(".text$zcold")))
#elif defined(__APPLE__)
#define GXV_COLD __attribute__((cold, section("__TEXT,__text_cold,regular,pure_instructions")))
#else
#define GXV_COLD __attribute__((cold, section(".text.unlikely.gxv")))
#endif
/* What the module's code shares is reached without the table of what other libraries may replace. */
#if defined(_WIN32)
#define GXV_SHARED
#else
#define GXV_SHARED __attribute__((visibility("hidden")))
#endif

/* A guest function: runs from its start with the link register `lr`, and returns where the guest goes
 * next. */
typedef u32(GXV_CC* gxv_fn)(CPUState* cpu, u32 lr);
extern GXV_SHARED gxv_fn gxv_table[];
/* The host's view of the guest's address space. Constant while guest code runs, so the compiler may
 * read it again instead of keeping it; the module's glue code owns it. */
#ifndef GXV_MEMORY_OWNER
extern GXV_SHARED u8* const gxv_memory;
#endif
GXV_SHARED GXV_CC u32 gxv_call_indirect(CPUState* cpu, u32 lr, u32 target);
extern GXV_SHARED GXVHost gxv_host;
#define GXV_PENDING(cpu) (((cpu)->msr & PPC_MSR_EE) != 0u && GXV_UNLIKELY(*gxv_host.exceptions != 0u))
GXV u64 gxv_timebase(const CPUState* cpu, s64 charge) {
    return cpu->timebase + (u64)(gxv_host.slice - cpu->downcount - charge) / 12u;
}
/* A cache instruction. True if code the module has was dropped: the functions running may be it. */
GXV bool gxv_cache(CPUState* cpu, u32 ea, u8 operation, u32 cia) {
    if (GXV_LIKELY(ea - gxv_host.code_first > gxv_host.code_span && operation != PPC_CACHE_ICBI))
        return false;
    cpu->pc = cia;
    ppc_cache_control(cpu, operation, ea, cia);
    return cpu->pc != cia;
}

/* The two singles of psq_l and psq_st. */
typedef struct GXVPair {
    f32 first;
    f32 second;
} GXVPair;

/* What psq_st writes for a single, or for two: a subnormal becomes a zero. */
GXV u32 gxm_flushed(f32 value) {
    const u32 bits = gxfp_f32_bits(value);
    return (bits & 0x7F800000u) != 0u ? bits : bits & 0x80000000u;
}
GXV u64 gxm_flushed2(f32 first, f32 second) {
#if defined(__x86_64__)
    const __m128i v = _mm_castps_si128(_mm_unpacklo_ps(_mm_set_ss(second), _mm_set_ss(first)));
    const __m128i small =
        _mm_cmpeq_epi32(_mm_and_si128(v, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
    return (u64)_mm_cvtsi128_si64(_mm_andnot_si128(_mm_srli_epi32(small, 1), v));
#else
    return (u64)gxm_flushed(first) << 32 | gxm_flushed(second);
#endif
}

#if defined(__x86_64__)
GXV u32 gxm_r8(const u8* m) {
    u32 v;
    __asm__("movzbl %1, %0" : "=r"(v) : "m"(*m));
    return v;
}
GXV u32 gxm_r16(const u8* m) {
    u32 v;
    __asm__("movzwl %1, %0" : "=r"(v) : "m"(*(const u16*)m));
    return __builtin_bswap32(v) >> 16;
}
GXV u32 gxm_r16s(const u8* m) {
    u32 v;
    __asm__("movzwl %1, %0" : "=r"(v) : "m"(*(const u16*)m));
    return (u32)((s32)__builtin_bswap32(v) >> 16);
}
GXV u32 gxm_r32(const u8* m) {
    u32 v;
    __asm__("movbel %1, %0" : "=r"(v) : "m"(*(const u32*)m));
    return v;
}
GXV u64 gxm_r64(const u8* m) {
    u64 v;
    __asm__("movbeq %1, %0" : "=r"(v) : "m"(*(const u64*)m));
    return v;
}
GXV void gxm_w8(u8* m, u32 v) { __asm__ volatile("movb %b1, %0" : "=m"(*m) : "q"(v)); }
GXV void gxm_w16(u8* m, u32 v) { __asm__ volatile("movbew %w1, %0" : "=m"(*(u16*)m) : "r"(v)); }
GXV void gxm_w32(u8* m, u32 v) { __asm__ volatile("movbel %1, %0" : "=m"(*(u32*)m) : "r"(v)); }
GXV void gxm_w64(u8* m, u64 v) { __asm__ volatile("movbeq %1, %0" : "=m"(*(u64*)m) : "r"(v)); }
#else
GXV u32 gxm_r8(const u8* m) { return *(const volatile u8*)m; }
GXV u32 gxm_r16(const u8* m) { return __builtin_bswap16(*(const volatile u16*)m); }
GXV u32 gxm_r16s(const u8* m) { return (u32)(s32)(s16)__builtin_bswap16(*(const volatile u16*)m); }
GXV u32 gxm_r32(const u8* m) { return __builtin_bswap32(*(const volatile u32*)m); }
GXV u64 gxm_r64(const u8* m) { return __builtin_bswap64(*(const volatile u64*)m); }
GXV void gxm_w8(u8* m, u32 v) { *(volatile u8*)m = (u8)v; }
GXV void gxm_w16(u8* m, u32 v) { *(volatile u16*)m = __builtin_bswap16((u16)v); }
GXV void gxm_w32(u8* m, u32 v) { *(volatile u32*)m = __builtin_bswap32(v); }
GXV void gxm_w64(u8* m, u64 v) { *(volatile u64*)m = __builtin_bswap64(v); }
#endif

/* Floats, straight to and from the registers they are computed in where the processor can swap their
 * bytes there. gxm_wps flushes as gxm_flushed2 does. */
#if defined(__aarch64__)
GXV f32 gxm_rf32(const u8* m) {
    const float32x2_t v = vset_lane_f32(*(const volatile f32*)m, vdup_n_f32(0.0f), 0);
    return vget_lane_f32(vreinterpret_f32_u8(vrev32_u8(vreinterpret_u8_f32(v))), 0);
}
GXV f64 gxm_rf64(const u8* m) {
    const float64x1_t v = vdup_n_f64(*(const volatile f64*)m);
    return vget_lane_f64(vreinterpret_f64_u8(vrev64_u8(vreinterpret_u8_f64(v))), 0);
}
GXV GXVPair gxm_rps(const u8* m) {
    const float64x1_t raw = vdup_n_f64(*(const volatile f64*)m);
    const float32x2_t v = vreinterpret_f32_u8(vrev32_u8(vreinterpret_u8_f64(raw)));
    const GXVPair pair = {vget_lane_f32(v, 0), vget_lane_f32(v, 1)};
    return pair;
}
GXV void gxm_wf32(u8* m, f32 value) {
    const float32x2_t v = vset_lane_f32(value, vdup_n_f32(0.0f), 0);
    *(volatile f32*)m = vget_lane_f32(vreinterpret_f32_u8(vrev32_u8(vreinterpret_u8_f32(v))), 0);
}
GXV void gxm_wf64(u8* m, f64 value) {
    const uint8x8_t v = vrev64_u8(vreinterpret_u8_f64(vdup_n_f64(value)));
    *(volatile f64*)m = vget_lane_f64(vreinterpret_f64_u8(v), 0);
}
GXV void gxm_wps(u8* m, f32 first, f32 second) {
    const uint32x2_t v =
        vreinterpret_u32_f32(vset_lane_f32(second, vset_lane_f32(first, vdup_n_f32(0.0f), 0), 1));
    const uint32x2_t small = vceqz_u32(vand_u32(v, vdup_n_u32(0x7F800000u)));
    const uint32x2_t flushed = vbic_u32(v, vshr_n_u32(small, 1));
    *(volatile f64*)m =
        vget_lane_f64(vreinterpret_f64_u8(vrev32_u8(vreinterpret_u8_u32(flushed))), 0);
}
#else
GXV f32 gxm_rf32(const u8* m) { return f32_value(gxm_r32(m)); }
GXV f64 gxm_rf64(const u8* m) { return f64_value(gxm_r64(m)); }
GXV GXVPair gxm_rps(const u8* m) {
    const u64 v = gxm_r64(m);
    const GXVPair pair = {f32_value((u32)(v >> 32)), f32_value((u32)v)};
    return pair;
}
GXV void gxm_wf32(u8* m, f32 value) { gxm_w32(m, gxfp_f32_bits(value)); }
GXV void gxm_wf64(u8* m, f64 value) { gxm_w64(m, f64_bits(value)); }
GXV void gxm_wps(u8* m, f32 first, f32 second) { gxm_w64(m, gxm_flushed2(first, second)); }
#endif

/* Addresses known to be hardware registers go to the host's hooks. */
GXV u32 gxm_hw_r8(CPUState* cpu, u32 ea) { return (u8)cpu->external_read(cpu, ea, 1); }
GXV u32 gxm_hw_r16(CPUState* cpu, u32 ea) { return (u16)cpu->external_read(cpu, ea, 2); }
GXV u32 gxm_hw_r16s(CPUState* cpu, u32 ea) { return (u32)(s32)(s16)cpu->external_read(cpu, ea, 2); }
GXV u32 gxm_hw_r32(CPUState* cpu, u32 ea) { return (u32)cpu->external_read(cpu, ea, 4); }
GXV u64 gxm_hw_r64(CPUState* cpu, u32 ea) { return cpu->external_read(cpu, ea, 8); }
GXV void gxm_hw_w8(CPUState* cpu, u32 ea, u32 v) { cpu->external_write(cpu, ea, (u8)v, 1); }
GXV void gxm_hw_w16(CPUState* cpu, u32 ea, u32 v) { cpu->external_write(cpu, ea, (u16)v, 2); }
GXV void gxm_hw_w32(CPUState* cpu, u32 ea, u32 v) { cpu->external_write(cpu, ea, v, 4); }
GXV void gxm_hw_w64(CPUState* cpu, u32 ea, u64 v) { cpu->external_write(cpu, ea, v, 8); }

/* Stores to the write-gather pipe (0xCC008000). */
#define GXV_FIFO_STORE(name, type, value)                                                            \
    GXV void gxm_fifo_##name(CPUState* cpu, type v) {                                                \
        u8* const at = *gxv_host.fifo;                                                               \
        value;                                                                                       \
        *gxv_host.fifo = at + sizeof(stored);                                                        \
        memcpy(at, &stored, sizeof(stored));                                                         \
        if (GXV_UNLIKELY(at + sizeof(stored) >= gxv_host.fifo_full))                                 \
            gxv_host.fifo_flush(cpu);                                                                \
    }
GXV_FIFO_STORE(w8, u32, const u8 stored = (u8)v)
GXV_FIFO_STORE(w16, u32, const u16 stored = __builtin_bswap16((u16)v))
GXV_FIFO_STORE(w32, u32, const u32 stored = __builtin_bswap32(v))
GXV_FIFO_STORE(w64, u64, const u64 stored = __builtin_bswap64(v))

/* A fused result halfway between two singles, corrected (gxfp_madd_single). */
GXRUNTIME_COLD f64 gxm_halfway(f64 a, f64 c, f64 b, f64 result);
GXV f64 gxm_madds(f64 a, f64 c, f64 b) {
    f64 r = fma(a, c, b);
    if (GXV_UNLIKELY((f64_bits(r) & 0x000000001FFFFFFFull) == 0x0000000010000000ull))
        r = gxm_halfway(a, c, b, r);
    return (f64)(f32)r;
}

/* The minus of a value that may be the result of a multiply-add: on arm64, clang would make it part of
 * the multiply-add (FNMADD), which gives a zero the other sign. gxm_sum and gxm_sumf hide where the
 * value comes from, for one that is subtracted by the next multiply-add. */
#if defined(__aarch64__)
GXV f32 gxm_sumf(f32 value) {
    __asm__("" : "+w"(value));
    return value;
}
GXV f64 gxm_sum(f64 value) {
    __asm__("" : "+w"(value));
    return value;
}
GXV f32 gxm_minusf(f32 value) {
    __asm__("fneg %s0, %s0" : "+w"(value));
    return value;
}
GXV f64 gxm_minus(f64 value) {
    __asm__("fneg %d0, %d0" : "+w"(value));
    return value;
}
#else
GXV f32 gxm_sumf(f32 value) { return value; }
GXV f64 gxm_sum(f64 value) { return value; }
GXV f32 gxm_minusf(f32 value) { return -value; }
GXV f64 gxm_minus(f64 value) { return -value; }
#endif

GXV f64 gxm_fctiwz(CPUState* cpu, f64 value) {
#if defined(__x86_64__)
    const f64 clamped = value > 2147483647.0 ? 2147483647.0 : value; /* a NaN stays: 0x80000000 */
    (void)cpu;
    return f64_value(0xFFF8000000000000ull | (u32)_mm_cvttsd_si32(_mm_set_sd(clamped)));
#elif defined(__aarch64__)
    u32 result;
    __asm__("fcvtzs %w0, %d1" : "=r"(result) : "w"(value));
    (void)cpu;
    return f64_value(0xFFF8000000000000ull | (value == value ? result : 0x80000000u));
#else
    return gxv_fctiwz(cpu, value);
#endif
}

#ifdef __cplusplus
}
#endif

#endif /* GXRUNTIME_CPU_DIRECT_H */

// ARMv6 packed ops used by the filters, with plain C behind them for anything else
#ifndef POLARIS_SIMD_H
#define POLARIS_SIMD_H

#include <3ds.h>

#if defined(__arm__) && !defined(__thumb__)
#define SIMD_OP2(name, op) static inline u32 name(u32 a, u32 b) { u32 r; __asm__(op : "=r"(r) : "r"(a), "r"(b)); return r; }
#define SIMD_OP3(name, op) static inline u32 name(u32 a, u32 b, u32 c) { u32 r; __asm__(op : "=r"(r) : "r"(a), "r"(b), "r"(c)); return r; }
// Bytes 0 and 2 (lo) or 1 and 3 (hi) of b added to the halfwords of a
SIMD_OP2(addLo16, "uxtab16 %0, %1, %2")
SIMD_OP2(addHi16, "uxtab16 %0, %1, %2, ror #8")
// Bytes 0 and 2 / 1 and 3 as halfwords
static inline u32 lo16(u32 a) { u32 r; __asm__("uxtb16 %0, %1" : "=r"(r) : "r"(a)); return r; }
static inline u32 hi16(u32 a) { u32 r; __asm__("uxtb16 %0, %1, ror #8" : "=r"(r) : "r"(a)); return r; }
// Both halfwords multiplied and added up, signed
SIMD_OP3(mulAdd16, "smlad %0, %1, %2, %3")
SIMD_OP2(uqadd8, "uqadd8 %0, %1, %2")
SIMD_OP2(mul16x2, "smuad %0, %1, %2")
// Per halfword add and subtract
SIMD_OP2(add16, "uadd16 %0, %1, %2")
SIMD_OP2(sub16, "usub16 %0, %1, %2")
// Bytes 0 and 2 (lo) with 1 and 3 (hi) back in order, as halfwords
SIMD_OP2(zipBot16, "pkhbt %0, %1, %2, lsl #16")
SIMD_OP2(zipTop16, "pkhtb %0, %2, %1, asr #16")
// Clamp to 0..255
static inline u32 sat8(int v) { u32 r; __asm__("usat %0, #8, %1" : "=r"(r) : "r"(v)); return r; }
#else
static inline u32 lo16(u32 a) { return a & 0x00FF00FFu; }
static inline u32 hi16(u32 a) { return a >> 8 & 0x00FF00FFu; }
static inline u32 pair16(u32 lo, u32 hi) { return (lo & 0xFFFF) | hi << 16; }
static inline u32 addLo16(u32 a, u32 b) { b = lo16(b); return pair16(a + b, (a >> 16) + (b >> 16)); }
static inline u32 addHi16(u32 a, u32 b) { b = hi16(b); return pair16(a + b, (a >> 16) + (b >> 16)); }
static inline u32 add16(u32 a, u32 b) { return pair16(a + b, (a >> 16) + (b >> 16)); }
static inline u32 sub16(u32 a, u32 b) { return pair16(a - b, (a >> 16) - (b >> 16)); }
static inline u32 zipBot16(u32 lo, u32 hi) { return pair16(lo, hi); }
static inline u32 zipTop16(u32 lo, u32 hi) { return pair16(lo >> 16, hi >> 16); }
static inline u32 mulAdd16(u32 a, u32 b, u32 c) { return (u32)((s16)a * (s16)b + (s16)(a >> 16) * (s16)(b >> 16)) + c; }
static inline u32 mul16x2(u32 a, u32 b) { return mulAdd16(a, b, 0); }
static inline u32 sat8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (u32)v; }
static inline u32 uqadd8(u32 a, u32 b)
{
    u32 r = 0;
    for (int k = 0; k < 32; k += 8) r |= sat8((int)((a >> k) & 255) + (int)((b >> k) & 255)) << k;
    return r;
}
#endif

#endif

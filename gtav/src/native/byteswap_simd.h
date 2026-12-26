#pragma once
// Byte swaps of 16 bytes at a time (big-endian guest data to host order): SSSE3 on x86-64, NEON on
// arm64 (macOS, Android). unit = 4 (32-bit words) or 2 (16-bit halves).

#include <cstdint>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define GTAV_SWAP16_TARGET __attribute__((target("ssse3")))
namespace gtav::native {
GTAV_SWAP16_TARGET inline void Swap16Bytes(uint8_t* out, const uint8_t* in, uint32_t unit) {
  const __m128i swap = unit == 4 ? _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)
                                 : _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(out),
                   _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in)), swap));
}
// 32-bit word or 16-bit half swap of `bytes` (a multiple of 16), 32 bytes per step where AVX2
// exists: constant blocks (up to 4 KB per shader per draw) and index buffers (2- or 4-byte units)
// previously went through Swap16Bytes 16 bytes at a time.
__attribute__((target("avx2"))) inline void SwapUnitAvx2(uint8_t* out, const uint8_t* in, uint32_t bytes,
                                                         uint32_t unit) {
  const __m256i swap = unit == 4
                           ? _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6,
                                              5, 4, 11, 10, 9, 8, 15, 14, 13, 12)
                           : _mm256_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14, 1, 0, 3, 2, 5, 4,
                                              7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
  uint32_t i = 0;
  for (; i + 32 <= bytes; i += 32)
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i),
                        _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + i)), swap));
  for (; i + 16 <= bytes; i += 16) Swap16Bytes(out + i, in + i, unit);
}
__attribute__((target("avx2"))) inline void Swap16In32Avx2(uint8_t* data, uint32_t bytes) {
  const __m256i swap = _mm256_setr_epi8(2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13, 2, 3, 0, 1, 6, 7,
                                        4, 5, 10, 11, 8, 9, 14, 15, 12, 13);
  uint32_t i = 0;
  for (; i + 32 <= bytes; i += 32)
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(data + i),
                        _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), swap));
  const __m128i swap16 = _mm_setr_epi8(2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13);
  for (; i + 16 <= bytes; i += 16)
    _mm_storeu_si128(reinterpret_cast<__m128i*>(data + i),
                     _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i)), swap16));
  for (; i + 4 <= bytes; i += 4) {
    uint8_t a = data[i], b = data[i + 1];
    data[i] = data[i + 2];
    data[i + 1] = data[i + 3];
    data[i + 2] = a;
    data[i + 3] = b;
  }
}
__attribute__((target("avx2"))) inline void SwapWordsAvx2(uint8_t* out, const uint8_t* in, uint32_t bytes) {
  SwapUnitAvx2(out, in, bytes, 4);
}
#if defined(_WIN32)
// Windows (clang-cl + lld-link): __builtin_cpu_supports needs compiler-rt's __cpu_model, which is
// not linked there, so ask CPUID directly (AVX2 bit, plus the OS saving the YMM registers).
inline bool CpuHasAvx2() {
  unsigned a, b, c, d;
  __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
  if (a < 7) return false;
  __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
  if (!(c & (1u << 27)) || !(c & (1u << 28))) return false;  // OSXSAVE, AVX
  unsigned xlo, xhi;
  __asm__("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
  if ((xlo & 6) != 6) return false;  // XMM and YMM state enabled by the OS
  __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
  return (b & (1u << 5)) != 0;  // AVX2
}
#define GTAV_CPU_HAS_AVX2() ::gtav::native::CpuHasAvx2()
#else
#define GTAV_CPU_HAS_AVX2() __builtin_cpu_supports("avx2")
#endif
GTAV_SWAP16_TARGET inline void SwapWords(uint8_t* out, const uint8_t* in, uint32_t bytes) {
  static const bool avx2 = GTAV_CPU_HAS_AVX2();
  if (avx2) return SwapWordsAvx2(out, in, bytes);
  for (uint32_t i = 0; i + 16 <= bytes; i += 16) Swap16Bytes(out + i, in + i, 4);
}
GTAV_SWAP16_TARGET inline void SwapBytesUnit(uint8_t* out, const uint8_t* in, uint32_t bytes, uint32_t unit) {
  if (unit != 2 && unit != 4) return;
  static const bool avx2 = GTAV_CPU_HAS_AVX2();
  uint32_t i = 0;
  if (avx2 && bytes >= 32) {
    const uint32_t aligned = bytes & ~15u;
    SwapUnitAvx2(out, in, aligned, unit);
    i = aligned;
  } else {
    for (; i + 16 <= bytes; i += 16) Swap16Bytes(out + i, in + i, unit);
  }
  for (; i + unit <= bytes; i += unit) {
    uint8_t tmp[4];
    for (uint32_t b = 0; b < unit; b++) tmp[b] = in[i + unit - 1 - b];
    for (uint32_t b = 0; b < unit; b++) out[i + b] = tmp[b];
  }
}
GTAV_SWAP16_TARGET inline void Swap16In32(uint8_t* data, uint32_t bytes) {
  static const bool avx2 = GTAV_CPU_HAS_AVX2();
  if (avx2 && bytes >= 32) return Swap16In32Avx2(data, bytes);
  uint32_t i = 0;
  const __m128i swap = _mm_setr_epi8(2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13);
  for (; i + 16 <= bytes; i += 16)
    _mm_storeu_si128(reinterpret_cast<__m128i*>(data + i),
                     _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i)), swap));
  for (; i + 4 <= bytes; i += 4) {
    uint8_t a = data[i], b = data[i + 1];
    data[i] = data[i + 2];
    data[i + 1] = data[i + 3];
    data[i + 2] = a;
    data[i + 3] = b;
  }
}
}  // namespace gtav::native
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define GTAV_SWAP16_TARGET
namespace gtav::native {
inline void Swap16Bytes(uint8_t* out, const uint8_t* in, uint32_t unit) {
  uint8x16_t v = vld1q_u8(in);
  vst1q_u8(out, unit == 4 ? vrev32q_u8(v) : vrev16q_u8(v));
}
inline void SwapWords(uint8_t* out, const uint8_t* in, uint32_t bytes) {
  uint32_t i = 0;
  for (; i + 32 <= bytes; i += 32) {
    uint8x16_t v0 = vld1q_u8(in + i);
    uint8x16_t v1 = vld1q_u8(in + i + 16);
    vst1q_u8(out + i, vrev32q_u8(v0));
    vst1q_u8(out + i + 16, vrev32q_u8(v1));
  }
  for (; i + 16 <= bytes; i += 16) Swap16Bytes(out + i, in + i, 4);
}
inline void SwapBytesUnit(uint8_t* out, const uint8_t* in, uint32_t bytes, uint32_t unit) {
  if (unit != 2 && unit != 4) return;
  uint32_t i = 0;
  for (; i + 32 <= bytes; i += 32) {
    uint8x16_t v0 = vld1q_u8(in + i);
    uint8x16_t v1 = vld1q_u8(in + i + 16);
    vst1q_u8(out + i, unit == 4 ? vrev32q_u8(v0) : vrev16q_u8(v0));
    vst1q_u8(out + i + 16, unit == 4 ? vrev32q_u8(v1) : vrev16q_u8(v1));
  }
  for (; i + 16 <= bytes; i += 16) Swap16Bytes(out + i, in + i, unit);
  for (; i + unit <= bytes; i += unit) {
    uint8_t tmp[4];
    for (uint32_t b = 0; b < unit; b++) tmp[b] = in[i + unit - 1 - b];
    for (uint32_t b = 0; b < unit; b++) out[i + b] = tmp[b];
  }
}
}  // namespace gtav::native
#else
#define GTAV_SWAP16_TARGET
namespace gtav::native {
inline void Swap16Bytes(uint8_t* out, const uint8_t* in, uint32_t unit) {
  for (uint32_t i = 0; i < 16; i += unit)
    for (uint32_t b = 0; b < unit; b++) out[i + b] = in[i + unit - 1 - b];
}
inline void SwapWords(uint8_t* out, const uint8_t* in, uint32_t bytes) {
  for (uint32_t i = 0; i + 16 <= bytes; i += 16) Swap16Bytes(out + i, in + i, 4);
}
inline void SwapBytesUnit(uint8_t* out, const uint8_t* in, uint32_t bytes, uint32_t unit) {
  if (unit != 2 && unit != 4) return;
  uint32_t i = 0;
  for (; i + 16 <= bytes; i += 16) Swap16Bytes(out + i, in + i, unit);
  for (; i + unit <= bytes; i += unit) {
    uint8_t tmp[4];
    for (uint32_t b = 0; b < unit; b++) tmp[b] = in[i + unit - 1 - b];
    for (uint32_t b = 0; b < unit; b++) out[i + b] = tmp[b];
  }
}
}  // namespace gtav::native
#endif

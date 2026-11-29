#include "media/v210kernels.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#if defined(__x86_64__) || defined(__i386__)
#define MV_X86 1
#include <immintrin.h>
#endif

namespace mv::v210k
{
namespace
{
std::uint16_t field(std::uint32_t word, int shift)
{
    return static_cast<std::uint16_t>((word >> shift) & 0x3ffu);
}

// ---------------------------------------------------------------- scalar twins

void unpackScalar(std::uint8_t const* line, int g0, int g1, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr)
{
    for (int g = g0; g < g1; ++g)
    {
        std::uint32_t w[4];
        std::memcpy(w, line + static_cast<std::size_t>(g) * 16u, sizeof(w));
        std::uint16_t* yy = y + g * 6;
        std::uint16_t* bb = cb + g * 3;
        std::uint16_t* rr = cr + g * 3;
        yy[0] = field(w[0], 10);
        yy[1] = field(w[1], 0);
        yy[2] = field(w[1], 20);
        yy[3] = field(w[2], 10);
        yy[4] = field(w[3], 0);
        yy[5] = field(w[3], 20);
        bb[0] = field(w[0], 0);
        bb[1] = field(w[1], 10);
        bb[2] = field(w[2], 20);
        rr[0] = field(w[0], 20);
        rr[1] = field(w[2], 0);
        rr[2] = field(w[3], 10);
    }
}

void packScalar(std::uint16_t const* y, std::uint16_t const* cb, std::uint16_t const* cr, int g0, int g1, std::uint8_t* line)
{
    auto const s = [](std::uint16_t v) { return static_cast<std::uint32_t>(v & 0x3ffu); };
    for (int g = g0; g < g1; ++g)
    {
        std::uint16_t const* yy = y + g * 6;
        std::uint16_t const* bb = cb + g * 3;
        std::uint16_t const* rr = cr + g * 3;
        std::uint32_t const w[4] = {
            s(bb[0]) | (s(yy[0]) << 10) | (s(rr[0]) << 20),
            s(yy[1]) | (s(bb[1]) << 10) | (s(yy[2]) << 20),
            s(rr[1]) | (s(yy[3]) << 10) | (s(bb[2]) << 20),
            s(yy[4]) | (s(rr[2]) << 10) | (s(yy[5]) << 20),
        };
        std::memcpy(line + static_cast<std::size_t>(g) * 16u, w, sizeof(w));
    }
}

std::int32_t tap(std::uint16_t const* line, std::int32_t i, std::int32_t wpair)
{
    return static_cast<std::int32_t>(line[i]) * (wpair & 0xffff) + static_cast<std::int32_t>(line[i + 1]) * (wpair >> 16);
}

void hfilterScalar(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair, int n, std::int32_t* out)
{
    for (int j = 0; j < n; ++j)
    {
        out[j] = tap(line, idx[j], wpair[j]);
    }
}

void hfilterRoundScalar(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair, int n, std::uint16_t* out, int shift)
{
    int const half = 1 << (shift - 1);
    for (int j = 0; j < n; ++j)
    {
        out[j] = static_cast<std::uint16_t>(std::min((tap(line, idx[j], wpair[j]) + half) >> shift, 1023));
    }
}

void hfilterRoundPairsScalar(std::uint16_t const* line, std::int32_t const* wpair, int n, std::uint16_t* out, int shift)
{
    int const half = 1 << (shift - 1);
    for (int j = 0; j < n; ++j)
    {
        out[j] = static_cast<std::uint16_t>(std::min((tap(line, 2 * j, wpair[j]) + half) >> shift, 1023));
    }
}

void blend255Scalar(std::uint16_t* dst, std::uint16_t const* src, std::uint8_t const* alpha, int n)
{
    for (int i = 0; i < n; ++i)
    {
        int const a = alpha[i];
        dst[i] = static_cast<std::uint16_t>((src[i] * a + dst[i] * (255 - a) + 127) / 255);
    }
}

void lumaSumsScalar(std::uint8_t const* line, int groups, std::uint32_t* out)
{
    for (int g = 0; g < groups; ++g)
    {
        std::uint32_t w[4];
        std::memcpy(w, line + static_cast<std::size_t>(g) * 16u, sizeof(w));
        out[g] = field(w[0], 10) + field(w[1], 0) + field(w[1], 20) + field(w[2], 10) + field(w[3], 0) + field(w[3], 20);
    }
}

void unpackSumScalar(std::uint8_t const* line0, std::uint8_t const* line1, int g0, int g1, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr)
{
    for (int g = g0; g < g1; ++g)
    {
        std::uint32_t a[4];
        std::uint32_t b[4];
        std::memcpy(a, line0 + static_cast<std::size_t>(g) * 16u, sizeof(a));
        std::memcpy(b, line1 + static_cast<std::size_t>(g) * 16u, sizeof(b));
        auto const f = [&](int word, int shift) { return static_cast<std::uint16_t>(field(a[word], shift) + field(b[word], shift)); };
        std::uint16_t* yy = y + g * 6;
        std::uint16_t* bb = cb + g * 3;
        std::uint16_t* rr = cr + g * 3;
        yy[0] = f(0, 10);
        yy[1] = f(1, 0);
        yy[2] = f(1, 20);
        yy[3] = f(2, 10);
        yy[4] = f(3, 0);
        yy[5] = f(3, 20);
        bb[0] = f(0, 0);
        bb[1] = f(1, 10);
        bb[2] = f(2, 20);
        rr[0] = f(0, 20);
        rr[1] = f(2, 0);
        rr[2] = f(3, 10);
    }
}

void vcombineScalar(std::int32_t const* h0, std::int32_t const* h1, int wy, int n, std::uint16_t* out)
{
    auto const top = static_cast<std::uint32_t>(1024 - wy);
    auto const bottom = static_cast<std::uint32_t>(wy);
    for (int j = 0; j < n; ++j)
    {
        std::uint32_t const v = (static_cast<std::uint32_t>(h0[j]) * top + static_cast<std::uint32_t>(h1[j]) * bottom + (1u << 19)) >> 20;
        out[j] = static_cast<std::uint16_t>(std::min<std::uint32_t>(v, 1023u));
    }
}

#if defined(MV_X86)
// ---------------------------------------------------------------- SSSE3 / SSE4.1

constexpr char Z = static_cast<char>(0x80);

__m128i ld(std::uint16_t const* p)
{
    return _mm_loadu_si128(reinterpret_cast<__m128i const*>(p));
}

__m128i ldl(std::uint16_t const* p)
{
    return _mm_loadl_epi64(reinterpret_cast<__m128i const*>(p));
}

// Fields of the four words of a group, each in the low half of its 32-bit lane.
#define MV_FIELDS(w, mask, A, B, C)                                                                                                                  \
    A = _mm_and_si128(w, mask);                                                                                                                      \
    B = _mm_and_si128(_mm_srli_epi32(w, 10), mask);                                                                                                  \
    C = _mm_and_si128(_mm_srli_epi32(w, 20), mask)

// unpackSse() and unpackSumSse(): `sum` adds the second line field by field. Fields 0 and 2
// of both words are added together under one mask (11-bit sums, bits 0–10 and 20–30), field 1
// apart.
template <bool sum>
__attribute__((target("ssse3,sse4.1"))) void unpackSseT(std::uint8_t const* line, std::uint8_t const* line1, int g0, int g1, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr)
{
    __m128i const mask = _mm_set1_epi32(sum ? 0x7ff : 0x3ff);
    __m128i const outer = _mm_set1_epi32(0x3ff003ff);
    __m128i const inner = _mm_set1_epi32(0x3ff);
    // Y = B0 A1 C1 B2 A3 C3, Cb = A0 B1 C2, Cr = C0 A2 B3 (word j's fields in lane j).
    __m128i const yA = _mm_setr_epi8(Z, Z, 4, 5, Z, Z, Z, Z, 12, 13, Z, Z, Z, Z, Z, Z);
    __m128i const yB = _mm_setr_epi8(0, 1, Z, Z, Z, Z, 8, 9, Z, Z, Z, Z, Z, Z, Z, Z);
    __m128i const yC = _mm_setr_epi8(Z, Z, Z, Z, 4, 5, Z, Z, Z, Z, 12, 13, Z, Z, Z, Z);
    __m128i const bA = _mm_setr_epi8(0, 1, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z);
    __m128i const bB = _mm_setr_epi8(Z, Z, 4, 5, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z);
    __m128i const bC = _mm_setr_epi8(Z, Z, Z, Z, 8, 9, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z);
    __m128i const rA = _mm_setr_epi8(Z, Z, 8, 9, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z);
    __m128i const rB = _mm_setr_epi8(Z, Z, Z, Z, 12, 13, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z);
    __m128i const rC = _mm_setr_epi8(0, 1, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z, Z);
    for (int g = g0; g < g1; ++g)
    {
        __m128i const w = _mm_loadu_si128(reinterpret_cast<__m128i const*>(line + static_cast<std::size_t>(g) * 16u));
        __m128i A, B, C;
        if constexpr (sum)
        {
            __m128i const v = _mm_loadu_si128(reinterpret_cast<__m128i const*>(line1 + static_cast<std::size_t>(g) * 16u));
            __m128i const ac = _mm_add_epi32(_mm_and_si128(w, outer), _mm_and_si128(v, outer));
            A = _mm_and_si128(ac, mask);
            B = _mm_add_epi32(_mm_and_si128(_mm_srli_epi32(w, 10), inner), _mm_and_si128(_mm_srli_epi32(v, 10), inner));
            C = _mm_srli_epi32(ac, 20);
        }
        else
        {
            MV_FIELDS(w, mask, A, B, C);
        }
        __m128i const yy = _mm_or_si128(_mm_or_si128(_mm_shuffle_epi8(A, yA), _mm_shuffle_epi8(B, yB)), _mm_shuffle_epi8(C, yC));
        __m128i const bb = _mm_or_si128(_mm_or_si128(_mm_shuffle_epi8(A, bA), _mm_shuffle_epi8(B, bB)), _mm_shuffle_epi8(C, bC));
        __m128i const rr = _mm_or_si128(_mm_or_si128(_mm_shuffle_epi8(A, rA), _mm_shuffle_epi8(B, rB)), _mm_shuffle_epi8(C, rC));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(y + g * 6), yy);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(cb + g * 3), bb);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(cr + g * 3), rr);
    }
}

__attribute__((target("ssse3,sse4.1"))) void unpackSse(std::uint8_t const* line, int g0, int g1, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr)
{
    unpackSseT<false>(line, nullptr, g0, g1, y, cb, cr);
}

__attribute__((target("ssse3,sse4.1"))) void unpackSumSse(std::uint8_t const* line0, std::uint8_t const* line1, int g0, int g1, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr)
{
    unpackSseT<true>(line0, line1, g0, g1, y, cb, cr);
}

// Word fields from Y (8 samples, 6 used) and C = Cb0..Cb3 Cr0..Cr3: F0 = Cb0 Y1 Cr1 Y4,
// F1 = Y0 Cb1 Y3 Cr2, F2 = Cr0 Y2 Cb2 Y5, one 16-bit sample in the low half of each lane.
struct PackMasks
{
    __m128i f0y, f0c, f1y, f1c, f2y, f2c;
};

__attribute__((target("ssse3,sse4.1"))) PackMasks packMasks()
{
    return PackMasks{
        _mm_setr_epi8(Z, Z, Z, Z, 2, 3, Z, Z, Z, Z, Z, Z, 8, 9, Z, Z),
        _mm_setr_epi8(0, 1, Z, Z, Z, Z, Z, Z, 10, 11, Z, Z, Z, Z, Z, Z),
        _mm_setr_epi8(0, 1, Z, Z, Z, Z, Z, Z, 6, 7, Z, Z, Z, Z, Z, Z),
        _mm_setr_epi8(Z, Z, Z, Z, 2, 3, Z, Z, Z, Z, Z, Z, 12, 13, Z, Z),
        _mm_setr_epi8(Z, Z, Z, Z, 4, 5, Z, Z, Z, Z, Z, Z, 10, 11, Z, Z),
        _mm_setr_epi8(8, 9, Z, Z, Z, Z, Z, Z, 4, 5, Z, Z, Z, Z, Z, Z),
    };
}

__attribute__((target("ssse3,sse4.1"))) void packSse(std::uint16_t const* y, std::uint16_t const* cb, std::uint16_t const* cr, int g0, int g1, std::uint8_t* line)
{
    __m128i const mask = _mm_set1_epi16(0x3ff);
    PackMasks const m = packMasks();
    for (int g = g0; g < g1; ++g)
    {
        __m128i const yy = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<__m128i const*>(y + g * 6)), mask);
        __m128i const cc = _mm_and_si128(_mm_unpacklo_epi64(_mm_loadl_epi64(reinterpret_cast<__m128i const*>(cb + g * 3)),
                                             _mm_loadl_epi64(reinterpret_cast<__m128i const*>(cr + g * 3))),
            mask);
        __m128i const f0 = _mm_or_si128(_mm_shuffle_epi8(yy, m.f0y), _mm_shuffle_epi8(cc, m.f0c));
        __m128i const f1 = _mm_or_si128(_mm_shuffle_epi8(yy, m.f1y), _mm_shuffle_epi8(cc, m.f1c));
        __m128i const f2 = _mm_or_si128(_mm_shuffle_epi8(yy, m.f2y), _mm_shuffle_epi8(cc, m.f2c));
        __m128i const w = _mm_or_si128(f0, _mm_or_si128(_mm_slli_epi32(f1, 10), _mm_slli_epi32(f2, 20)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(line + static_cast<std::size_t>(g) * 16u), w);
    }
}

__attribute__((target("ssse3,sse4.1"))) std::int32_t pairAt(std::uint16_t const* line, std::int32_t i)
{
    std::int32_t v;
    std::memcpy(&v, line + i, sizeof(v));
    return v;
}

__attribute__((target("ssse3,sse4.1"))) __m128i hfilter4(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair)
{
    __m128i const pairs = _mm_setr_epi32(pairAt(line, idx[0]), pairAt(line, idx[1]), pairAt(line, idx[2]), pairAt(line, idx[3]));
    return _mm_madd_epi16(pairs, _mm_loadu_si128(reinterpret_cast<__m128i const*>(wpair)));
}

__attribute__((target("ssse3,sse4.1"))) void hfilterSse(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair, int n, std::int32_t* out)
{
    int j = 0;
    for (; j + 4 <= n; j += 4)
    {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + j), hfilter4(line, idx + j, wpair + j));
    }
    hfilterScalar(line, idx + j, wpair + j, n - j, out + j);
}

__attribute__((target("ssse3,sse4.1"))) __m128i roundShift4(__m128i v, __m128i half, __m128i shift)
{
    return _mm_min_epi32(_mm_sra_epi32(_mm_add_epi32(v, half), shift), _mm_set1_epi32(1023));
}

__attribute__((target("ssse3,sse4.1"))) void hfilterRoundSse(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair, int n, std::uint16_t* out, int shift)
{
    __m128i const half = _mm_set1_epi32(1 << (shift - 1));
    __m128i const sh = _mm_cvtsi32_si128(shift);
    int j = 0;
    for (; j + 8 <= n; j += 8)
    {
        __m128i const a = roundShift4(hfilter4(line, idx + j, wpair + j), half, sh);
        __m128i const b = roundShift4(hfilter4(line, idx + j + 4, wpair + j + 4), half, sh);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + j), _mm_packus_epi32(a, b));
    }
    hfilterRoundScalar(line, idx + j, wpair + j, n - j, out + j, shift);
}

__attribute__((target("ssse3,sse4.1"))) void hfilterRoundPairsSse(std::uint16_t const* line, std::int32_t const* wpair, int n, std::uint16_t* out, int shift)
{
    __m128i const half = _mm_set1_epi32(1 << (shift - 1));
    __m128i const sh = _mm_cvtsi32_si128(shift);
    int j = 0;
    for (; j + 8 <= n; j += 8)
    {
        // Eight neighbours in a row are four pairs, one per 32-bit lane.
        __m128i const a = _mm_madd_epi16(ld(line + 2 * j), _mm_loadu_si128(reinterpret_cast<__m128i const*>(wpair + j)));
        __m128i const b = _mm_madd_epi16(ld(line + 2 * j + 8), _mm_loadu_si128(reinterpret_cast<__m128i const*>(wpair + j + 4)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + j), _mm_packus_epi32(roundShift4(a, half, sh), roundShift4(b, half, sh)));
    }
    hfilterRoundPairsScalar(line + 2 * j, wpair + j, n - j, out + j, shift);
}

// h0·(1024 − wy) + h1·wy = h0·1024 + (h1 − h0)·wy, exact in 32 bits (both ≤ 1023·2^20).
__attribute__((target("ssse3,sse4.1"))) __m128i vcombine4(std::int32_t const* h0, std::int32_t const* h1, __m128i w)
{
    __m128i const a = _mm_loadu_si128(reinterpret_cast<__m128i const*>(h0));
    __m128i const b = _mm_loadu_si128(reinterpret_cast<__m128i const*>(h1));
    __m128i const v = _mm_add_epi32(_mm_add_epi32(_mm_slli_epi32(a, 10), _mm_mullo_epi32(_mm_sub_epi32(b, a), w)), _mm_set1_epi32(1 << 19));
    return _mm_min_epi32(_mm_srai_epi32(v, 20), _mm_set1_epi32(1023));
}

__attribute__((target("ssse3,sse4.1"))) void vcombineSse(std::int32_t const* h0, std::int32_t const* h1, int wy, int n, std::uint16_t* out)
{
    __m128i const w = _mm_set1_epi32(wy);
    int j = 0;
    for (; j + 8 <= n; j += 8)
    {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + j), _mm_packus_epi32(vcombine4(h0 + j, h1 + j, w), vcombine4(h0 + j + 4, h1 + j + 4, w)));
    }
    vcombineScalar(h0 + j, h1 + j, wy, n - j, out + j);
}

// x / 255 for x ≤ 1023·255 + 127, exactly: (x·257 + 257 + (x >> 8)) >> 16 (all of that range
// checked), in 32 bits.
__attribute__((target("ssse3,sse4.1"))) __m128i div255(__m128i x)
{
    __m128i const t = _mm_add_epi32(_mm_add_epi32(_mm_slli_epi32(x, 8), x), _mm_add_epi32(_mm_srli_epi32(x, 8), _mm_set1_epi32(257)));
    return _mm_srli_epi32(t, 16);
}

__attribute__((target("ssse3,sse4.1"))) void blend255Sse(std::uint16_t* dst, std::uint16_t const* src, std::uint8_t const* alpha, int n)
{
    __m128i const full = _mm_set1_epi16(255);
    __m128i const half = _mm_set1_epi32(127);
    int i = 0;
    for (; i + 8 <= n; i += 8)
    {
        __m128i const d = _mm_loadu_si128(reinterpret_cast<__m128i const*>(dst + i));
        __m128i const s = _mm_loadu_si128(reinterpret_cast<__m128i const*>(src + i));
        __m128i const a = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<__m128i const*>(alpha + i)));
        __m128i const na = _mm_sub_epi16(full, a);
        __m128i const lo = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(s, d), _mm_unpacklo_epi16(a, na)), half);
        __m128i const hi = _mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(s, d), _mm_unpackhi_epi16(a, na)), half);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_packus_epi32(div255(lo), div255(hi)));
    }
    blend255Scalar(dst + i, src + i, alpha + i, n - i);
}

// Luma of a group: field 1 of words 0 and 2, fields 0 and 2 of words 1 and 3.
__attribute__((target("ssse3,sse4.1"))) void lumaSumsSse(std::uint8_t const* line, int groups, std::uint32_t* out)
{
    __m128i const mask = _mm_set1_epi32(0x3ff);
    for (int g = 0; g < groups; ++g)
    {
        __m128i const w = _mm_loadu_si128(reinterpret_cast<__m128i const*>(line + static_cast<std::size_t>(g) * 16u));
        __m128i A, B, C;
        MV_FIELDS(w, mask, A, B, C);
        __m128i const l = _mm_blend_epi16(B, _mm_add_epi32(A, C), 0xcc);
        __m128i const h = _mm_hadd_epi32(l, l);
        out[g] = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_hadd_epi32(h, h)));
    }
}

// ---------------------------------------------------------------- AVX2

__attribute__((target("avx2"))) __m256i both(__m128i m)
{
    return _mm256_broadcastsi128_si256(m);
}

template <bool sum>
__attribute__((target("avx2"))) void unpackAvx2T(std::uint8_t const* line, std::uint8_t const* line1, int g0, int g1, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr)
{
    __m256i const mask = _mm256_set1_epi32(sum ? 0x7ff : 0x3ff);
    __m256i const outer = _mm256_set1_epi32(0x3ff003ff);
    __m256i const inner = _mm256_set1_epi32(0x3ff);
    __m256i const yA = both(_mm_setr_epi8(Z, Z, 4, 5, Z, Z, Z, Z, 12, 13, Z, Z, Z, Z, Z, Z));
    __m256i const yB = both(_mm_setr_epi8(0, 1, Z, Z, Z, Z, 8, 9, Z, Z, Z, Z, Z, Z, Z, Z));
    __m256i const yC = both(_mm_setr_epi8(Z, Z, Z, Z, 4, 5, Z, Z, Z, Z, 12, 13, Z, Z, Z, Z));
    // Cb in bytes 0–5 and Cr in bytes 8–13 of each lane.
    __m256i const cA = both(_mm_setr_epi8(0, 1, Z, Z, Z, Z, Z, Z, Z, Z, 8, 9, Z, Z, Z, Z));
    __m256i const cB = both(_mm_setr_epi8(Z, Z, 4, 5, Z, Z, Z, Z, Z, Z, Z, Z, 12, 13, Z, Z));
    __m256i const cC = both(_mm_setr_epi8(Z, Z, Z, Z, 8, 9, Z, Z, 0, 1, Z, Z, Z, Z, Z, Z));
    int g = g0;
    for (; g + 2 <= g1; g += 2)
    {
        __m256i const w = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(line + static_cast<std::size_t>(g) * 16u));
        __m256i A, B, C;
        if constexpr (sum)
        {
            __m256i const v = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(line1 + static_cast<std::size_t>(g) * 16u));
            __m256i const ac = _mm256_add_epi32(_mm256_and_si256(w, outer), _mm256_and_si256(v, outer));
            A = _mm256_and_si256(ac, mask);
            B = _mm256_add_epi32(_mm256_and_si256(_mm256_srli_epi32(w, 10), inner), _mm256_and_si256(_mm256_srli_epi32(v, 10), inner));
            C = _mm256_srli_epi32(ac, 20);
        }
        else
        {
            A = _mm256_and_si256(w, mask);
            B = _mm256_and_si256(_mm256_srli_epi32(w, 10), mask);
            C = _mm256_and_si256(_mm256_srli_epi32(w, 20), mask);
        }
        __m256i const yy = _mm256_or_si256(_mm256_or_si256(_mm256_shuffle_epi8(A, yA), _mm256_shuffle_epi8(B, yB)), _mm256_shuffle_epi8(C, yC));
        __m256i const cc = _mm256_or_si256(_mm256_or_si256(_mm256_shuffle_epi8(A, cA), _mm256_shuffle_epi8(B, cB)), _mm256_shuffle_epi8(C, cC));
        // The second group's store overwrites the slack of the first.
        _mm_storeu_si128(reinterpret_cast<__m128i*>(y + g * 6), _mm256_castsi256_si128(yy));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(y + g * 6 + 6), _mm256_extracti128_si256(yy, 1));
        __m128i const c0 = _mm256_castsi256_si128(cc);
        __m128i const c1 = _mm256_extracti128_si256(cc, 1);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(cb + g * 3), c0);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(cb + g * 3 + 3), c1);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(cr + g * 3), _mm_unpackhi_epi64(c0, c0));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(cr + g * 3 + 3), _mm_unpackhi_epi64(c1, c1));
    }
    unpackSseT<sum>(line, line1, g, g1, y, cb, cr);
}

__attribute__((target("avx2"))) void unpackAvx2(std::uint8_t const* line, int g0, int g1, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr)
{
    unpackAvx2T<false>(line, nullptr, g0, g1, y, cb, cr);
}

__attribute__((target("avx2"))) void unpackSumAvx2(std::uint8_t const* line0, std::uint8_t const* line1, int g0, int g1, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr)
{
    unpackAvx2T<true>(line0, line1, g0, g1, y, cb, cr);
}

__attribute__((target("avx2"))) void packAvx2(std::uint16_t const* y, std::uint16_t const* cb, std::uint16_t const* cr, int g0, int g1, std::uint8_t* line)
{
    __m256i const mask = _mm256_set1_epi16(0x3ff);
    PackMasks const m = packMasks();
    __m256i const f0y = both(m.f0y), f0c = both(m.f0c), f1y = both(m.f1y), f1c = both(m.f1c), f2y = both(m.f2y), f2c = both(m.f2c);
    int g = g0;
    for (; g + 2 <= g1; g += 2)
    {
        __m256i const yy = _mm256_and_si256(_mm256_inserti128_si256(_mm256_castsi128_si256(ld(y + g * 6)), ld(y + g * 6 + 6), 1), mask);
        __m128i const c0 = _mm_unpacklo_epi64(ldl(cb + g * 3), ldl(cr + g * 3));
        __m128i const c1 = _mm_unpacklo_epi64(ldl(cb + g * 3 + 3), ldl(cr + g * 3 + 3));
        __m256i const cc = _mm256_and_si256(_mm256_inserti128_si256(_mm256_castsi128_si256(c0), c1, 1), mask);
        __m256i const a = _mm256_or_si256(_mm256_shuffle_epi8(yy, f0y), _mm256_shuffle_epi8(cc, f0c));
        __m256i const b = _mm256_or_si256(_mm256_shuffle_epi8(yy, f1y), _mm256_shuffle_epi8(cc, f1c));
        __m256i const c = _mm256_or_si256(_mm256_shuffle_epi8(yy, f2y), _mm256_shuffle_epi8(cc, f2c));
        __m256i const w = _mm256_or_si256(a, _mm256_or_si256(_mm256_slli_epi32(b, 10), _mm256_slli_epi32(c, 20)));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(line + static_cast<std::size_t>(g) * 16u), w);
    }
    packSse(y, cb, cr, g, g1, line);
}

__attribute__((target("avx2"))) __m256i div255x8(__m256i x)
{
    __m256i const t = _mm256_add_epi32(_mm256_add_epi32(_mm256_slli_epi32(x, 8), x), _mm256_add_epi32(_mm256_srli_epi32(x, 8), _mm256_set1_epi32(257)));
    return _mm256_srli_epi32(t, 16);
}

__attribute__((target("avx2"))) void blend255Avx2(std::uint16_t* dst, std::uint16_t const* src, std::uint8_t const* alpha, int n)
{
    __m256i const full = _mm256_set1_epi16(255);
    __m256i const half = _mm256_set1_epi32(127);
    int i = 0;
    for (; i + 16 <= n; i += 16)
    {
        __m256i const d = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(dst + i));
        __m256i const s = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(src + i));
        __m256i const a = _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<__m128i const*>(alpha + i)));
        __m256i const na = _mm256_sub_epi16(full, a);
        // In-lane unpacks and the in-lane pack keep the order.
        __m256i const lo = _mm256_add_epi32(_mm256_madd_epi16(_mm256_unpacklo_epi16(s, d), _mm256_unpacklo_epi16(a, na)), half);
        __m256i const hi = _mm256_add_epi32(_mm256_madd_epi16(_mm256_unpackhi_epi16(s, d), _mm256_unpackhi_epi16(a, na)), half);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), _mm256_packus_epi32(div255x8(lo), div255x8(hi)));
    }
    blend255Sse(dst + i, src + i, alpha + i, n - i);
}

__attribute__((target("avx2"))) __m256i lumaLanes(std::uint8_t const* p)
{
    __m256i const mask = _mm256_set1_epi32(0x3ff);
    __m256i const w = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(p));
    __m256i const A = _mm256_and_si256(w, mask);
    __m256i const B = _mm256_and_si256(_mm256_srli_epi32(w, 10), mask);
    __m256i const C = _mm256_and_si256(_mm256_srli_epi32(w, 20), mask);
    return _mm256_blend_epi32(B, _mm256_add_epi32(A, C), 0xaa);
}

__attribute__((target("avx2"))) void lumaSumsAvx2(std::uint8_t const* line, int groups, std::uint32_t* out)
{
    // Four groups per step: two hadds leave g0 g2 g0 g2 | g1 g3 g1 g3.
    __m256i const order = _mm256_setr_epi32(0, 4, 1, 5, 0, 0, 0, 0);
    int g = 0;
    for (; g + 4 <= groups; g += 4)
    {
        __m256i const a = lumaLanes(line + static_cast<std::size_t>(g) * 16u);
        __m256i const b = lumaLanes(line + static_cast<std::size_t>(g) * 16u + 32u);
        __m256i const h = _mm256_hadd_epi32(a, b);
        __m256i const s = _mm256_permutevar8x32_epi32(_mm256_hadd_epi32(h, h), order);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + g), _mm256_castsi256_si128(s));
    }
    lumaSumsSse(line + static_cast<std::size_t>(g) * 16u, groups - g, out + g);
}

__attribute__((target("avx2"))) __m256i hfilter8(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair)
{
    // One 32-bit gather fetches both neighbours of each output (line[i], line[i + 1]).
    __m256i const pairs = _mm256_i32gather_epi32(reinterpret_cast<int const*>(line), _mm256_loadu_si256(reinterpret_cast<__m256i const*>(idx)), 2);
    return _mm256_madd_epi16(pairs, _mm256_loadu_si256(reinterpret_cast<__m256i const*>(wpair)));
}

__attribute__((target("avx2"))) void hfilterAvx2(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair, int n, std::int32_t* out)
{
    int j = 0;
    for (; j + 8 <= n; j += 8)
    {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + j), hfilter8(line, idx + j, wpair + j));
    }
    hfilterScalar(line, idx + j, wpair + j, n - j, out + j);
}

__attribute__((target("avx2"))) __m256i roundShift8(__m256i v, __m256i half, __m128i shift)
{
    return _mm256_min_epi32(_mm256_sra_epi32(_mm256_add_epi32(v, half), shift), _mm256_set1_epi32(1023));
}

__attribute__((target("avx2"))) void hfilterRoundAvx2(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair, int n, std::uint16_t* out, int shift)
{
    __m256i const half = _mm256_set1_epi32(1 << (shift - 1));
    __m128i const sh = _mm_cvtsi32_si128(shift);
    int j = 0;
    for (; j + 16 <= n; j += 16)
    {
        __m256i const a = roundShift8(hfilter8(line, idx + j, wpair + j), half, sh);
        __m256i const b = roundShift8(hfilter8(line, idx + j + 8, wpair + j + 8), half, sh);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + j), _mm256_permute4x64_epi64(_mm256_packus_epi32(a, b), 0xd8));
    }
    hfilterRoundSse(line, idx + j, wpair + j, n - j, out + j, shift);
}

__attribute__((target("avx2"))) void hfilterRoundPairsAvx2(std::uint16_t const* line, std::int32_t const* wpair, int n, std::uint16_t* out, int shift)
{
    __m256i const half = _mm256_set1_epi32(1 << (shift - 1));
    __m128i const sh = _mm_cvtsi32_si128(shift);
    int j = 0;
    for (; j + 16 <= n; j += 16)
    {
        __m256i const a = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<__m256i const*>(line + 2 * j)), _mm256_loadu_si256(reinterpret_cast<__m256i const*>(wpair + j)));
        __m256i const b = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<__m256i const*>(line + 2 * j + 16)), _mm256_loadu_si256(reinterpret_cast<__m256i const*>(wpair + j + 8)));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + j), _mm256_permute4x64_epi64(_mm256_packus_epi32(roundShift8(a, half, sh), roundShift8(b, half, sh)), 0xd8));
    }
    hfilterRoundPairsSse(line + 2 * j, wpair + j, n - j, out + j, shift);
}

__attribute__((target("avx2"))) __m256i vcombine8(std::int32_t const* h0, std::int32_t const* h1, __m256i w)
{
    __m256i const a = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(h0));
    __m256i const b = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(h1));
    __m256i const v = _mm256_add_epi32(_mm256_add_epi32(_mm256_slli_epi32(a, 10), _mm256_mullo_epi32(_mm256_sub_epi32(b, a), w)), _mm256_set1_epi32(1 << 19));
    return _mm256_min_epi32(_mm256_srai_epi32(v, 20), _mm256_set1_epi32(1023));
}

__attribute__((target("avx2"))) void vcombineAvx2(std::int32_t const* h0, std::int32_t const* h1, int wy, int n, std::uint16_t* out)
{
    __m256i const w = _mm256_set1_epi32(wy);
    int j = 0;
    for (; j + 16 <= n; j += 16)
    {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + j),
            _mm256_permute4x64_epi64(_mm256_packus_epi32(vcombine8(h0 + j, h1 + j, w), vcombine8(h0 + j + 8, h1 + j + 8, w)), 0xd8));
    }
    vcombineSse(h0 + j, h1 + j, wy, n - j, out + j);
}
#endif

Kernels makeScalar()
{
    return Kernels{Level::Scalar, unpackScalar, packScalar, hfilterScalar, hfilterRoundScalar, vcombineScalar, hfilterRoundPairsScalar, blend255Scalar, unpackSumScalar, lumaSumsScalar};
}
} // namespace

char const* levelName(Level level)
{
    switch (level)
    {
    case Level::Avx2:
        return "avx2";
    case Level::Ssse3:
        return "sse4";
    default:
        return "scalar";
    }
}

Level detectLevel()
{
    Level best = Level::Scalar;
#if defined(MV_X86)
    __builtin_cpu_init();
    if (__builtin_cpu_supports("ssse3") && __builtin_cpu_supports("sse4.1"))
    {
        best = Level::Ssse3;
    }
    if (best == Level::Ssse3 && __builtin_cpu_supports("avx2"))
    {
        best = Level::Avx2;
    }
#endif
    if (char const* cap = std::getenv("MV_SIMD"); cap != nullptr)
    {
        std::string const c = cap;
        Level const limit = c == "scalar" ? Level::Scalar : (c == "ssse3" || c == "sse4") ? Level::Ssse3 : Level::Avx2;
        best = std::min(best, limit);
    }
    return best;
}

Kernels const& kernels(Level level)
{
    static Kernels const scalar = makeScalar();
#if defined(MV_X86)
    static Kernels const sse{Level::Ssse3, unpackSse, packSse, hfilterSse, hfilterRoundSse, vcombineSse, hfilterRoundPairsSse, blend255Sse, unpackSumSse, lumaSumsSse};
    static Kernels const avx2{Level::Avx2, unpackAvx2, packAvx2, hfilterAvx2, hfilterRoundAvx2, vcombineAvx2, hfilterRoundPairsAvx2, blend255Avx2, unpackSumAvx2, lumaSumsAvx2};
    switch (level)
    {
    case Level::Avx2:
        return avx2;
    case Level::Ssse3:
        return sse;
    default:
        return scalar;
    }
#else
    (void)level;
    return scalar;
#endif
}

Kernels const& active()
{
    static Kernels const& chosen = kernels(detectLevel());
    return chosen;
}
} // namespace mv::v210k

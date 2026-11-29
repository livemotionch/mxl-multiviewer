#pragma once

#include <cstdint>
#include <string>

// Row kernels of the CPU compositor (src/media/compose.cpp): v210 groups to Y/Cb/Cr planes and
// back, and the two passes of the bilinear scaler. Each kernel has a scalar twin; the SIMD
// versions (SSSE3, AVX2) are picked at run time (MV_SIMD caps them) and give the same samples
// (tests/unit/test_compose.cpp compares them).
namespace mv::v210k
{
enum class Level : int
{
    Scalar = 0,
    Ssse3 = 1,
    Avx2 = 2,
};

// Slack, in samples, that the kernels may read or write past the end of a plane row: size row
// buffers with it.
constexpr int kSlack = 16;

struct Kernels
{
    Level level = Level::Scalar;
    // Groups [g0, g1) of a packed line (6 pixels, 16 bytes each) into y[6g..], cb[3g..], cr[3g..].
    // May write up to kSlack samples past y[6*g1], cb[3*g1], cr[3*g1].
    void (*unpack)(std::uint8_t const* line, int g0, int g1, std::uint16_t* y, std::uint16_t* cb, std::uint16_t* cr) = nullptr;
    // The reverse, into whole groups [g0, g1) of a packed line. Samples are masked to 10 bits.
    void (*pack)(std::uint16_t const* y, std::uint16_t const* cb, std::uint16_t const* cr, int g0, int g1, std::uint8_t* line) = nullptr;
    // Horizontal pass: out[j] = line[idx[j]]·(1024 − w) + line[idx[j] + 1]·w, with
    // wpair[j] = (1024 − w) | (w << 16). line[idx[j] + 1] must be readable (w is 0 at the edge).
    void (*hfilter)(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair, int n, std::int32_t* out) = nullptr;
    // The same, rounded to a sample: (… + 512) >> 10 (a row tap of weight 0).
    void (*hfilterRound)(std::uint16_t const* line, std::int32_t const* idx, std::int32_t const* wpair, int n, std::uint16_t* out) = nullptr;
    // Vertical pass: (h0·(1024 − wy) + h1·wy + 2^19) >> 20, at most 1023.
    void (*vcombine)(std::int32_t const* h0, std::int32_t const* h1, int wy, int n, std::uint16_t* out) = nullptr;
};

// The best level this CPU has, capped by MV_SIMD (scalar, ssse3, avx2) when it is set.
Level detectLevel();
Kernels const& kernels(Level level);
// kernels(detectLevel()), chosen once.
Kernels const& active();
char const* levelName(Level level);
} // namespace mv::v210k

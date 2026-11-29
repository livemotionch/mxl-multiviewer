#pragma once

#include "media/scale.hpp"
#include "media/v210kernels.hpp"

#include <cstdint>
#include <vector>

namespace mv
{
// One frame of the CPU backend, as layers in z order over the background (§5.4–5.5):
//   Fill   limited-range black (or any colour) over `dst`: a letterbox, or a tile without picture;
//   Packed a v210 source scaled into `place` (bilinear, scaleV210Into()'s samples);
//   Image  a picture already scaled to `dst` (a keyed v210a layer from scaleInto(), or an
//          unpacked frame), laid over what is below as blitTile() does.
struct ComposeLayer
{
    enum class Kind
    {
        Fill,
        Packed,
        Image,
    };
    Kind kind = Kind::Fill;
    PixelRect dst;
    std::uint16_t y = 64;
    std::uint16_t cb = 512;
    std::uint16_t cr = 512;
    Placement place;
    V210View src;
    Bob bob = Bob::Off;
    Frame422 const* image = nullptr;
};

struct ComposeFrame
{
    int width = 0;
    int height = 0;
    std::uint16_t bgY = 64;
    std::uint16_t bgCb = 512;
    std::uint16_t bgCr = 512;
    Frame422 const* background = nullptr; // the canvas raster, or null for the colour
    std::vector<ComposeLayer> layers;
    PreparedOverlay const* overlay = nullptr; // the canvas raster, or null
};

// The 1.4.6 CPU compositor, unchanged: every tile into its own planar image, a planar canvas,
// blitTile() in z order, blendOverlay(), packV210(). The reference the row compositor is
// tested against, and its fallback for geometry it does not plan (odd x or widths).
void composeReference(ComposeFrame const& frame, std::uint8_t* out, int rowBytes);

// Draws a frame straight into the packed output, row by row, with the same samples as
// composeReference(): per row only the visible parts of each layer (opaque layers above hide
// what is below), the overlay's spans, then the row is packed. A 1:1 source whose words line
// up with the output is copied as packed words where the overlay does not touch it.
class RowCompositor
{
public:
    // Per thread (strip) state: line buffers.
    struct Scratch
    {
        std::vector<std::uint16_t> y, cb, cr;              // the output row
        std::vector<std::uint16_t> sy[2], scb[2], scr[2];  // two unpacked source rows
        std::vector<std::int32_t> hy[2], hcb[2], hcr[2];   // their horizontal pass
        std::vector<std::uint8_t> direct;                  // per output group: copied as words
    };

    explicit RowCompositor(v210k::Kernels const& kernels = v210k::active())
        : k_(&kernels)
    {
    }

    // Plans the frame; false when its geometry is not one the row path handles (then use
    // composeReference()). The frame, its sources and overlay must stay valid until draw()
    // returns.
    bool plan(ComposeFrame const& frame);
    // Rows [rowBegin, rowEnd) into `out`; disjoint row ranges may be drawn in parallel, each
    // with its own Scratch.
    void draw(std::uint8_t* out, int rowBytes, int rowBegin, int rowEnd, Scratch& scratch) const;

    // Counters of the last plan (tests, metrics).
    [[nodiscard]] int bands() const
    {
        return static_cast<int>(bands_.size());
    }

private:
    struct Span
    {
        int x0;
        int x1;
    };
    struct Taps
    {
        std::vector<std::int32_t> idx, wpair; // luma, per output column of the tile
        std::vector<std::int32_t> cidx, cwpair; // chroma, per output chroma column
        std::vector<std::int32_t> row0, row1, wy; // per output row of the tile
        int lumaLo = 0, lumaHi = 0;              // source columns read
        int chromaLo = 0, chromaHi = 0;
        bool identity = false;  // 1:1, integer offset: output = source
        int shiftX = 0;         // identity: source x = output x − shiftX
        int shiftY = 0;         //           source row = output row − shiftY
        bool wordsAlign = false; // identity and shiftX a multiple of 6
        bool lumaPairs = false;   // idx[j] = idx[0] + 2j (2:1): neighbours read without a gather
        bool chromaPairs = false;
    };
    struct Layer
    {
        ComposeLayer spec;
        int w = 0, h = 0; // effective size (scaleV210Into()'s max(2, w), max(1, h))
        bool opaque = true;
        Taps taps;
    };
    struct Band
    {
        int y0, y1;
        std::vector<std::vector<Span>> visible; // per layer
    };

    void drawLayerRow(Layer const& layer, std::vector<Span> const& spans, int y, Scratch& s) const;

    v210k::Kernels const* k_;
    ComposeFrame frame_;
    std::vector<Layer> layers_;
    std::vector<Band> bands_;
    // Cached tap tables: recomputed only when a layer's placement or source changes.
    struct TapKey
    {
        Placement place;
        int w = 0, h = 0, srcW = 0, srcH = 0;
        Bob bob = Bob::Off;
        bool operator==(TapKey const& o) const;
    };
    std::vector<std::pair<TapKey, Taps>> tapCache_;
};
} // namespace mv

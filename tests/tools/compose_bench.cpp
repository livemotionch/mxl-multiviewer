// mxl-mv-compose-bench: one thread, ms per frame of the CPU compositor per scene, the 1.4.6
// path (composeReference) against the row compositor at each SIMD level, plus the preview
// scalers and the reader's grain copy with the alarm scan. Sources are 1080p v210 pictures
// (ramps and noise), the layouts are the built-in presets, the overlay is renderOverlay()'s
// UMD labels, as on a head with default tiles.
//
//   mxl-mv-compose-bench [frames=200] [scene filter, e.g. "4x4 1920"]
#include "layout/geometry.hpp"
#include "layout/model.hpp"
#include "media/compose.hpp"
#include "media/frame.hpp"
#include "media/jpeg.hpp"
#include "media/overlay.hpp"
#include "media/preview.hpp"
#include "media/scale.hpp"
#include "media/v210kernels.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace mv;

namespace
{
struct Picture
{
    int width = 0;
    int height = 0;
    int rowBytes = 0;
    std::vector<std::uint8_t> data;
};

Picture makePicture(int width, int height, std::uint32_t seed)
{
    Frame422 f;
    f.allocate(width, height, false);
    std::uint32_t s = seed;
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            s = s * 1664525u + 1013904223u;
            f.y[static_cast<std::size_t>(y * width + x)] = static_cast<std::uint16_t>(64 + (x + y + seed * 37) % 876 + ((s >> 24) & 7));
        }
        for (int c = 0; c < width / 2; ++c)
        {
            f.cb[static_cast<std::size_t>(y * (width / 2) + c)] = static_cast<std::uint16_t>(64 + (c * 3 + seed * 91) % 896);
            f.cr[static_cast<std::size_t>(y * (width / 2) + c)] = static_cast<std::uint16_t>(64 + (y * 5 + seed * 53) % 896);
        }
    }
    Picture p{width, height, static_cast<int>(v210RowBytes(width)), {}};
    p.data.assign(static_cast<std::size_t>(p.rowBytes) * static_cast<std::size_t>(height), 0);
    packV210(f, p.data.data(), p.rowBytes);
    return p;
}

template <typename F>
std::pair<double, double> timeIt(int frames, F&& f)
{
    double best = 1e9;
    double total = 0;
    for (int i = 0; i < frames; ++i)
    {
        auto const t0 = std::chrono::steady_clock::now();
        f();
        double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        best = std::min(best, ms);
        total += ms;
    }
    return {best, total / frames};
}

struct Scene
{
    std::string name;
    ComposeFrame frame;
    PreparedOverlay overlay;
};

Scene makeScene(Layout const& layout, int width, int height, std::vector<Picture> const& pics, int inputs, bool overlayOn)
{
    Scene sc;
    sc.name = layout.name + " " + std::to_string(width) + "x" + std::to_string(height) + " " + std::to_string(inputs) + " in" + (overlayOn ? "" : " no-overlay");
    sc.frame.width = width;
    sc.frame.height = height;
    std::vector<OverlayTile> items;
    for (auto const& tile : layout.tiles)
    {
        auto const px = rectToPixels(tile.rect, width, height);
        OverlayTile item;
        item.rect = px;
        item.umd = tile.umd;
        item.umdText = "Out " + std::to_string(tile.input);
        item.umdFont = umdFontPx(tile.umdFont, height);
        items.push_back(item);
        if (tile.input < 1 || tile.input > inputs)
        {
            ComposeLayer none;
            none.kind = ComposeLayer::Kind::Fill;
            none.dst = px;
            sc.frame.layers.push_back(none);
            continue;
        }
        auto const& pic = pics[static_cast<std::size_t>(tile.input - 1)];
        auto const place = placeTile(pictureRect(px, tile, height), pic.width, pic.height, tile.scale);
        if (place.dst.x != px.x || place.dst.y != px.y || place.dst.w != px.w || place.dst.h != px.h)
        {
            ComposeLayer bars;
            bars.kind = ComposeLayer::Kind::Fill;
            bars.dst = px;
            sc.frame.layers.push_back(bars);
        }
        ComposeLayer layer;
        layer.kind = ComposeLayer::Kind::Packed;
        layer.place = place;
        layer.src = V210View{pic.data.data(), pic.rowBytes, pic.width, pic.height};
        sc.frame.layers.push_back(layer);
    }
    if (overlayOn)
    {
        Overlay ov;
        ov.resize(width, height);
        renderOverlay(ov, items);
        sc.overlay = prepareOverlay(ov.rgba.data(), width, height, width * 4);
        sc.frame.overlay = &sc.overlay;
    }
    return sc;
}
} // namespace

int main(int argc, char** argv)
{
    int const frames = argc > 1 ? std::max(1, std::atoi(argv[1])) : 200;
    std::string const only = argc > 2 ? argv[2] : "";
    std::vector<Picture> pics;
    for (int i = 0; i < 16; ++i)
    {
        pics.push_back(makePicture(1920, 1080, static_cast<std::uint32_t>(i + 1)));
    }
    std::vector<v210k::Level> levels{v210k::Level::Scalar};
    for (auto l : {v210k::Level::Ssse3, v210k::Level::Avx2})
    {
        if (static_cast<int>(l) <= static_cast<int>(v210k::detectLevel()))
        {
            levels.insert(levels.begin(), l);
        }
    }
    std::printf("simd: %s, %d frames per case, ms per frame best / mean\n", v210k::levelName(v210k::detectLevel()), frames);
    std::printf("%-34s %15s", "scene", "1.4.6");
    for (auto l : levels)
    {
        std::printf(" %15s", (std::string("rows ") + v210k::levelName(l)).c_str());
    }
    std::printf("\n");
    auto const presets = builtinPresets(16);
    auto const preset = [&](std::string const& name) { return *std::find_if(presets.begin(), presets.end(), [&](Layout const& l) { return l.name == name; }); };
    struct Case
    {
        char const* layout;
        int w, h, inputs;
        bool overlay;
    };
    Case const cases[] = {
        {"1", 1920, 1080, 1, true},
        {"1", 1920, 1080, 1, false},
        {"2x2", 1920, 1080, 4, true},
        {"3x3", 1920, 1080, 9, true},
        {"4x4", 1920, 1080, 16, true},
        {"4x4", 1920, 1080, 4, true},
        {"2+8", 1920, 1080, 10, true},
        {"4x4", 1920, 1080, 0, true},
        {"1", 960, 540, 1, true},
        {"2x2", 960, 540, 4, true},
        {"4x4", 960, 540, 16, true},
    };
    int const rowBytes = static_cast<int>(v210RowBytes(1920));
    std::vector<std::uint8_t> out(static_cast<std::size_t>(rowBytes) * 1080), check(out.size());
    for (auto const& c : cases)
    {
        auto const sc = makeScene(preset(c.layout), c.w, c.h, pics, c.inputs, c.overlay);
        if (!only.empty() && sc.name.find(only) == std::string::npos)
        {
            continue;
        }
        int const rb = static_cast<int>(v210RowBytes(c.w));
        auto const ref = timeIt(std::max(1, frames / 4), [&] { composeReference(sc.frame, check.data(), rb); });
        std::printf("%-34s %6.2f / %6.2f", sc.name.c_str(), ref.first, ref.second);
        for (auto l : levels)
        {
            RowCompositor rows(v210k::kernels(l));
            RowCompositor::Scratch s;
            auto const t = timeIt(frames, [&] {
                rows.plan(sc.frame);
                rows.draw(out.data(), rb, 0, c.h, s);
            });
            bool const same = std::memcmp(out.data(), check.data(), static_cast<std::size_t>(rb) * static_cast<std::size_t>(c.h)) == 0;
            std::printf(" %6.2f / %6.2f%s", t.first, t.second, same ? "" : " DIFF");
        }
        std::printf("\n");
    }
    if (!only.empty())
    {
        return 0;
    }
    // Previews of a 1080p head: the 1.4.6 path (planar canvas) against packed.
    Frame422 canvas;
    canvas.allocate(1920, 1080, false);
    unpackV210(pics[0].data.data(), rowBytes, canvas);
    std::vector<std::uint8_t> nv12(960 * 540 * 3 / 2);
    V210View const view{pics[0].data.data(), rowBytes, 1920, 1080};
    auto const a = timeIt(std::max(1, frames / 10), [&] { scaleToNv12(canvas, 960, 540, nv12.data()); });
    auto const b = timeIt(std::max(1, frames / 10), [&] { scaleV210ToNv12(view, 960, 540, nv12.data()); });
    std::printf("%-34s %6.2f / %6.2f   packed %6.2f / %6.2f\n", "preview NV12 960x540 (one thread)", a.first, a.second, b.first, b.second);
    auto const j0 = timeIt(std::max(1, frames / 10), [&] { (void)encodePreviewJpeg(canvas, 480, 60); });
    auto const j1 = timeIt(std::max(1, frames / 10), [&] { (void)encodePreviewJpeg(pics[0].data.data(), rowBytes, 1920, 1080, 480, 60); });
    std::printf("%-34s %6.2f / %6.2f   packed %6.2f / %6.2f\n", "preview JPEG 480 wide", j0.first, j0.second, j1.first, j1.second);
    // The reader per grain: copy plus alarm scan (1.4.6), and the scan alone.
    std::vector<std::uint8_t> copy(pics[0].data.size());
    V210Scan scan;
    auto const r0 = timeIt(std::max(1, frames / 4), [&] { copyV210Scan(pics[1].data.data(), copy.data(), rowBytes, 1920, 1080, 32, scan); });
    std::printf("%-34s %6.2f / %6.2f\n", "reader: copy + alarm scan", r0.first, r0.second);
    auto const r1 = timeIt(std::max(1, frames / 4), [&] {
        int n = 0;
        scan.sum = v210LumaSum(pics[2].data.data(), rowBytes, 1920, 1080, 32, &n);
        scan.hash = lumaHash(pics[2].data.data(), rowBytes, 1920, 1080);
    });
    std::printf("%-34s %6.2f / %6.2f\n", "reader: alarm scan in place", r1.first, r1.second);
    return 0;
}

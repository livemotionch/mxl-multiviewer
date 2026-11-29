#include <doctest/doctest.h>

#include "layout/geometry.hpp"
#include "media/compose.hpp"
#include "media/frame.hpp"
#include "media/preview.hpp"
#include "media/scale.hpp"
#include "media/v210kernels.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace mv;

namespace
{
struct Rng
{
    std::uint32_t s;
    std::uint32_t next()
    {
        s = s * 1664525u + 1013904223u;
        return s >> 8;
    }
    int range(int lo, int hi) // [lo, hi]
    {
        return lo + static_cast<int>(next() % static_cast<std::uint32_t>(hi - lo + 1));
    }
};

std::vector<v210k::Level> levels()
{
    std::vector<v210k::Level> out{v210k::Level::Scalar};
    for (auto l : {v210k::Level::Ssse3, v210k::Level::Avx2})
    {
        if (static_cast<int>(l) <= static_cast<int>(v210k::detectLevel()))
        {
            out.push_back(l);
        }
    }
    return out;
}

// A packed picture: smooth ramps plus noise, so filters see real differences; `garbage` sets
// the two unused bits of each word.
struct Picture
{
    int width = 0;
    int height = 0;
    int rowBytes = 0;
    std::vector<std::uint8_t> data;
    V210View view() const
    {
        return V210View{data.data(), rowBytes, width, height};
    }
};

Picture makePicture(int width, int height, Rng& rng, bool garbage = false)
{
    Frame422 f;
    f.allocate(width, height, false);
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            f.y[static_cast<std::size_t>(y * width + x)] = static_cast<std::uint16_t>(std::clamp(64 + (x * 7 + y * 3) % 900 + rng.range(-20, 20), 0, 1023));
        }
        for (int c = 0; c < width / 2; ++c)
        {
            f.cb[static_cast<std::size_t>(y * (width / 2) + c)] = static_cast<std::uint16_t>(rng.range(64, 960));
            f.cr[static_cast<std::size_t>(y * (width / 2) + c)] = static_cast<std::uint16_t>((c * 11 + y * 5) % 1024);
        }
    }
    Picture p;
    p.width = width;
    p.height = height;
    p.rowBytes = static_cast<int>(v210RowBytes(width));
    p.data.assign(static_cast<std::size_t>(p.rowBytes) * static_cast<std::size_t>(height), 0);
    packV210(f, p.data.data(), p.rowBytes);
    if (garbage)
    {
        for (std::size_t i = 3; i < p.data.size(); i += 4)
        {
            p.data[i] = static_cast<std::uint8_t>(p.data[i] | (rng.next() & 0xc0u));
        }
    }
    return p;
}

std::size_t firstDifference(std::vector<std::uint8_t> const& a, std::vector<std::uint8_t> const& b)
{
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (a[i] != b[i])
        {
            return i;
        }
    }
    return a.size();
}
} // namespace

TEST_CASE("v210 row kernels: every SIMD level gives the scalar samples")
{
    Rng rng{7};
    auto const& ref = v210k::kernels(v210k::Level::Scalar);
    for (auto level : levels())
    {
        CAPTURE(v210k::levelName(level));
        auto const& k = v210k::kernels(level);
        for (int round = 0; round < 50; ++round)
        {
            int const groups = rng.range(1, 70);
            std::vector<std::uint8_t> line(static_cast<std::size_t>(groups) * 16u + 64u);
            for (auto& b : line)
            {
                b = static_cast<std::uint8_t>(rng.next());
            }
            int const g0 = rng.range(0, groups - 1);
            int const g1 = rng.range(g0, groups);
            std::vector<std::uint16_t> y0(static_cast<std::size_t>(groups) * 6 + v210k::kSlack), cb0(static_cast<std::size_t>(groups) * 3 + v210k::kSlack),
                cr0(cb0.size());
            auto y1 = y0, cb1 = cb0, cr1 = cr0;
            ref.unpack(line.data(), g0, g1, y0.data(), cb0.data(), cr0.data());
            k.unpack(line.data(), g0, g1, y1.data(), cb1.data(), cr1.data());
            CHECK(std::equal(y0.begin() + g0 * 6, y0.begin() + g1 * 6, y1.begin() + g0 * 6));
            CHECK(std::equal(cb0.begin() + g0 * 3, cb0.begin() + g1 * 3, cb1.begin() + g0 * 3));
            CHECK(std::equal(cr0.begin() + g0 * 3, cr0.begin() + g1 * 3, cr1.begin() + g0 * 3));
            // Pack: any 16-bit input, masked to 10 bits.
            for (auto* v : {&y0, &cb0, &cr0})
            {
                for (auto& s : *v)
                {
                    s = static_cast<std::uint16_t>(rng.next());
                }
            }
            std::vector<std::uint8_t> p0(line.size(), 0xaa), p1(line.size(), 0xaa);
            ref.pack(y0.data(), cb0.data(), cr0.data(), g0, g1, p0.data());
            k.pack(y0.data(), cb0.data(), cr0.data(), g0, g1, p1.data());
            CHECK(firstDifference(p0, p1) == p0.size());
            // Filters on 10-bit samples with random taps (w = 0 at the last sample).
            int const size = rng.range(2, 400);
            int const n = rng.range(0, 300);
            std::vector<std::uint16_t> src(static_cast<std::size_t>(size) + v210k::kSlack);
            for (auto& s : src)
            {
                s = static_cast<std::uint16_t>(rng.next() & 0x3ffu);
            }
            std::vector<std::int32_t> idx(static_cast<std::size_t>(n)), wp(static_cast<std::size_t>(n));
            for (int j = 0; j < n; ++j)
            {
                int const i = rng.range(0, size - 1);
                auto const w = static_cast<std::uint32_t>(i == size - 1 ? 0 : rng.range(0, 1024));
                idx[static_cast<std::size_t>(j)] = i;
                wp[static_cast<std::size_t>(j)] = static_cast<std::int32_t>((1024u - w) | (w << 16));
            }
            std::vector<std::int32_t> h0(static_cast<std::size_t>(n) + 8), h1(h0.size()), g(h0.size()), gg(h0.size());
            ref.hfilter(src.data(), idx.data(), wp.data(), n, h0.data());
            k.hfilter(src.data(), idx.data(), wp.data(), n, h1.data());
            CHECK(std::equal(h0.begin(), h0.begin() + n, h1.begin()));
            std::vector<std::uint16_t> r0(static_cast<std::size_t>(n) + 8), r1(r0.size());
            ref.hfilterRound(src.data(), idx.data(), wp.data(), n, r0.data(), 10);
            k.hfilterRound(src.data(), idx.data(), wp.data(), n, r1.data(), 10);
            CHECK(std::equal(r0.begin(), r0.begin() + n, r1.begin()));
            for (int shift : {10, 11})
            {
                std::vector<std::uint16_t> wide(src.size());
                for (auto& v : wide)
                {
                    v = static_cast<std::uint16_t>(rng.next() % (shift == 10 ? 1024u : 2047u));
                }
                ref.hfilterRound(wide.data(), idx.data(), wp.data(), n, r0.data(), shift);
                k.hfilterRound(wide.data(), idx.data(), wp.data(), n, r1.data(), shift);
                CHECK(std::equal(r0.begin(), r0.begin() + n, r1.begin()));
                int const pairs = std::min(n, (size - 1) / 2);
                ref.hfilterRoundPairs(wide.data(), wp.data(), pairs, r0.data(), shift);
                k.hfilterRoundPairs(wide.data(), wp.data(), pairs, r1.data(), shift);
                CHECK(std::equal(r0.begin(), r0.begin() + pairs, r1.begin()));
            }
            {
                std::vector<std::uint8_t> other(line.size());
                for (auto& b : other)
                {
                    b = static_cast<std::uint8_t>(rng.next());
                }
                std::vector<std::uint16_t> sy0(y0.size()), scb0(cb0.size()), scr0(cr0.size());
                auto sy1 = sy0, scb1 = scb0, scr1 = scr0;
                ref.unpackSum(line.data(), other.data(), g0, g1, sy0.data(), scb0.data(), scr0.data());
                k.unpackSum(line.data(), other.data(), g0, g1, sy1.data(), scb1.data(), scr1.data());
                CHECK(std::equal(sy0.begin() + g0 * 6, sy0.begin() + g1 * 6, sy1.begin() + g0 * 6));
                CHECK(std::equal(scb0.begin() + g0 * 3, scb0.begin() + g1 * 3, scb1.begin() + g0 * 3));
                CHECK(std::equal(scr0.begin() + g0 * 3, scr0.begin() + g1 * 3, scr1.begin() + g0 * 3));
                // The sum of the unpacked lines.
                std::vector<std::uint16_t> oy(y0.size()), ocb(cb0.size()), ocr(cr0.size()), ly(y0.size()), lcb(cb0.size()), lcr(cr0.size());
                ref.unpack(line.data(), g0, g1, ly.data(), lcb.data(), lcr.data());
                ref.unpack(other.data(), g0, g1, oy.data(), ocb.data(), ocr.data());
                bool sums = true;
                for (int i = g0 * 6; i < g1 * 6; ++i)
                {
                    sums = sums && sy0[static_cast<std::size_t>(i)] == ly[static_cast<std::size_t>(i)] + oy[static_cast<std::size_t>(i)];
                }
                CHECK(sums);
            }
            {
                std::vector<std::uint32_t> s0(static_cast<std::size_t>(groups) + 4), s1(s0.size());
                ref.lumaSums(line.data(), groups, s0.data());
                k.lumaSums(line.data(), groups, s1.data());
                CHECK(std::equal(s0.begin(), s0.begin() + groups, s1.begin()));
            }
            {
                // Overlay blend: every alpha and sample extreme, then random.
                int const m = rng.range(0, 300);
                std::vector<std::uint16_t> d0(static_cast<std::size_t>(m)), sv(static_cast<std::size_t>(m));
                std::vector<std::uint8_t> av(static_cast<std::size_t>(m));
                for (int i = 0; i < m; ++i)
                {
                    d0[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>(i % 3 == 0 ? 1023 : rng.next() & 0x3ffu);
                    sv[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>(i % 5 == 0 ? 1023 : rng.next() & 0x3ffu);
                    av[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(i % 7 == 0 ? 255 : i % 11 == 0 ? 0 : rng.next());
                }
                auto d1 = d0;
                ref.blend255(d0.data(), sv.data(), av.data(), m);
                k.blend255(d1.data(), sv.data(), av.data(), m);
                CHECK(d0 == d1);
            }
            std::reverse_copy(h0.begin(), h0.begin() + n, g.begin());
            int const wy = rng.range(0, 1024);
            ref.vcombine(h0.data(), g.data(), wy, n, r0.data());
            k.vcombine(h0.data(), g.data(), wy, n, r1.data());
            CHECK(std::equal(r0.begin(), r0.begin() + n, r1.begin()));
        }
    }
}

TEST_CASE("v210 row kernels: unpack and pack round trip")
{
    Rng rng{3};
    auto const p = makePicture(1920, 2, rng);
    for (auto level : levels())
    {
        auto const& k = v210k::kernels(level);
        std::vector<std::uint16_t> y(1920 + v210k::kSlack), cb(960 + v210k::kSlack), cr(960 + v210k::kSlack);
        k.unpack(p.data.data(), 0, 320, y.data(), cb.data(), cr.data());
        std::vector<std::uint16_t> ry(1920), rcb(960), rcr(960);
        unpackV210Line(p.data.data(), 1920, ry.data(), rcb.data(), rcr.data());
        CHECK(std::equal(ry.begin(), ry.end(), y.begin()));
        CHECK(std::equal(rcb.begin(), rcb.end(), cb.begin()));
        std::vector<std::uint8_t> out(static_cast<std::size_t>(p.rowBytes), 0);
        k.pack(y.data(), cb.data(), cr.data(), 0, 320, out.data());
        CHECK(std::memcmp(out.data(), p.data.data(), 320 * 16) == 0);
    }
}

namespace
{
// A random multiviewer frame: grid-like tiles from the layout geometry (fit, fill), some
// letterboxed, some without picture, some keyed layers, 1:1 tiles, an overlay with spans.
struct Scene
{
    std::vector<Picture> pictures;
    std::vector<Frame422> images;
    Frame422 background;
    PreparedOverlay overlay;
    std::vector<std::uint8_t> rgba;
    ComposeFrame frame;
};

void buildScene(Scene& sc, Rng& rng, int width, int height)
{
    sc.frame = ComposeFrame{};
    sc.frame.width = width;
    sc.frame.height = height;
    sc.frame.bgY = static_cast<std::uint16_t>(rng.range(64, 940));
    sc.frame.bgCb = static_cast<std::uint16_t>(rng.range(64, 960));
    sc.frame.bgCr = static_cast<std::uint16_t>(rng.range(64, 960));
    if (rng.range(0, 3) == 0)
    {
        sc.background.allocate(width, height, false);
        for (auto& v : sc.background.y)
        {
            v = static_cast<std::uint16_t>(rng.range(0, 1023));
        }
        for (auto& v : sc.background.cb)
        {
            v = static_cast<std::uint16_t>(rng.range(0, 1023));
        }
        sc.frame.background = &sc.background;
    }
    int const tiles = rng.range(1, 12);
    sc.pictures.clear();
    sc.pictures.reserve(static_cast<std::size_t>(tiles));
    sc.images.clear();
    sc.images.reserve(static_cast<std::size_t>(tiles));
    for (int t = 0; t < tiles; ++t)
    {
        NormRect rect{rng.range(0, 80) / 100.0, rng.range(0, 80) / 100.0, rng.range(5, 100) / 100.0, rng.range(5, 100) / 100.0};
        if (rng.range(0, 3) == 0)
        {
            int const cols = rng.range(1, 5);
            int const c = rng.range(0, cols - 1);
            int const r = rng.range(0, cols - 1);
            rect = NormRect{static_cast<double>(c) / cols, static_cast<double>(r) / cols, 1.0 / cols, 1.0 / cols};
        }
        auto const px = rectToPixels(rect, width, height);
        int const kind = rng.range(0, 9);
        if (kind == 0)
        {
            ComposeLayer solid;
            solid.kind = ComposeLayer::Kind::Fill;
            solid.dst = px;
            sc.frame.layers.push_back(solid);
            continue;
        }
        int srcW = rng.range(1, 4) == 1 ? px.w : rng.range(2, 260);
        int srcH = rng.range(1, 4) == 1 ? px.h : rng.range(2, 160);
        if (kind == 1)
        {
            // 1:1, words lined up or not.
            srcW = px.w + rng.range(0, 2) * 6;
            srcH = px.h + rng.range(0, 3);
        }
        if (rng.range(0, 5) == 0)
        {
            srcH &= ~1; // interlaced sources have even heights
        }
        sc.pictures.push_back(makePicture(srcW, std::max(2, srcH), rng, rng.range(0, 1) == 1));
        auto const& pic = sc.pictures.back();
        auto const mode = rng.range(0, 1) == 0 ? ScaleMode::Fit : ScaleMode::Fill;
        auto place = placeTile(px, pic.width, pic.height, mode);
        if (kind == 1)
        {
            place.dst = {px.x, px.y, px.w, px.h};
            place.srcX = static_cast<float>(rng.range(0, 1) * 6);
            place.srcY = static_cast<float>(rng.range(0, 2));
            place.srcW = static_cast<float>(px.w);
            place.srcH = static_cast<float>(px.h);
            if (place.dst.y + place.dst.h > height)
            {
                place.dst.h = height - place.dst.y;
                place.srcH = static_cast<float>(place.dst.h);
            }
        }
        bool const letterbox = place.dst.x != px.x || place.dst.y != px.y || place.dst.w != px.w || place.dst.h != px.h;
        if (letterbox)
        {
            ComposeLayer bars;
            bars.kind = ComposeLayer::Kind::Fill;
            bars.dst = px;
            sc.frame.layers.push_back(bars);
        }
        Bob const bob = pic.height % 2 == 0 && rng.range(0, 4) == 0 ? (rng.range(0, 1) == 0 ? Bob::Top : Bob::Bottom) : Bob::Off;
        if (kind == 2)
        {
            // A keyed layer (v210a): scaleInto() into an image with a key.
            Frame422 src;
            src.allocate(pic.width, pic.height, true);
            unpackV210(pic.data.data(), pic.rowBytes, src);
            for (auto& a : src.a)
            {
                int const r = rng.range(0, 4);
                a = static_cast<std::uint16_t>(r == 0 ? 0 : r == 1 ? 1023 : rng.range(0, 1023));
            }
            Frame422 image;
            int const w = std::max(2, place.dst.w);
            int const h = std::max(1, place.dst.h);
            image.allocate(w, h, true);
            Placement local = place;
            local.dst = {0, 0, w, h};
            scaleInto(image, local, src, bob);
            sc.images.push_back(std::move(image));
            ComposeLayer layer;
            layer.kind = ComposeLayer::Kind::Image;
            layer.dst = place.dst;
            layer.image = &sc.images.back();
            sc.frame.layers.push_back(layer);
            continue;
        }
        ComposeLayer layer;
        layer.kind = ComposeLayer::Kind::Packed;
        layer.place = place;
        layer.src = pic.view();
        layer.bob = kind == 1 ? Bob::Off : bob;
        sc.frame.layers.push_back(layer);
    }
    sc.frame.overlay = nullptr;
    if (rng.range(0, 2) != 0)
    {
        sc.rgba.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 0);
        int const boxes = rng.range(1, 8);
        for (int b = 0; b < boxes; ++b)
        {
            int const x0 = rng.range(0, width - 1);
            int const y0 = rng.range(0, height - 1);
            int const x1 = std::min(width, x0 + rng.range(1, width / 2));
            int const y1 = std::min(height, y0 + rng.range(1, height / 3));
            int const alpha = rng.range(0, 2) == 0 ? 255 : rng.range(1, 254);
            for (int y = y0; y < y1; ++y)
            {
                for (int x = x0; x < x1; ++x)
                {
                    auto* p = sc.rgba.data() + (static_cast<std::size_t>(y) * width + x) * 4;
                    p[0] = static_cast<std::uint8_t>(rng.next());
                    p[1] = static_cast<std::uint8_t>(rng.next());
                    p[2] = static_cast<std::uint8_t>(rng.next());
                    p[3] = static_cast<std::uint8_t>(rng.range(0, 6) == 0 ? 0 : alpha);
                }
            }
        }
        sc.overlay = prepareOverlay(sc.rgba.data(), width, height, width * 4);
        sc.frame.overlay = &sc.overlay;
    }
}
} // namespace

TEST_CASE("row compositor: the same bytes as the 1.4.6 CPU compositor")
{
    Rng rng{20261129};
    int const sizes[][2] = {{192, 108}, {96, 54}, {200, 60}, {130, 40}, {1920, 32}, {384, 216}};
    int planned = 0;
    for (int round = 0; round < 240; ++round)
    {
        auto const* size = sizes[round % 6];
        Scene sc;
        buildScene(sc, rng, size[0], size[1]);
        int const rowBytes = static_cast<int>(v210RowBytes(size[0]));
        std::vector<std::uint8_t> want(static_cast<std::size_t>(rowBytes) * static_cast<std::size_t>(size[1]), 0x55);
        composeReference(sc.frame, want.data(), rowBytes);
        for (auto level : levels())
        {
            CAPTURE(round);
            CAPTURE(v210k::levelName(level));
            RowCompositor rows(v210k::kernels(level));
            REQUIRE(rows.plan(sc.frame));
            ++planned;
            std::vector<std::uint8_t> got(want.size(), 0xaa);
            RowCompositor::Scratch a;
            RowCompositor::Scratch b;
            // Two strips with their own scratch, as the head's workers draw them.
            int const split = rng.range(0, size[1]);
            rows.draw(got.data(), rowBytes, 0, split, a);
            rows.draw(got.data(), rowBytes, split, size[1], b);
            auto const at = firstDifference(want, got);
            CAPTURE(at);
            CHECK(at == want.size());
            // Planned again (cached taps), the same bytes.
            REQUIRE(rows.plan(sc.frame));
            std::fill(got.begin(), got.end(), 0);
            rows.draw(got.data(), rowBytes, 0, size[1], a);
            CHECK(firstDifference(want, got) == want.size());
        }
    }
    CHECK(planned > 0);
}

TEST_CASE("row compositor: a 1:1 tile is copied as words, the overlay rows are drawn")
{
    Rng rng{11};
    auto const pic = makePicture(1920, 64, rng, true);
    ComposeFrame frame;
    frame.width = 1920;
    frame.height = 64;
    ComposeLayer layer;
    layer.kind = ComposeLayer::Kind::Packed;
    layer.place = placeTile(PixelRect{0, 0, 1920, 64}, 1920, 64, ScaleMode::Fit);
    layer.src = pic.view();
    frame.layers.push_back(layer);
    std::vector<std::uint8_t> rgba(1920 * 64 * 4, 0);
    for (int y = 40; y < 50; ++y)
    {
        for (int x = 100; x < 700; ++x)
        {
            auto* p = rgba.data() + (static_cast<std::size_t>(y) * 1920 + x) * 4;
            p[0] = 200;
            p[3] = 128;
        }
    }
    auto const overlay = prepareOverlay(rgba.data(), 1920, 64, 1920 * 4);
    frame.overlay = &overlay;
    int const rowBytes = static_cast<int>(v210RowBytes(1920));
    std::vector<std::uint8_t> want(static_cast<std::size_t>(rowBytes) * 64), got(want.size());
    composeReference(frame, want.data(), rowBytes);
    RowCompositor rows;
    REQUIRE(rows.plan(frame));
    RowCompositor::Scratch s;
    rows.draw(got.data(), rowBytes, 0, 64, s);
    CHECK(firstDifference(want, got) == want.size());
    // Rows without overlay are the source's words (the unused bits cleared).
    bool same = true;
    for (int i = 0; i < 1920 / 6 * 4; ++i)
    {
        std::uint32_t a, b;
        std::memcpy(&a, got.data() + i * 4, 4);
        std::memcpy(&b, pic.data.data() + i * 4, 4);
        same = same && a == (b & 0x3fffffffu);
    }
    CHECK(same);
}

TEST_CASE("NV12 preview from packed v210: the same samples as from the planar canvas")
{
    Rng rng{5};
    int const cases[][4] = {{1920, 1080, 960, 540}, {1920, 1080, 1920, 1080}, {200, 60, 96, 54}, {1280, 720, 960, 540}, {720, 576, 640, 512}};
    for (auto const* c : cases)
    {
        CAPTURE(c[0]);
        CAPTURE(c[2]);
        auto const pic = makePicture(c[0], c[1], rng, true);
        Frame422 planar;
        planar.allocate(c[0], c[1], false);
        unpackV210(pic.data.data(), pic.rowBytes, planar);
        std::size_t const bytes = static_cast<std::size_t>(c[2]) * static_cast<std::size_t>(c[3]) * 3 / 2;
        std::vector<std::uint8_t> want(bytes, 1), got(bytes, 2);
        scaleToNv12(planar, c[2], c[3], want.data());
        // In bands, as the head's workers run it.
        int const rows = c[3] / 2;
        int const step = (rows + 6) / 7;
        for (int row = 0; row < rows; row += step)
        {
            scaleV210ToNv12(pic.view(), c[2], c[3], got.data(), row, row + step);
        }
        CHECK(firstDifference(want, got) == want.size());
    }
}

namespace
{
// The freeze hash of 1.4.6 (GridHash in src/media/v210.cpp then): a division per group.
std::uint64_t lumaHash146(std::uint8_t const* v210, int rowBytes, int width, int height)
{
    std::uint32_t sums[32 * 18] = {};
    for (int row = 0; row < height; row += 2)
    {
        auto const* line = v210 + static_cast<std::size_t>(row) * static_cast<std::size_t>(rowBytes);
        for (int group = 0; group * 6 < width; ++group)
        {
            std::uint32_t w[4];
            std::memcpy(w, line + static_cast<std::size_t>(group) * 16u, sizeof(w));
            std::uint32_t const luma[6] = {(w[0] >> 10) & 0x3ffu, w[1] & 0x3ffu, (w[1] >> 20) & 0x3ffu, (w[2] >> 10) & 0x3ffu, w[3] & 0x3ffu, (w[3] >> 20) & 0x3ffu};
            int const count = std::min(6, width - group * 6);
            std::uint32_t sum = 0;
            for (int i = 0; i < count; ++i)
            {
                sum += luma[i];
            }
            int const bx = std::min(31, group * 6 * 32 / width);
            int const by = std::min(17, row * 18 / height);
            auto const weight = 1u + static_cast<std::uint32_t>(group & 7) + 8u * static_cast<std::uint32_t>((row / 2) & 7);
            sums[by * 32 + bx] += sum * weight;
        }
    }
    std::uint64_t hash = 14695981039346656037ull;
    for (auto const sum : sums)
    {
        hash ^= sum;
        hash *= 1099511628211ull;
    }
    return hash;
}
} // namespace

TEST_CASE("freeze hash: the 1.4.6 value, packed, unpacked and while copying")
{
    Rng rng{9};
    int const sizes[][2] = {{1920, 1080}, {200, 61}, {7, 3}, {1280, 720}, {720, 486}};
    for (auto const* sz : sizes)
    {
        CAPTURE(sz[0]);
        auto const pic = makePicture(sz[0], sz[1], rng, true);
        auto const want = lumaHash146(pic.data.data(), pic.rowBytes, sz[0], sz[1]);
        CHECK(lumaHash(pic.data.data(), pic.rowBytes, sz[0], sz[1]) == want);
        Frame422 planar;
        planar.allocate(sz[0], sz[1], false);
        unpackV210(pic.data.data(), pic.rowBytes, planar);
        CHECK(lumaHash(planar) == want);
        std::vector<std::uint8_t> copy(pic.data.size());
        V210Scan scan;
        copyV210Scan(pic.data.data(), copy.data(), pic.rowBytes, sz[0], sz[1], 32, scan);
        CHECK(scan.hash == want);
        V210Scan inPlace;
        scanV210(pic.data.data(), pic.rowBytes, sz[0], sz[1], 32, inPlace);
        CHECK(inPlace.hash == want);
        CHECK(inPlace.sum == scan.sum);
        CHECK(inPlace.count == scan.count);
    }
}

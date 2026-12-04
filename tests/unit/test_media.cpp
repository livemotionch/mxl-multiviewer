#include <doctest/doctest.h>

#include "layout/geometry.hpp"
#include "layout/model.hpp"
#include "media/alarm.hpp"
#include "media/audioring.hpp"
#include "media/frame.hpp"
#include "media/jpeg.hpp"
#include "media/overlay.hpp"
#include "media/ppm.hpp"
#include "media/scale.hpp"
#include "media/timebase.hpp"
#include "ops/metrics.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace mv;

TEST_CASE("v210 pack unpack is bit exact")
{
    Frame422 frame;
    frame.allocate(96, 8, true);
    std::uint32_t state = 1;
    for (int i = 0; i < frame.width * frame.height; ++i)
    {
        state = state * 1664525u + 1013904223u;
        frame.y[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>(state & 0x3ffu);
        if (frame.hasAlpha)
        {
            frame.a[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>((state >> 10) & 0x3ffu);
        }
    }
    for (int i = 0; i < frame.chromaWidth() * frame.height; ++i)
    {
        state = state * 1664525u + 1013904223u;
        frame.cb[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>(state & 0x3ffu);
        frame.cr[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>((state >> 4) & 0x3ffu);
    }
    std::vector<std::uint8_t> packed(static_cast<std::size_t>(v210RowBytes(frame.width)) * frame.height);
    std::vector<std::uint8_t> alpha(static_cast<std::size_t>(alpha10RowBytes(frame.width)) * frame.height);
    packV210(frame, packed.data(), 0);
    packAlpha10(frame, alpha.data(), 0);
    Frame422 back;
    back.allocate(frame.width, frame.height, true);
    unpackV210(packed.data(), 0, back);
    unpackAlpha10(alpha.data(), 0, back);
    CHECK(back.y == frame.y);
    CHECK(back.cb == frame.cb);
    CHECK(back.cr == frame.cr);
    CHECK(back.a == frame.a);

    Frame422 narrow;
    narrow.allocate(10, 2, false);
    narrow.fill(100, 200, 300);
    narrow.y[1] = 7;
    narrow.y[9] = 9;
    std::vector<std::uint8_t> narrowPacked(static_cast<std::size_t>(v210RowBytes(10)) * 2);
    packV210(narrow, narrowPacked.data(), 0);
    Frame422 narrowBack;
    narrowBack.allocate(10, 2, false);
    unpackV210(narrowPacked.data(), 0, narrowBack);
    CHECK(narrowBack.y == narrow.y);
    CHECK(narrowBack.cb == narrow.cb);
}

TEST_CASE("alarm luma from packed v210 matches the unpacked frame")
{
    // The CUDA backend does not unpack on the CPU: black and freeze read the packed grain.
    Frame422 frame;
    frame.allocate(1920, 1080, false);
    std::uint32_t state = 7;
    for (auto& value : frame.y)
    {
        state = state * 1664525u + 1013904223u;
        value = static_cast<std::uint16_t>(state & 0x3ffu);
    }
    int const rowBytes = static_cast<int>(v210RowBytes(frame.width));
    std::vector<std::uint8_t> packed(static_cast<std::size_t>(rowBytes) * frame.height);
    packV210(frame, packed.data(), rowBytes);
    for (int i = 0; i < frame.width * frame.height; i += 997)
    {
        CHECK(v210Luma(packed.data(), rowBytes, frame.width, i) == frame.y[static_cast<std::size_t>(i)]);
    }
    CHECK(lumaHash(packed.data(), rowBytes, frame.width, frame.height) == lumaHash(frame));
    // The one-pass sum for the black alarm, also with a width the step does not divide.
    for (int const width : {1920, 100})
    {
        CAPTURE(width);
        Frame422 small;
        small.allocate(width, 37, false);
        for (std::size_t i = 0; i < small.y.size(); ++i)
        {
            small.y[i] = frame.y[i];
        }
        int const smallRow = static_cast<int>(v210RowBytes(width));
        std::vector<std::uint8_t> smallPacked(static_cast<std::size_t>(smallRow) * small.height);
        packV210(small, smallPacked.data(), smallRow);
        std::uint64_t expected = 0;
        int expectedCount = 0;
        for (int i = 0; i < width * small.height; i += 32)
        {
            expected += v210Luma(smallPacked.data(), smallRow, width, i);
            ++expectedCount;
        }
        int count = 0;
        CHECK(v210LumaSum(smallPacked.data(), smallRow, width, small.height, 32, &count) == expected);
        CHECK(count == expectedCount);
        // The copy with both alarm values taken on the way.
        std::vector<std::uint8_t> copy(smallPacked.size(), 0);
        V210Scan scan;
        copyV210Scan(smallPacked.data(), copy.data(), smallRow, width, small.height, 32, scan);
        CHECK(copy == smallPacked);
        CHECK(scan.sum == expected);
        CHECK(scan.count == expectedCount);
        CHECK(scan.hash == lumaHash(smallPacked.data(), smallRow, width, small.height));
    }
}

TEST_CASE("preview from packed v210 matches the unpacked frame")
{
    Frame422 frame;
    frame.allocate(192, 108, false);
    std::uint32_t state = 11;
    for (auto& value : frame.y)
    {
        state = state * 1664525u + 1013904223u;
        value = static_cast<std::uint16_t>(64 + (state & 0x3ffu) % 877);
    }
    for (std::size_t i = 0; i < frame.cb.size(); ++i)
    {
        state = state * 1664525u + 1013904223u;
        frame.cb[i] = static_cast<std::uint16_t>(64 + (state & 0x3ffu) % 897);
        frame.cr[i] = static_cast<std::uint16_t>(64 + ((state >> 10) & 0x3ffu) % 897);
    }
    int const rowBytes = static_cast<int>(v210RowBytes(frame.width));
    std::vector<std::uint8_t> packed(static_cast<std::size_t>(rowBytes) * frame.height);
    packV210(frame, packed.data(), rowBytes);
    CHECK(encodePreviewJpeg(packed.data(), rowBytes, frame.width, frame.height, 64, 60) == encodePreviewJpeg(frame, 64, 60));
}

TEST_CASE("scaler matches bilinear pixel centres and compose keeps tile colours")
{
    Frame422 src;
    src.allocate(4, 2, false);
    for (int y = 0; y < 2; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            src.y[static_cast<std::size_t>(y * 4 + x)] = static_cast<std::uint16_t>(100 * x + 10 * y);
        }
    }
    std::fill(src.cb.begin(), src.cb.end(), 400);
    std::fill(src.cr.begin(), src.cr.end(), 600);
    Frame422 dst;
    dst.allocate(2, 1, false);
    Placement place;
    place.dst = {0, 0, 2, 1};
    place.srcW = 4;
    place.srcH = 2;
    scaleInto(dst, place, src, Bob::Off);
    // dst (0,0) centre maps to src ((0.5)*4/2 - 0.5, (0.5)*2/1 - 0.5) = (0.5, 0.5)
    // samples (0,0)=0, (1,0)=100, (0,1)=10, (1,1)=110 → 55
    CHECK(std::abs(static_cast<int>(dst.y[0]) - 55) <= 1);
    CHECK(std::abs(static_cast<int>(dst.cb[0]) - 400) <= 1);

    Frame422 canvas;
    canvas.allocate(96, 54, false);
    auto const layouts = builtinPresets(4);
    Layout const* grid = nullptr;
    for (auto const& layout : layouts)
    {
        if (layout.name == "2x2")
        {
            grid = &layout;
        }
    }
    REQUIRE(grid != nullptr);
    std::vector<Frame422> sources(4);
    int const colours[4] = {200, 400, 600, 800};
    std::vector<ComposeTile> tiles;
    for (int i = 0; i < 4; ++i)
    {
        sources[static_cast<std::size_t>(i)].allocate(96, 54, false);
        sources[static_cast<std::size_t>(i)].fill(static_cast<std::uint16_t>(colours[i]), 512, 512);
        auto const px = rectToPixels(grid->tiles[static_cast<std::size_t>(i)].rect, 96, 54);
        ComposeTile tile;
        tile.place = placeTile(px, 96, 54, ScaleMode::Fit);
        tile.source = &sources[static_cast<std::size_t>(i)];
        tiles.push_back(tile);
    }
    composeTiles(canvas, 64, 512, 512, nullptr, 0, tiles.data(), 4);
    auto sample = [&](int x, int y) { return canvas.y[static_cast<std::size_t>(y * 96 + x)]; };
    CHECK(sample(24, 13) == 200);
    CHECK(sample(72, 13) == 400);
    CHECK(sample(24, 40) == 600);
    CHECK(sample(72, 40) == 800);

    Frame422 wall;
    wall.allocate(96, 96, false);
    Frame422 wide;
    wide.allocate(96, 54, false);
    wide.fill(320, 512, 512);
    ComposeTile letter;
    letter.place = placeTile(PixelRect{0, 0, 96, 96}, 96, 54, ScaleMode::Fit);
    letter.source = &wide;
    composeTiles(wall, 64, 512, 512, nullptr, 0, &letter, 1);
    CHECK(wall.y[0] == 64);
    CHECK(wall.y[static_cast<std::size_t>(48 * 96 + 48)] == 320);

    Frame422 solid;
    solid.allocate(192, 108, false);
    solid.fill(200, 512, 512);
    Frame422 full;
    full.allocate(192, 108, false);
    auto const placed = placeTile(PixelRect{0, 0, 192, 108}, 192, 108, ScaleMode::Fit);
    scaleInto(full, placed, solid, Bob::Off);
    CHECK(full.y[10 * 192 + 10] == 200);
    CHECK(full.y[54 * 192 + 96] == 200);
    CHECK(full.y[20 * 192 + 24] == 200);
}

TEST_CASE("a keyed tile is laid over the canvas below it")
{
    // Golden pixels for a straight 10-bit key: (fill × key + under × (1023 − key) + 511) / 1023.
    // Canvas (the picture or background below): Y 800, Cb 300, Cr 700. Tile fill: 200, 600, 400.
    Frame422 canvas;
    canvas.allocate(8, 2, false);
    canvas.fill(800, 300, 700);
    Frame422 tile;
    tile.allocate(6, 2, true);
    tile.fill(200, 600, 400);
    std::uint16_t const keys[6] = {0, 0, 1023, 1023, 512, 512};
    for (int y = 0; y < 2; ++y)
    {
        for (int x = 0; x < 6; ++x)
        {
            tile.a[static_cast<std::size_t>(y * 6 + x)] = keys[x];
        }
    }
    blitTile(canvas, PixelRect{2, 0, 6, 2}, tile);
    for (int y = 0; y < 2; ++y)
    {
        auto const row = static_cast<std::size_t>(y * 8);
        auto const crow = static_cast<std::size_t>(y * 4);
        CHECK(canvas.y[row + 0] == 800); // left of the tile
        CHECK(canvas.y[row + 2] == 800); // key 0: what is under it
        CHECK(canvas.y[row + 3] == 800);
        CHECK(canvas.cb[crow + 1] == 300);
        CHECK(canvas.cr[crow + 1] == 700);
        CHECK(canvas.y[row + 4] == 200); // key 1023: the fill
        CHECK(canvas.cb[crow + 2] == 600);
        CHECK(canvas.cr[crow + 2] == 400);
        CHECK(canvas.y[row + 6] == 500); // key 512: (200·512 + 800·511 + 511) / 1023
        CHECK(canvas.y[row + 7] == 500);
        CHECK(canvas.cb[crow + 3] == 450); // (600·512 + 300·511 + 511) / 1023
        CHECK(canvas.cr[crow + 3] == 550); // (400·512 + 700·511 + 511) / 1023
    }

    // The CPU backend's path: the source scaled into a layer (straight fill and key, whatever
    // the layer held before), then blitted over the canvas.
    Frame422 source;
    source.allocate(12, 6, true);
    source.fill(200, 600, 400);
    std::fill(source.a.begin(), source.a.end(), static_cast<std::uint16_t>(512));
    Frame422 layer;
    layer.allocate(6, 2, true);
    layer.fill(999, 999, 999);
    scaleInto(layer, placeTile(PixelRect{0, 0, 6, 2}, 12, 6, ScaleMode::Fill), source, Bob::Off);
    CHECK(layer.y[0] == 200);
    CHECK(layer.cb[0] == 600);
    CHECK(layer.a[0] == 512);
    Frame422 below;
    below.allocate(8, 2, false);
    below.fill(800, 300, 700);
    blitTile(below, PixelRect{2, 0, 6, 2}, layer);
    CHECK(below.y[0] == 800);
    CHECK(below.y[2] == 500);
    CHECK(below.cb[1] == 450);
    CHECK(below.cr[1] == 550);

    // A tile with nothing below it is blended over the background colour (limited black here).
    Frame422 background;
    background.allocate(6, 2, false);
    background.fill(64, 512, 512);
    blitTile(background, PixelRect{0, 0, 6, 2}, layer);
    CHECK(background.y[0] == 132); // (200·512 + 64·511 + 511) / 1023
    CHECK(background.cb[0] == 556); // (600·512 + 512·511 + 511) / 1023

    // Scaled straight onto a canvas without alpha (composeTiles), luma and chroma are blended.
    Frame422 direct;
    direct.allocate(6, 2, false);
    direct.fill(800, 300, 700);
    scaleInto(direct, placeTile(PixelRect{0, 0, 6, 2}, 12, 6, ScaleMode::Fill), source, Bob::Off);
    CHECK(direct.y[0] == 500);
    CHECK(direct.cb[0] == 450);
    CHECK(direct.cr[0] == 550);

    // A tile without a key is copied.
    Frame422 opaque;
    opaque.allocate(2, 1, false);
    opaque.fill(200, 600, 400);
    blitTile(direct, PixelRect{0, 0, 2, 1}, opaque);
    CHECK(direct.y[0] == 200);
    CHECK(direct.cb[0] == 600);
}

TEST_CASE("scaling straight from v210 matches the unpacked scaler within 1")
{
    Frame422 src;
    src.allocate(196, 110, false);
    std::uint32_t state = 7;
    auto next = [&] { return state = state * 1664525u + 1013904223u; };
    for (auto& v : src.y)
    {
        v = static_cast<std::uint16_t>(64 + (next() >> 8) % 877);
    }
    for (std::size_t i = 0; i < src.cb.size(); ++i)
    {
        src.cb[i] = static_cast<std::uint16_t>(64 + (next() >> 8) % 897);
        src.cr[i] = static_cast<std::uint16_t>(64 + (next() >> 8) % 897);
    }
    std::vector<std::uint8_t> packed(static_cast<std::size_t>(v210RowBytes(src.width)) * src.height);
    packV210(src, packed.data(), 0);
    V210View const view{packed.data(), static_cast<int>(v210RowBytes(src.width)), src.width, src.height};
    // Down 4:1 and odd ratios, a crop, an upscale, and bob for interlaced sources.
    struct Case
    {
        PixelRect dst;
        float x, y, w, h;
        Bob bob;
    };
    Case const cases[] = {{{0, 0, 49, 27}, 0, 0, 196, 110, Bob::Off}, {{3, 2, 37, 23}, 10, 5, 150, 90, Bob::Off},
        {{0, 0, 196, 110}, 0, 0, 196, 110, Bob::Off}, {{0, 0, 300, 160}, 20, 10, 100, 60, Bob::Off}, {{1, 1, 60, 33}, 0, 0, 196, 110, Bob::Top},
        {{1, 1, 60, 33}, 0, 0, 196, 110, Bob::Bottom}, {{0, 0, 196, 220}, 0, 0, 196, 110, Bob::Bottom}};
    for (auto const& c : cases)
    {
        CAPTURE(c.dst.w);
        CAPTURE(static_cast<int>(c.bob));
        Frame422 a;
        Frame422 b;
        a.allocate(320, 180, false);
        b.allocate(320, 180, false);
        Placement place;
        place.dst = c.dst;
        place.srcX = c.x;
        place.srcY = c.y;
        place.srcW = c.w;
        place.srcH = c.h;
        scaleInto(a, place, src, c.bob);
        scaleV210Into(b, place, view, c.bob);
        int worst = 0;
        for (std::size_t i = 0; i < a.y.size(); ++i)
        {
            worst = std::max(worst, std::abs(static_cast<int>(a.y[i]) - static_cast<int>(b.y[i])));
        }
        for (std::size_t i = 0; i < a.cb.size(); ++i)
        {
            worst = std::max(worst, std::abs(static_cast<int>(a.cb[i]) - static_cast<int>(b.cb[i])));
            worst = std::max(worst, std::abs(static_cast<int>(a.cr[i]) - static_cast<int>(b.cr[i])));
        }
        CHECK(worst <= 1);
    }
    // Flat areas stay exact.
    Frame422 flat;
    flat.allocate(96, 54, false);
    flat.fill(321, 456, 789);
    std::vector<std::uint8_t> flatPacked(static_cast<std::size_t>(v210RowBytes(96)) * 54);
    packV210(flat, flatPacked.data(), 0);
    Frame422 out;
    out.allocate(40, 20, false);
    Placement place;
    place.dst = {0, 0, 40, 20};
    place.srcW = 96;
    place.srcH = 54;
    scaleV210Into(out, place, V210View{flatPacked.data(), static_cast<int>(v210RowBytes(96)), 96, 54}, Bob::Off);
    CHECK(std::all_of(out.y.begin(), out.y.end(), [](std::uint16_t v) { return v == 321; }));
    CHECK(std::all_of(out.cb.begin(), out.cb.end(), [](std::uint16_t v) { return v == 456; }));
    CHECK(std::all_of(out.cr.begin(), out.cr.end(), [](std::uint16_t v) { return v == 789; }));
}

TEST_CASE("prepared overlay blends exactly like blendStraightRgba")
{
    int const w = 64;
    int const h = 12;
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4, 0);
    std::uint32_t state = 3;
    auto next = [&] { return state = state * 1664525u + 1013904223u; };
    for (std::size_t i = 0; i < rgba.size(); i += 4)
    {
        // Mostly clear, some opaque, some partial, as overlays are.
        auto const kind = (next() >> 8) % 4;
        rgba[i] = static_cast<std::uint8_t>(next() >> 24);
        rgba[i + 1] = static_cast<std::uint8_t>(next() >> 24);
        rgba[i + 2] = static_cast<std::uint8_t>(next() >> 24);
        rgba[i + 3] = kind == 0 ? 255 : kind == 1 ? static_cast<std::uint8_t>(next() >> 24) : 0;
    }
    Frame422 a;
    a.allocate(w, h, false);
    for (std::size_t i = 0; i < a.y.size(); ++i)
    {
        a.y[i] = static_cast<std::uint16_t>(64 + i % 800);
    }
    Frame422 b = a;
    blendStraightRgba(a, rgba.data(), w * 4);
    blendOverlay(b, prepareOverlay(rgba.data(), w, h, w * 4));
    CHECK(a.y == b.y);
    CHECK(a.cb == b.cb);
    CHECK(a.cr == b.cr);
}

TEST_CASE("ppm type IIa ballistics")
{
    PpmConfig config;
    PpmMeter meter;
    std::vector<float> ones(480, 1.f);
    meter.process(ones.data(), static_cast<int>(ones.size()), 48000.0, config);
    double const expected = 1.0 - std::exp(-0.010 / config.attackTauSec);
    CHECK(meter.level == doctest::Approx(expected).epsilon(0.02));
    double const before = meter.level;
    std::vector<float> silence(static_cast<std::size_t>(48000 * 2.8), 0.f);
    meter.process(silence.data(), static_cast<int>(silence.size()), 48000.0, config);
    double const ratio = meter.level / before;
    CHECK(ratio == doctest::Approx(std::pow(10.0, -24.0 / 20.0)).epsilon(0.05));
    CHECK(meter.levelDbfs() < -20.0);
}

TEST_CASE("alarm debounce")
{
    Debounce alarm;
    CHECK_FALSE(alarm.update(true, 0, 500, 500));
    CHECK_FALSE(alarm.active);
    CHECK(alarm.update(true, 500, 500, 500));
    CHECK(alarm.active);
    CHECK_FALSE(alarm.update(false, 500, 500, 500));
    CHECK(alarm.active);
    CHECK(alarm.update(false, 1000, 500, 500));
    CHECK_FALSE(alarm.active);
}

TEST_CASE("freeze is MV_FREEZE_MS without a picture change; repeated grains are no freeze")
{
    int const freezeMs = 2000;
    // The engine: raw freeze from the detector, raised at once, cleared after MV_ALARM_CLEAR_MS.
    auto const step = [&](FreezeDetector& detector, Debounce& alarm, std::uint64_t hash, std::int64_t nowMs) {
        alarm.update(detector.update(hash, nowMs, freezeMs), nowMs, 0, 500);
        return alarm.active;
    };
    // 25p in 50p: every grain comes twice, so the hash changes every other grain.
    FreezeDetector cadence;
    Debounce cadenceAlarm;
    bool raised = false;
    for (int grain = 0; grain < 500; ++grain)
    {
        raised = step(cadence, cadenceAlarm, static_cast<std::uint64_t>(grain / 2), grain * 20) || raised;
    }
    CHECK_FALSE(raised);

    // A still picture is frozen once MV_FREEZE_MS has passed since the last change.
    FreezeDetector still;
    Debounce stillAlarm;
    CHECK_FALSE(step(still, stillAlarm, 7, 0));
    CHECK_FALSE(step(still, stillAlarm, 7, 1980));
    CHECK(step(still, stillAlarm, 7, 2000));
    CHECK(step(still, stillAlarm, 7, 5000));
    // It clears when the picture moves again, also with repeated grains: the raw value no
    // longer flips every grain, so MV_ALARM_CLEAR_MS of motion is enough.
    for (int grain = 0; grain < 25; ++grain)
    {
        step(still, stillAlarm, 100 + static_cast<std::uint64_t>(grain / 2), 5020 + grain * 20);
    }
    CHECK(stillAlarm.active);
    for (int grain = 25; grain < 30; ++grain)
    {
        step(still, stillAlarm, 100 + static_cast<std::uint64_t>(grain / 2), 5020 + grain * 20);
    }
    CHECK_FALSE(stillAlarm.active);
    // A new route starts over.
    still.reset();
    CHECK_FALSE(still.update(114, 9000, freezeMs));
}

TEST_CASE("the freeze hash sees small motion, the same in every scan path")
{
    // A still 1080p picture: a gradient, or flat grey.
    Frame422 gradient;
    gradient.allocate(1920, 1080, false);
    for (int y = 0; y < gradient.height; ++y)
    {
        for (int x = 0; x < gradient.width; ++x)
        {
            gradient.y[static_cast<std::size_t>(y * gradient.width + x)] = static_cast<std::uint16_t>(64 + (x + y) % 800);
        }
    }
    Frame422 flat;
    flat.allocate(1920, 1080, false);
    flat.fill(300, 512, 512);
    auto const square = [](Frame422 frame, int x0, int y0, int size) {
        for (int y = y0; y < y0 + size; ++y)
        {
            for (int x = x0; x < x0 + size; ++x)
            {
                frame.y[static_cast<std::size_t>(y * frame.width + x)] = 900;
            }
        }
        return frame;
    };
    // Unpacked (alpha inputs), packed (CUDA), and the CPU backend's copy give the same hash.
    auto const hash = [](Frame422 const& frame) {
        int const rowBytes = static_cast<int>(v210RowBytes(frame.width));
        std::vector<std::uint8_t> packed(static_cast<std::size_t>(rowBytes) * frame.height);
        packV210(frame, packed.data(), rowBytes);
        std::vector<std::uint8_t> copy(packed.size());
        V210Scan scan;
        copyV210Scan(packed.data(), copy.data(), rowBytes, frame.width, frame.height, 32, scan);
        auto const unpacked = lumaHash(frame);
        CHECK(lumaHash(packed.data(), rowBytes, frame.width, frame.height) == unpacked);
        CHECK(scan.hash == unpacked);
        return unpacked;
    };
    // A clock digit: one 6×8 area changes. The 4096 single samples of 1.3.0 missed it.
    auto const still = hash(gradient);
    CHECK(hash(square(gradient, 1203, 541, 8)) != still);
    CHECK(hash(square(gradient, 1203, 541, 8)) == hash(square(gradient, 1203, 541, 8)));
    // A small square that moves 2 px per frame, on the gradient and on flat grey (inside one
    // grid block its plain luma sum would not change): never frozen.
    for (auto const* background : {&gradient, &flat})
    {
        FreezeDetector detector;
        std::uint64_t previous = 0;
        bool frozen = false;
        for (int frame = 0; frame < 150; ++frame)
        {
            auto const now = lumaHash(square(*background, 302 + 2 * frame, 700, 6));
            CHECK(now != previous);
            previous = now;
            frozen = detector.update(now, frame * 20, 2000) || frozen;
        }
        CHECK_FALSE(frozen);
    }
    // Odd sizes keep the packed padding out of the hash.
    Frame422 odd;
    odd.allocate(100, 37, false);
    odd.fill(500, 512, 512);
    hash(odd);
}

TEST_CASE("overlay draws umd pixels")
{
    Overlay overlay;
    overlay.resize(320, 180);
    OverlayTile tile;
    tile.rect = {0, 0, 320, 180};
    tile.umd = true;
    tile.umdText = "CAM 1";
    tile.umdFont = 16;
    tile.tally = 1;
    tile.tallyBorder = true;
    tile.badges = {{"NOSIG", AlarmLevel::Red}};
    renderOverlay(overlay, {tile});
    int ink = 0;
    for (std::size_t i = 3; i < overlay.rgba.size(); i += 4)
    {
        if (overlay.rgba[i] != 0)
        {
            ++ink;
        }
    }
    CHECK(ink > 20);
    CHECK(overlayUsesBlend2d());
    Overlay word;
    word.resize(160, 64);
    OverlayTile label;
    label.rect = {0, 0, 160, 64};
    label.labelText = "Ag";
    label.umdFont = 36;
    renderOverlay(word, {label});
    int partial = 0;
    bool straightWhite = false;
    for (int y = 0; y < word.height; ++y)
    {
        for (int x = 0; x < word.width; ++x)
        {
            auto const* px = word.rgba.data() + static_cast<std::size_t>((y * word.width + x) * 4);
            if (px[3] > 8 && px[3] < 247 && px[0] > 180 && px[1] > 180 && px[2] > 180)
            {
                ++partial;
                if (px[0] > px[3])
                {
                    straightWhite = true;
                }
            }
        }
    }
    CHECK(partial > 20);
    CHECK(straightWhite);
}

TEST_CASE("format caption does not cover the picture sample")
{
    Overlay overlay;
    overlay.resize(192, 108);
    OverlayTile tile;
    tile.rect = {0, 0, 96, 54};
    tile.formatText = "192x108p50";
    tile.umd = true;
    tile.umdText = "MV In 1";
    tile.umdFont = 8;
    tile.tallyBorder = true;
    tile.tally = 1;
    renderOverlay(overlay, {tile});
    auto at = [&](int x, int y) { return overlay.rgba.data() + static_cast<std::size_t>((y * overlay.width + x) * 4); };
    CHECK(at(24, 20)[3] == 0);
    CHECK(at(48, 28)[3] == 0);
    CHECK(at(180, 100)[3] == 0);
}

TEST_CASE("timecode comes from the TAI index")
{
    int num = 0;
    int den = 1;
    CHECK(parseRateToken("25", num, den));
    CHECK(num == 25);
    CHECK(den == 1);
    CHECK(parseRateToken("30000/1001", num, den));
    CHECK(num == 30000);
    CHECK(den == 1001);
    CHECK(parseRateToken("2997", num, den));
    CHECK(num == 30000);
    auto const text = formatTimecode(1500000000ull, 25, 1);
    CHECK(text == "00:00:01:13");
}

TEST_CASE("background cover scales into the canvas")
{
    Frame422 src;
    src.allocate(4, 2, false);
    src.fill(200, 512, 512);
    Frame422 dst;
    dst.allocate(8, 8, false);
    coverFrame(dst, src);
    CHECK(dst.y[static_cast<std::size_t>(4 * 8 + 4)] == 200);
}

TEST_CASE("analogue clock draws hands and timecode")
{
    Overlay overlay;
    overlay.resize(200, 200);
    OverlayTile tile;
    tile.rect = {0, 0, 200, 200};
    tile.clock = true;
    tile.analogue = true;
    tile.clockHour = 0;
    tile.clockMinute = 0;
    tile.clockSecond = 0;
    tile.timecodeText = "00:00:00:00";
    renderOverlay(overlay, {tile});
    auto ink = [&](int x, int y) {
        auto const* px = overlay.rgba.data() + static_cast<std::size_t>((y * 200 + x) * 4);
        return px[3] != 0;
    };
    CHECK(ink(100, 20));
    CHECK_FALSE(ink(20, 100));
    int textInk = 0;
    for (int y = 170; y < 198; ++y)
    {
        for (int x = 0; x < 160; ++x)
        {
            if (ink(x, y))
            {
                ++textInk;
            }
        }
    }
    CHECK(textInk > 10);
}

TEST_CASE("metrics prefix")
{
    Metrics metrics;
    metrics.inc("output_frames_total", {{"head", "1"}}, 3);
    metrics.observe("compose_seconds", {{"head", "1"}, {"backend", "cpu"}}, 0.004);
    auto const text = metrics.render();
    CHECK(text.find("mxl_multiviewer_output_frames_total") != std::string::npos);
    CHECK(text.find("mxl_multiviewer_compose_seconds_count") != std::string::npos);
}

TEST_CASE("a head's output counters are on /metrics at 0 from the start")
{
    // 1.4.5 created late and missed only on their first increment, so dashboards had no data.
    Metrics metrics;
    startHeadCounters(metrics, 1);
    startHeadCounters(metrics, 2);
    auto const text = metrics.render();
    for (auto const* head : {"1", "2"})
    {
        for (auto const* name : {"output_frames_total", "output_frames_late_total", "output_frames_missed_total"})
        {
            auto const line = std::string("mxl_multiviewer_") + name + "{head=\"" + head + "\"} 0\n";
            CHECK_MESSAGE(text.find(line) != std::string::npos, line);
        }
    }
    // Calling it again (a head restarted) keeps the counts.
    metrics.inc("output_frames_late_total", {{"head", "1"}}, 2);
    startHeadCounters(metrics, 1);
    CHECK(metrics.render().find("mxl_multiviewer_output_frames_late_total{head=\"1\"} 2\n") != std::string::npos);
}

TEST_CASE("overlay changes cover every changed pixel and nothing else")
{
    int const width = 300;
    int const height = 70;
    std::vector<std::uint8_t> before(static_cast<std::size_t>(width * height * 4), 0);
    auto after = before;
    CHECK(overlayChanges(before, after, width, height).empty());

    // One pixel in the second block row, third block column, and one at the right edge.
    after[static_cast<std::size_t>((20 * width + 130) * 4 + 3)] = 255;
    after[static_cast<std::size_t>((69 * width + 299) * 4)] = 7;
    auto const changes = overlayChanges(before, after, width, height);
    REQUIRE(changes.size() == 2);
    CHECK(changes[0].x == 128);
    CHECK(changes[0].y == 16);
    CHECK(changes[0].w == 64);
    CHECK(changes[0].h == 16);
    CHECK(changes[1].x == 256);
    CHECK(changes[1].y == 64);
    CHECK(changes[1].w == 44);
    CHECK(changes[1].h == 6);

    // Without a previous overlay of the same size, everything is new.
    auto const all = overlayChanges({}, after, width, height);
    REQUIRE(all.size() == 1);
    CHECK(all[0].w == width);
    CHECK(all[0].h == height);
}

namespace
{
std::uint8_t const* pixel(Overlay const& overlay, int x, int y)
{
    return overlay.rgba.data() + static_cast<std::size_t>((y * overlay.width + x) * 4);
}

// Pixels in [x0, x1) × [y0, y1) that pass `test`.
template <typename Test>
int countPixels(Overlay const& overlay, int x0, int y0, int x1, int y1, Test test)
{
    int count = 0;
    for (int y = y0; y < y1; ++y)
    {
        for (int x = x0; x < x1; ++x)
        {
            if (test(pixel(overlay, x, y)))
            {
                ++count;
            }
        }
    }
    return count;
}

bool inked(std::uint8_t const* px)
{
    return px[3] != 0;
}

// Width of the ink in a region (0 when empty).
int inkWidth(Overlay const& overlay, int x0, int y0, int x1, int y1)
{
    int left = x1;
    int right = x0 - 1;
    for (int y = y0; y < y1; ++y)
    {
        for (int x = x0; x < x1; ++x)
        {
            if (inked(pixel(overlay, x, y)))
            {
                left = std::min(left, x);
                right = std::max(right, x);
            }
        }
    }
    return right >= left ? right - left + 1 : 0;
}
} // namespace

TEST_CASE("audio bars draw zones, PPM scale, peak hold, and clip")
{
    // 1080 canvas: 14 px bars, 6 px margin, meter from y=15 to y=534 (-60..0 dBFS).
    Overlay overlay;
    overlay.resize(1920, 1080);
    OverlayTile tile;
    tile.rect = {0, 0, 960, 540};
    tile.bars = true;
    tile.barChannels = 2;
    tile.ppmDbfs[0] = -6;
    tile.ppmDbfs[1] = -30;
    tile.holdDbfs[1] = -12;
    tile.clip[0] = true;
    renderOverlay(overlay, {tile});
    auto const red = [](std::uint8_t const* px) { return px[3] > 200 && px[0] > 180 && px[1] < 90; };
    auto const amber = [](std::uint8_t const* px) { return px[3] > 200 && px[0] > 180 && px[1] > 130 && px[2] < 90; };
    auto const green = [](std::uint8_t const* px) { return px[3] > 200 && px[0] < 90 && px[1] > 150; };
    // Channel 0 (x 924..937) at -6 dBFS: red above -9, amber to -18, green below.
    CHECK(red(pixel(overlay, 930, 80)));
    CHECK(amber(pixel(overlay, 930, 130)));
    CHECK(green(pixel(overlay, 930, 300)));
    // Clip indicator above channel 0 lit, above channel 1 dark.
    CHECK(pixel(overlay, 930, 9)[0] > 230);
    CHECK(pixel(overlay, 946, 9)[0] < 140);
    // Channel 1 (x 940..953) at -30 dBFS: green low, empty above, peak hold at -12 (y 118).
    CHECK(green(pixel(overlay, 946, 400)));
    CHECK(pixel(overlay, 946, 200)[1] < 60);
    CHECK(pixel(overlay, 946, 118)[0] > 230);
    CHECK(pixel(overlay, 946, 118)[1] > 190);
    // Ticks left of the bars and the dBFS labels left of them.
    CHECK(pixel(overlay, 920, 171)[0] > 150);
    CHECK(countPixels(overlay, 870, 10, 917, 540, [](std::uint8_t const* px) { return px[3] > 100 && px[0] > 150; }) > 40);
    // Nothing outside the bar column.
    CHECK(countPixels(overlay, 0, 0, 860, 540, inked) == 0);

    Overlay unrouted;
    unrouted.resize(1920, 1080);
    tile.audioRouted = false;
    renderOverlay(unrouted, {tile});
    // No fill and no scale without routed audio, only dim bars and a cross.
    CHECK(countPixels(unrouted, 900, 0, 960, 540, red) == 0);
    CHECK(countPixels(unrouted, 870, 10, 917, 540, [](std::uint8_t const* px) { return px[3] > 100 && px[0] > 150; }) == 0);
    CHECK(pixel(unrouted, 930, 450)[3] < 200);
    CHECK(pixel(unrouted, 939, 274)[0] > 150);

    // audio_bar_scale off: the same bars without ticks and labels; the panel ends 2 px left of them.
    Overlay plain;
    plain.resize(1920, 1080);
    tile.audioRouted = true;
    tile.barScale = false;
    renderOverlay(plain, {tile});
    CHECK(red(pixel(plain, 930, 80)));
    CHECK(green(pixel(plain, 946, 400)));
    CHECK(countPixels(plain, 860, 0, 922, 540, inked) == 0);
    CHECK(countPixels(plain, 922, 10, 924, 540, inked) > 500);

    // Beside the picture: the same bars, the scale inside the 76 px strip the picture leaves.
    auto const label = [](std::uint8_t const* px) { return px[3] > 100 && px[0] > 150; };
    tile.barScale = true;
    tile.barsPosition = BarsPosition::Right;
    tile.barsOverlay = false;
    Overlay right;
    right.resize(1920, 1080);
    renderOverlay(right, {tile});
    CHECK(red(pixel(right, 930, 80)));
    CHECK(countPixels(right, 884, 10, 917, 540, label) > 40);
    CHECK(countPixels(right, 0, 0, 884, 540, inked) == 0);
    tile.barsPosition = BarsPosition::Left;
    Overlay left;
    left.resize(1920, 1080);
    renderOverlay(left, {tile});
    CHECK(red(pixel(left, 12, 80)));
    CHECK(countPixels(left, 42, 10, 76, 540, label) > 40);
    CHECK(countPixels(left, 76, 0, 960, 540, inked) == 0);
}

TEST_CASE("nothing of a tile is drawn outside its rectangle: caption bar, lamps, bars, borders, labels")
{
    // A tile in the middle of a 1080 canvas with everything on, the caption at the top or bottom.
    PixelRect const r{480, 270, 480, 270};
    auto const outside = [&](Overlay const& overlay) {
        return countPixels(overlay, 0, 0, 1920, r.y, inked) + countPixels(overlay, 0, r.y + r.h, 1920, 1080, inked) +
               countPixels(overlay, 0, r.y, r.x, r.y + r.h, inked) + countPixels(overlay, r.x + r.w, r.y, 1920, r.y + r.h, inked);
    };
    auto const band = [](std::uint8_t const* px) { return px[3] > 150 && px[0] < 40 && px[1] < 40 && px[2] < 40; };
    for (auto const position : {UmdPosition::Top, UmdPosition::Bottom})
    {
        for (auto const bars : {BarsPosition::Left, BarsPosition::Right, BarsPosition::Centre})
        {
            for (bool const overlayBars : {true, false})
            {
                OverlayTile tile;
                tile.rect = r;
                tile.umd = true;
                tile.umdText = "A caption much too long for the bar of this tile, cut with an ellipsis";
                tile.umdFont = 28;
                tile.umdPosition = position;
                tile.lhTally = 1;
                tile.rhTally = 2;
                tile.tally = 1;
                tile.tallyBorder = true;
                tile.tallyLamp = true;
                tile.bars = true;
                tile.barChannels = 16;
                tile.barsPosition = bars;
                tile.barsOverlay = overlayBars;
                tile.ppmDbfs.fill(-3);
                tile.alarm = AlarmLevel::Red;
                tile.badges = {{"NO SIGNAL", AlarmLevel::Red}, {"FREEZE", AlarmLevel::Red}, {"SILENCE", AlarmLevel::Amber}};
                tile.formatText = "1920x1080p5994 and a long latency caption";
                tile.latencyText = "latency 123.4 ms";
                tile.safeArea = true;
                tile.centre = true;
                tile.aspectMarkers = {"4:3", "9:16"};
                Overlay overlay;
                overlay.resize(1920, 1080);
                renderOverlay(overlay, {tile});
                CAPTURE(static_cast<int>(position));
                CAPTURE(static_cast<int>(bars));
                CHECK(outside(overlay) == 0);
                // The 36 px bar lies inside the tile at its edge (the 8 px tally border is over its ends).
                int const y = position == UmdPosition::Top ? r.y + 18 : r.y + r.h - 18;
                CHECK(countPixels(overlay, r.x + 40, y, r.x + 60, y + 1, band) + countPixels(overlay, r.x + 40, y, r.x + 60, y + 1, inked) > 0);
                CHECK(inked(pixel(overlay, r.x + 9, position == UmdPosition::Top ? r.y + 9 : r.y + r.h - 10)));
            }
        }
    }
    // A tile far too small for its caption and text: still nothing outside.
    OverlayTile tiny;
    tiny.rect = {100, 100, 40, 20};
    tiny.umd = true;
    tiny.umdText = "CAM 1";
    tiny.umdFont = 40;
    tiny.formatText = "1080p50";
    tiny.slate = "NO SIGNAL";
    tiny.slateLabel = "MV In 1";
    tiny.tallyBorder = true;
    tiny.tally = 2;
    Overlay small;
    small.resize(320, 240);
    renderOverlay(small, {tiny});
    CHECK(countPixels(small, 0, 0, 320, 240, inked) == countPixels(small, 100, 100, 140, 120, inked));
    CHECK(countPixels(small, 100, 100, 140, 120, inked) > 0);
}

TEST_CASE("digital clock and label text scale with the tile")
{
    Overlay overlay;
    overlay.resize(1920, 1080);
    OverlayTile small;
    small.rect = {0, 0, 240, 135};
    small.clock = true;
    small.clockText = "12:34:56";
    OverlayTile big = small;
    big.rect = {960, 540, 960, 540};
    OverlayTile label;
    label.rect = {960, 0, 960, 270};
    label.labelText = "Studio 2";
    renderOverlay(overlay, {small, big, label});
    int const smallW = inkWidth(overlay, 0, 0, 240, 135);
    int const bigW = inkWidth(overlay, 960, 540, 1920, 1080);
    CHECK(smallW > 120);
    CHECK(bigW > 576);
    CHECK(bigW > 3 * smallW);
    // Both fit inside their tiles.
    CHECK(smallW < 240);
    CHECK(bigW < 960);
    CHECK(inkWidth(overlay, 960, 0, 1920, 270) > 300);
}

TEST_CASE("slate shows the state and the input in the middle of the tile")
{
    Overlay overlay;
    overlay.resize(960, 540);
    OverlayTile tile;
    tile.rect = {0, 0, 480, 270};
    tile.slate = "NO SIGNAL";
    tile.slateLabel = "MV In 3";
    renderOverlay(overlay, {tile});
    CHECK(countPixels(overlay, 0, 95, 480, 140, inked) > 200);
    CHECK(countPixels(overlay, 0, 145, 480, 178, inked) > 30);
    CHECK(countPixels(overlay, 0, 0, 480, 80, inked) == 0);
    CHECK(countPixels(overlay, 0, 190, 480, 270, inked) == 0);
}

TEST_CASE("alarm border and badge colours follow the alarm level")
{
    // 540 canvas: tally border 4 px, alarm border 2 px inside it. Default tile options: as before 1.3.0.
    Overlay overlay;
    overlay.resize(960, 540);
    OverlayTile silence;
    silence.rect = {0, 0, 480, 270};
    showAlarms(silence, Tile{}, ActiveAlarms{.silence = true});
    CHECK(silence.alarm == AlarmLevel::Amber);
    OverlayTile black;
    black.rect = {480, 0, 480, 270};
    showAlarms(black, Tile{}, ActiveAlarms{.black = true});
    REQUIRE(black.badges.size() == 1);
    CHECK(black.badges[0].text == "BLACK");
    renderOverlay(overlay, {silence, black});
    auto const* amberEdge = pixel(overlay, 5, 135);
    CHECK(amberEdge[3] > 200);
    CHECK(amberEdge[0] > 200);
    CHECK(amberEdge[1] > 120);
    CHECK(amberEdge[2] < 80);
    auto const* redEdge = pixel(overlay, 485, 135);
    CHECK(redEdge[3] > 200);
    CHECK(redEdge[0] > 200);
    CHECK(redEdge[1] < 80);
    CHECK(countPixels(overlay, 680, 8, 760, 22, [](std::uint8_t const* px) { return px[3] > 200 && px[0] > 150 && px[1] < 80; }) > 20);
    // Nothing in the middle of either tile.
    CHECK(countPixels(overlay, 100, 100, 380, 200, inked) == 0);
    CHECK(countPixels(overlay, 580, 100, 860, 200, inked) == 0);
}

TEST_CASE("alarm display: labels stack at their position, border and labels can be off")
{
    // 540 canvas, 480 × 270 tile: border 4 px, labels 14 px high with 2 px between them.
    auto const redLabel = [](std::uint8_t const* px) { return px[3] > 200 && px[0] > 180 && px[1] < 60; };
    auto const amberLabel = [](std::uint8_t const* px) { return px[3] > 200 && px[0] > 220 && px[1] > 150 && px[2] < 60; };
    ActiveAlarms const alarms{.black = true, .silence = true};
    auto const draw = [&](Tile const& options, std::string const& format = {}) {
        OverlayTile item;
        item.rect = {0, 0, 480, 270};
        item.formatText = format;
        showAlarms(item, options, alarms);
        Overlay overlay;
        overlay.resize(960, 540);
        renderOverlay(overlay, {item});
        return overlay;
    };
    // Default: the alarm border, and every active alarm as a label, most severe first, from the top centre down.
    Tile options;
    auto const top = draw(options);
    CHECK(countPixels(top, 200, 8, 280, 22, redLabel) > 100);
    CHECK(countPixels(top, 200, 24, 280, 38, amberLabel) > 100);
    CHECK(countPixels(top, 0, 100, 4, 140, inked) == 0);
    CHECK(countPixels(top, 4, 100, 6, 140, redLabel) == 2 * 40);
    // Bottom right: from the bottom edge up, right-aligned inside the border.
    options.alarmLabelPosition = AlarmLabelPosition::BottomRight;
    auto const corner = draw(options);
    CHECK(countPixels(corner, 420, 248, 472, 262, redLabel) > 100);
    CHECK(countPixels(corner, 420, 232, 472, 246, amberLabel) > 100);
    CHECK(countPixels(corner, 472, 232, 474, 262, redLabel) == 0); // the alarm border is at x 474..475
    CHECK(countPixels(corner, 8, 8, 470, 40, [&](std::uint8_t const* px) { return redLabel(px) || amberLabel(px); }) == 0);
    // Top left keeps clear of the format caption.
    options.alarmLabelPosition = AlarmLabelPosition::TopLeft;
    auto const left = draw(options, "1080p50");
    CHECK(countPixels(left, 8, 14, 60, 28, redLabel) > 100);
    CHECK(countPixels(left, 8, 8, 60, 13, redLabel) == 0);
    // Labels only, border only, none.
    options.alarmLabelPosition = AlarmLabelPosition::Top;
    options.alarmBorder = false;
    auto const labelsOnly = draw(options);
    CHECK(countPixels(labelsOnly, 4, 100, 6, 140, inked) == 0);
    CHECK(countPixels(labelsOnly, 200, 8, 280, 22, redLabel) > 100);
    options.alarmBorder = true;
    options.alarmLabels = false;
    auto const borderOnly = draw(options);
    CHECK(countPixels(borderOnly, 4, 100, 6, 140, redLabel) == 2 * 40);
    CHECK(countPixels(borderOnly, 200, 8, 280, 40, [&](std::uint8_t const* px) { return redLabel(px) || amberLabel(px); }) == 0);
    options.alarmBorder = false;
    CHECK(countPixels(draw(options), 0, 0, 480, 270, inked) == 0);
    // A slate says what is wrong: no labels.
    OverlayTile slate;
    slate.slate = "NO SIGNAL";
    showAlarms(slate, Tile{}, ActiveAlarms{.noSignal = true});
    CHECK(slate.badges.empty());
    CHECK(slate.alarm == AlarmLevel::Red);
}

TEST_CASE("caption text aligns left, centre, or right; text that overflows is cut")
{
    // 540 canvas, a 480 × 270 tile: caption band from y=234, text room from x=8 to x=472.
    auto const bounds = [](std::string const& text, UmdAlign align, int tileW) {
        Overlay overlay;
        overlay.resize(960, 540);
        OverlayTile tile;
        tile.rect = {0, 0, tileW, 270};
        tile.umd = true;
        tile.umdText = text;
        tile.umdFont = 28;
        tile.umdBg = {0, 0, 0, 0};
        tile.umdAlign = align;
        renderOverlay(overlay, {tile});
        int left = 960;
        int right = -1;
        for (int y = 234; y < 270; ++y)
        {
            for (int x = 0; x < 960; ++x)
            {
                if (inked(pixel(overlay, x, y)))
                {
                    left = std::min(left, x);
                    right = std::max(right, x);
                }
            }
        }
        return std::pair{left, right};
    };
    auto const [l1, r1] = bounds("CAM 1", UmdAlign::Left, 480);
    CHECK(l1 >= 8);
    CHECK(l1 <= 12);
    CHECK(r1 < 240);
    auto const [l2, r2] = bounds("CAM 1", UmdAlign::Right, 480);
    CHECK(r2 <= 472);
    CHECK(r2 >= 466);
    CHECK(r2 - l2 == r1 - l1);
    auto const [l3, r3] = bounds("CAM 1", UmdAlign::Centre, 480);
    CHECK(std::abs((l3 + r3) / 2 - 240) <= 3);
    // A name wider than the bar: cut with an ellipsis, inside the room, whatever the alignment.
    std::string const longName = "Studio 2 main camera, wide shot from the gallery";
    for (auto const align : {UmdAlign::Left, UmdAlign::Centre, UmdAlign::Right})
    {
        auto const [l, r] = bounds(longName, align, 240);
        CHECK(l >= 8);
        CHECK(r <= 232);
        CHECK(r > 200);
    }
}

TEST_CASE("tally lamps show LH and RH, the border the combined tally, tally_text the caption background")
{
    // 540 canvas: border 4 px; caption band 36 px from y=234 (the bottom border under its last rows);
    // 18 px lamps at x=4 and x=458, y=243.
    auto const isColour = [](Rgba c) {
        return [c](std::uint8_t const* px) { return px[3] == c.a && std::abs(px[0] - c.r) <= 2 && std::abs(px[1] - c.g) <= 2 && std::abs(px[2] - c.b) <= 2; };
    };
    Rgba const red{220, 32, 32, 255};
    Rgba const green{32, 180, 64, 255};
    Rgba const amber{220, 160, 32, 255};
    Rgba const black{0, 0, 0, 255};
    Rgba const umdBg{0, 0, 0, 192};
    OverlayTile tile;
    tile.rect = {0, 0, 480, 270};
    tile.umd = true;
    tile.umdText = "CAM";
    tile.umdFont = 28;
    tile.umdBg = umdBg;
    tile.tallyBorder = true;
    tile.tallyLamp = true;
    tile.lhTally = 1;
    tile.rhTally = 2;
    tile.textTally = 3;
    tile.tally = 3;
    int const lampArea = 18 * 18;

    Overlay off;
    off.resize(960, 540);
    renderOverlay(off, {tile});
    CHECK(countPixels(off, 4, 243, 22, 261, isColour(red)) == lampArea);
    CHECK(countPixels(off, 458, 243, 476, 261, isColour(green)) == lampArea);
    CHECK(countPixels(off, 0, 100, 4, 140, isColour(amber)) == 4 * 40);
    // tally_text off: the caption keeps umd_bg and the text its colour (white here).
    CHECK(countPixels(off, 200, 236, 440, 262, isColour(umdBg)) == 240 * 26);
    CHECK(countPixels(off, 26, 236, 120, 262, isColour(black)) == 0);

    // tally_text on: the band is the text tally, the text is black, the lamps stay LH and RH.
    tile.textTallyBg = true;
    Overlay on;
    on.resize(960, 540);
    renderOverlay(on, {tile});
    CHECK(countPixels(on, 200, 236, 440, 262, isColour(amber)) == 240 * 26);
    CHECK(countPixels(on, 26, 236, 120, 262, isColour(black)) > 20);
    CHECK(countPixels(on, 4, 243, 22, 261, isColour(red)) == lampArea);
    CHECK(countPixels(on, 458, 243, 476, 261, isColour(green)) == lampArea);

    // Text tally off: tally_text leaves umd_bg. An off lamp is not drawn; the border falls back to RH.
    tile.textTally = 0;
    tile.lhTally = 0;
    tile.tally = 2;
    Overlay plain;
    plain.resize(960, 540);
    renderOverlay(plain, {tile});
    CHECK(countPixels(plain, 200, 236, 440, 262, isColour(umdBg)) == 240 * 26);
    CHECK(countPixels(plain, 4, 243, 22, 261, isColour(umdBg)) == lampArea);
    CHECK(countPixels(plain, 458, 243, 476, 261, isColour(green)) == lampArea);
    CHECK(countPixels(plain, 0, 100, 4, 140, isColour(green)) == 4 * 40);
}

TEST_CASE("audio ring keeps the newest samples and copies by sample index")
{
    AudioRing ring(8);
    std::vector<float> left{1, 2, 3, 4, 5};
    std::vector<float> right{-1, -2, -3, -4, -5};
    ring.push(100, {left.data(), right.data()}, 5);
    CHECK(ring.channels() == 2);
    std::vector<float> out(6, 9.f);
    ring.copy(1, 99, 6, out.data());
    // 99 is not held and stays as it was; 100..104 are the samples.
    CHECK(out == std::vector<float>{9, -1, -2, -3, -4, -5});

    // Continuing past the capacity wraps; only the newest 8 samples remain.
    std::vector<float> more{6, 7, 8, 9, 10, 11};
    ring.push(105, {more.data(), more.data()}, 6);
    std::vector<float> all(11, 0.f);
    ring.copy(0, 100, 11, all.data());
    CHECK(all == std::vector<float>{0, 0, 0, 4, 5, 6, 7, 8, 9, 10, 11});

    // A gap starts over at the new index.
    std::vector<float> later{42, 43};
    ring.push(200, {later.data(), later.data()}, 2);
    std::vector<float> gap(3, 0.f);
    ring.copy(0, 110, 3, gap.data());
    CHECK(gap == std::vector<float>{0, 0, 0});
    ring.copy(0, 199, 3, gap.data());
    CHECK(gap == std::vector<float>{0, 42, 43});

    ring.clear();
    std::vector<float> none(2, 7.f);
    ring.copy(0, 200, 2, none.data());
    CHECK(none == std::vector<float>{7, 7});
}

TEST_CASE("background colours convert to limited-range YCbCr")
{
    auto const black = toYcbcr10(parseHexColor("#000000"));
    CHECK(black.y == 64);
    CHECK(black.cb == 512);
    CHECK(black.cr == 512);
    auto const white = toYcbcr10(parseHexColor("#ffffff"));
    CHECK(white.y == 940);
    CHECK(white.cb == 512);
    CHECK(white.cr == 512);
    CHECK(toYcbcr10(parseHexColor("#101010")).y == 119);
    auto const blue = toYcbcr10(parseHexColor("#0000ff"));
    CHECK(blue.cb > 900);
}

TEST_CASE("a lost IS-07 tally link shows an amber TALLY LOST caption and no lamps")
{
    // 540 canvas: caption band from y=234; the TALLY LOST caption sits above it, centred.
    auto const amberish = [](std::uint8_t const* px) { return px[3] > 200 && px[0] > 200 && px[1] > 120 && px[1] < 200 && px[2] < 80; };
    OverlayTile tile;
    tile.rect = {0, 0, 480, 270};
    tile.umd = true;
    tile.umdText = "CAM";
    tile.umdFont = 28;
    tile.tallyBorder = true;
    tile.tallyLamp = true;

    Overlay ok;
    ok.resize(960, 540);
    renderOverlay(ok, {tile});
    CHECK(countPixels(ok, 160, 190, 320, 234, amberish) == 0);

    tile.tallyLost = true;
    Overlay lost;
    lost.resize(960, 540);
    renderOverlay(lost, {tile});
    CHECK(countPixels(lost, 160, 190, 320, 234, amberish) > 200);
    // Not over the middle of the picture, not outside the tile.
    CHECK(countPixels(lost, 100, 60, 380, 150, inked) == 0);
    CHECK(countPixels(lost, 480, 0, 960, 540, inked) == 0);
}

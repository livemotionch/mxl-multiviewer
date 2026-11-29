#include "media/compose.hpp"

#include <algorithm>
#include <cstring>

namespace mv
{
namespace
{
std::uint16_t keyOver(std::uint16_t fill, std::uint16_t under, int alpha)
{
    return static_cast<std::uint16_t>((static_cast<int>(fill) * alpha + static_cast<int>(under) * (1023 - alpha) + 511) / 1023);
}

bool samePlacement(Placement const& a, Placement const& b)
{
    return a.dst.x == b.dst.x && a.dst.y == b.dst.y && a.dst.w == b.dst.w && a.dst.h == b.dst.h && a.srcX == b.srcX && a.srcY == b.srcY &&
           a.srcW == b.srcW && a.srcH == b.srcH;
}

// The legacy fillBlack() of the head thread: a colour into a rectangle of the canvas.
void fillRect(Frame422& canvas, PixelRect const& rect, std::uint16_t yv, std::uint16_t cbv, std::uint16_t crv)
{
    int const cw = canvas.chromaWidth();
    int const x0 = std::clamp(rect.x, 0, canvas.width);
    int const x1 = std::clamp(rect.x + rect.w, 0, canvas.width);
    for (int y = std::max(0, rect.y); y < std::min(canvas.height, rect.y + rect.h); ++y)
    {
        std::fill(canvas.y.begin() + y * canvas.width + x0, canvas.y.begin() + y * canvas.width + x1, yv);
        int const c0 = std::min(cw, (x0 + 1) / 2);
        int const c1 = std::min(cw, x1 / 2);
        if (c1 > c0)
        {
            std::fill(canvas.cb.begin() + y * cw + c0, canvas.cb.begin() + y * cw + c1, cbv);
            std::fill(canvas.cr.begin() + y * cw + c0, canvas.cr.begin() + y * cw + c1, crv);
        }
    }
}

// Subtracts [x0, x1) from a sorted list of disjoint spans.
template <typename Span>
void subtract(std::vector<Span>& spans, int x0, int x1)
{
    std::vector<Span> out;
    out.reserve(spans.size() + 1);
    for (auto const& s : spans)
    {
        if (x1 <= s.x0 || x0 >= s.x1)
        {
            out.push_back(s);
            continue;
        }
        if (s.x0 < x0)
        {
            out.push_back(Span{s.x0, x0});
        }
        if (x1 < s.x1)
        {
            out.push_back(Span{x1, s.x1});
        }
    }
    spans.swap(out);
}

// Packed words as they are, the two unused bits cleared (packV210() writes them as 0).
void copyWords(std::uint8_t const* src, std::uint8_t* dst, int words)
{
    for (int i = 0; i < words; ++i)
    {
        std::uint32_t w;
        std::memcpy(&w, src + static_cast<std::size_t>(i) * 4u, 4);
        w &= 0x3fffffffu;
        std::memcpy(dst + static_cast<std::size_t>(i) * 4u, &w, 4);
    }
}

void ensure(std::vector<std::uint16_t>& v, std::size_t n)
{
    if (v.size() < n + v210k::kSlack)
    {
        v.assign(n + v210k::kSlack, 0);
    }
}

void ensure(std::vector<std::int32_t>& v, std::size_t n)
{
    if (v.size() < n + v210k::kSlack)
    {
        v.assign(n + v210k::kSlack, 0);
    }
}
} // namespace

void composeReference(ComposeFrame const& frame, std::uint8_t* out, int rowBytes)
{
    Frame422 canvas;
    canvas.allocate(frame.width, frame.height, false);
    if (frame.background != nullptr && frame.background->width == canvas.width && frame.background->height == canvas.height)
    {
        canvas.y = frame.background->y;
        canvas.cb = frame.background->cb;
        canvas.cr = frame.background->cr;
    }
    else
    {
        canvas.fill(frame.bgY, frame.bgCb, frame.bgCr);
    }
    Frame422 image;
    for (auto const& layer : frame.layers)
    {
        switch (layer.kind)
        {
        case ComposeLayer::Kind::Fill:
            fillRect(canvas, layer.dst, layer.y, layer.cb, layer.cr);
            break;
        case ComposeLayer::Kind::Packed:
        {
            int const w = std::max(2, layer.place.dst.w);
            int const h = std::max(1, layer.place.dst.h);
            image.allocate(w, h, false);
            Placement local = layer.place;
            local.dst = {0, 0, w, h};
            scaleV210Into(image, local, layer.src, layer.bob);
            blitTile(canvas, layer.place.dst, image);
            break;
        }
        case ComposeLayer::Kind::Image:
            if (layer.image != nullptr)
            {
                blitTile(canvas, layer.dst, *layer.image);
            }
            break;
        }
    }
    if (frame.overlay != nullptr)
    {
        blendOverlay(canvas, *frame.overlay);
    }
    packV210(canvas, out, rowBytes);
}

bool RowCompositor::TapKey::operator==(TapKey const& o) const
{
    return samePlacement(place, o.place) && w == o.w && h == o.h && srcW == o.srcW && srcH == o.srcH && bob == o.bob;
}

bool RowCompositor::plan(ComposeFrame const& frame)
{
    int const W = frame.width;
    int const H = frame.height;
    if (W < 2 || H < 1 || (W & 1) != 0)
    {
        return false;
    }
    frame_ = frame;
    std::vector<std::pair<TapKey, Taps>> cache;
    cache.reserve(frame.layers.size());
    layers_.clear();
    // Layer 0: the background (a colour, or the covered background picture).
    Layer base;
    base.spec.kind = ComposeLayer::Kind::Fill;
    base.spec.dst = {0, 0, W, H};
    base.spec.y = frame.bgY;
    base.spec.cb = frame.bgCb;
    base.spec.cr = frame.bgCr;
    base.spec.image = frame.background != nullptr && frame.background->width == W && frame.background->height == H ? frame.background : nullptr;
    base.w = W;
    base.h = H;
    layers_.push_back(std::move(base));
    for (auto const& spec : frame.layers)
    {
        Layer layer;
        layer.spec = spec;
        switch (spec.kind)
        {
        case ComposeLayer::Kind::Fill:
            layer.w = spec.dst.w;
            layer.h = spec.dst.h;
            break;
        case ComposeLayer::Kind::Packed:
            layer.spec.dst = spec.place.dst;
            layer.w = std::max(2, spec.place.dst.w);
            layer.h = std::max(1, spec.place.dst.h);
            if (spec.src.data == nullptr || spec.src.width <= 0 || spec.src.height <= 0)
            {
                return false;
            }
            break;
        case ComposeLayer::Kind::Image:
            if (spec.image == nullptr)
            {
                continue;
            }
            layer.w = spec.image->width;
            layer.h = spec.image->height;
            layer.opaque = !(spec.image->hasAlpha && spec.image->a.size() == spec.image->y.size());
            break;
        }
        // The row path keeps chroma pairs whole: even x and widths (the layout gives these).
        if (layer.spec.dst.x < 0 || layer.spec.dst.y < 0 || (layer.spec.dst.x & 1) != 0 || (layer.w & 1) != 0 || layer.w <= 0 || layer.h <= 0)
        {
            return false;
        }
        if (spec.kind == ComposeLayer::Kind::Packed)
        {
            TapKey key{spec.place, layer.w, layer.h, spec.src.width, spec.src.height, spec.bob};
            key.place.dst.x = 0;
            key.place.dst.y = 0;
            auto const same = [&](auto const& e) { return e.first == key; };
            Taps const* known = nullptr;
            if (auto hit = std::find_if(tapCache_.begin(), tapCache_.end(), same); hit != tapCache_.end())
            {
                known = &hit->second;
            }
            else if (auto again = std::find_if(cache.begin(), cache.end(), same); again != cache.end())
            {
                known = &again->second;
            }
            Taps taps;
            if (known != nullptr)
            {
                taps = *known;
            }
            else
            {
                // scaleV210Into()'s float expressions, once per placement.
                int const w = layer.w;
                int const h = layer.h;
                Placement const& place = spec.place;
                int const scw = spec.src.width / 2;
                float const csrcW = place.srcW * 0.5f;
                taps.idx.resize(static_cast<std::size_t>(w));
                taps.wpair.resize(static_cast<std::size_t>(w));
                taps.cidx.resize(static_cast<std::size_t>(w / 2));
                taps.cwpair.resize(static_cast<std::size_t>(w / 2));
                auto const pair = [](std::uint32_t wt) { return static_cast<std::int32_t>((1024u - wt) | (wt << 16)); };
                bool identity = true;
                for (int dx = 0; dx < w; ++dx)
                {
                    float const sx = place.srcX + (static_cast<float>(dx) + 0.5f) * place.srcW / static_cast<float>(w) - 0.5f;
                    Tap const t = linearTap(sx, spec.src.width);
                    taps.idx[static_cast<std::size_t>(dx)] = t.i0;
                    taps.wpair[static_cast<std::size_t>(dx)] = pair(t.w);
                    identity = identity && t.w == 0 && t.i0 == taps.idx[0] + dx;
                    if ((dx & 1) == 0)
                    {
                        float const cx = place.srcX * 0.5f + (static_cast<float>(dx / 2) + 0.5f) * csrcW / static_cast<float>(std::max(1, w / 2)) - 0.5f;
                        Tap const c = linearTap(cx, std::max(1, scw));
                        taps.cidx[static_cast<std::size_t>(dx / 2)] = c.i0;
                        taps.cwpair[static_cast<std::size_t>(dx / 2)] = pair(c.w);
                        identity = identity && c.w == 0 && c.i0 == taps.idx[0] / 2 + dx / 2;
                    }
                }
                taps.row0.resize(static_cast<std::size_t>(h));
                taps.row1.resize(static_cast<std::size_t>(h));
                taps.wy.resize(static_cast<std::size_t>(h));
                for (int dy = 0; dy < h; ++dy)
                {
                    float const sy = place.srcY + (static_cast<float>(dy) + 0.5f) * place.srcH / static_cast<float>(h) - 0.5f;
                    Tap const t = spec.bob != Bob::Off ? bobTap(sy, spec.src.height, static_cast<int>(spec.bob)) : linearTap(sy, spec.src.height);
                    taps.row0[static_cast<std::size_t>(dy)] = t.i0;
                    taps.row1[static_cast<std::size_t>(dy)] = t.i1;
                    taps.wy[static_cast<std::size_t>(dy)] = static_cast<std::int32_t>(t.w);
                    identity = identity && t.w == 0 && t.i0 == taps.row0[0] + dy;
                }
                taps.identity = identity && (taps.idx[0] & 1) == 0;
                taps.lumaPairs = true;
                for (int dx = 0; dx < w && taps.lumaPairs; ++dx)
                {
                    taps.lumaPairs = taps.idx[static_cast<std::size_t>(dx)] == taps.idx[0] + 2 * dx;
                }
                taps.chromaPairs = !taps.cidx.empty();
                for (std::size_t k = 0; k < taps.cidx.size() && taps.chromaPairs; ++k)
                {
                    taps.chromaPairs = taps.cidx[k] == taps.cidx[0] + 2 * static_cast<int>(k);
                }
                taps.shiftX = -taps.idx[0]; // relative to the tile: source x = local x − shiftX
                taps.shiftY = -taps.row0[0];
            }
            cache.emplace_back(key, taps);
            // Whole words line up when the output and source x differ by a multiple of 6.
            layer.taps = std::move(taps);
            layer.taps.wordsAlign = layer.taps.identity && ((layer.spec.dst.x + layer.taps.shiftX) % 6 == 0);
        }
        layers_.push_back(std::move(layer));
    }
    tapCache_ = std::move(cache);
    // Bands: rows where the same layers are present.
    std::vector<int> edges{0, H};
    for (auto const& layer : layers_)
    {
        edges.push_back(std::clamp(layer.spec.dst.y, 0, H));
        edges.push_back(std::clamp(layer.spec.dst.y + layer.h, 0, H));
    }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    bands_.clear();
    for (std::size_t e = 0; e + 1 < edges.size(); ++e)
    {
        Band band{edges[e], edges[e + 1], {}};
        band.visible.resize(layers_.size());
        auto const present = [&](Layer const& l) { return l.spec.dst.y <= band.y0 && band.y1 <= l.spec.dst.y + l.h; };
        for (std::size_t i = 0; i < layers_.size(); ++i)
        {
            auto const& layer = layers_[i];
            if (!present(layer))
            {
                continue;
            }
            int const x0 = std::clamp(layer.spec.dst.x, 0, W);
            int const x1 = std::clamp(layer.spec.dst.x + layer.w, 0, W);
            if (x1 <= x0)
            {
                continue;
            }
            std::vector<Span> spans{Span{x0, x1}};
            // Opaque layers above replace every sample they cover.
            for (std::size_t j = i + 1; j < layers_.size() && !spans.empty(); ++j)
            {
                if (layers_[j].opaque && present(layers_[j]))
                {
                    subtract(spans, layers_[j].spec.dst.x, layers_[j].spec.dst.x + layers_[j].w);
                }
            }
            band.visible[i] = std::move(spans);
        }
        bands_.push_back(std::move(band));
    }
    return true;
}

void RowCompositor::drawLayerRow(Layer const& layer, std::vector<Span> const& spans, int y, Scratch& s) const
{
    auto const& spec = layer.spec;
    int const W = frame_.width;
    int const cw = W / 2;
    switch (spec.kind)
    {
    case ComposeLayer::Kind::Fill:
        for (auto const& sp : spans)
        {
            if (spec.image != nullptr)
            {
                auto const& bg = *spec.image;
                std::memcpy(s.y.data() + sp.x0, bg.y.data() + static_cast<std::size_t>(y) * W + sp.x0, static_cast<std::size_t>(sp.x1 - sp.x0) * 2);
                std::memcpy(s.cb.data() + sp.x0 / 2, bg.cb.data() + static_cast<std::size_t>(y) * cw + sp.x0 / 2, static_cast<std::size_t>(sp.x1 - sp.x0));
                std::memcpy(s.cr.data() + sp.x0 / 2, bg.cr.data() + static_cast<std::size_t>(y) * cw + sp.x0 / 2, static_cast<std::size_t>(sp.x1 - sp.x0));
            }
            else
            {
                std::fill(s.y.data() + sp.x0, s.y.data() + sp.x1, spec.y);
                std::fill(s.cb.data() + sp.x0 / 2, s.cb.data() + sp.x1 / 2, spec.cb);
                std::fill(s.cr.data() + sp.x0 / 2, s.cr.data() + sp.x1 / 2, spec.cr);
            }
        }
        break;
    case ComposeLayer::Kind::Image:
    {
        auto const& tile = *spec.image;
        bool const keyed = !layer.opaque;
        int const tw = tile.chromaWidth();
        int const ly = y - spec.dst.y;
        for (auto const& sp : spans)
        {
            for (int X = sp.x0; X < sp.x1; ++X)
            {
                int const lx = X - spec.dst.x;
                auto const t = static_cast<std::size_t>(ly * tile.width + lx);
                int const alpha = keyed ? tile.a[t] : 1023;
                if (alpha <= 0)
                {
                    continue;
                }
                auto& outY = s.y[static_cast<std::size_t>(X)];
                outY = alpha >= 1023 ? tile.y[t] : keyOver(tile.y[t], outY, alpha);
                if ((X & 1) == 0 && lx / 2 < tw && X / 2 < cw)
                {
                    auto const tc = static_cast<std::size_t>(ly * tw + lx / 2);
                    auto& ob = s.cb[static_cast<std::size_t>(X / 2)];
                    auto& orr = s.cr[static_cast<std::size_t>(X / 2)];
                    ob = alpha >= 1023 ? tile.cb[tc] : keyOver(tile.cb[tc], ob, alpha);
                    orr = alpha >= 1023 ? tile.cr[tc] : keyOver(tile.cr[tc], orr, alpha);
                }
            }
        }
        break;
    }
    case ComposeLayer::Kind::Packed:
    {
        auto const& t = layer.taps;
        int const dy = y - spec.dst.y;
        int const r0 = t.row0[static_cast<std::size_t>(dy)];
        int const r1 = t.row1[static_cast<std::size_t>(dy)];
        int const wy = t.wy[static_cast<std::size_t>(dy)];
        int const groups = (spec.src.width + 5) / 6;
        auto const line = [&](int row) { return spec.src.data + static_cast<std::size_t>(row) * static_cast<std::size_t>(spec.src.rowBytes); };
        for (auto const& sp : spans)
        {
            int const lx0 = sp.x0 - spec.dst.x;
            int const n = sp.x1 - sp.x0;
            int const k0 = lx0 / 2;
            int const cn = n / 2;
            if (t.identity)
            {
                // 1:1: the source samples themselves (groups marked direct are copied as words).
                int x = sp.x0;
                while (x < sp.x1)
                {
                    int const g = x / 6;
                    if (!s.direct.empty() && s.direct[static_cast<std::size_t>(g)] != 0 && x == g * 6)
                    {
                        x += 6;
                        continue;
                    }
                    int end = x;
                    while (end < sp.x1 && !(end % 6 == 0 && !s.direct.empty() && s.direct[static_cast<std::size_t>(end / 6)] != 0))
                    {
                        ++end;
                    }
                    int const sx0 = x - spec.dst.x - t.shiftX;
                    int const sx1 = end - spec.dst.x - t.shiftX;
                    int const g0 = sx0 / 6;
                    int const g1 = std::min(groups, (sx1 + 5) / 6);
                    k_->unpack(line(r0), g0, g1, s.sy[0].data(), s.scb[0].data(), s.scr[0].data());
                    std::memcpy(s.y.data() + x, s.sy[0].data() + sx0, static_cast<std::size_t>(end - x) * 2);
                    std::memcpy(s.cb.data() + x / 2, s.scb[0].data() + sx0 / 2, static_cast<std::size_t>(end - x));
                    std::memcpy(s.cr.data() + x / 2, s.scr[0].data() + sx0 / 2, static_cast<std::size_t>(end - x));
                    x = end;
                }
                continue;
            }
            // Source columns this span reads (taps rise with x), as whole groups.
            int const lo = t.idx[static_cast<std::size_t>(lx0)];
            int const hi = t.idx[static_cast<std::size_t>(lx0 + n - 1)] + 1;
            int const clo = cn > 0 ? t.cidx[static_cast<std::size_t>(k0)] : lo / 2;
            int const chi = cn > 0 ? t.cidx[static_cast<std::size_t>(k0 + cn - 1)] + 1 : hi / 2;
            int const g0 = std::min(lo / 6, clo / 3);
            int const g1 = std::min(groups, std::max(hi / 6, chi / 3) + 1);
            auto const* idx = t.idx.data() + lx0;
            auto const* wp = t.wpair.data() + lx0;
            auto const* cidx = t.cidx.data() + k0;
            auto const* cwp = t.cwpair.data() + k0;
            if (wy == 0 || wy == 512)
            {
                // One line: the row tap's own (weight 0), or, at weight 512 (every even ratio), the
                // sum of both lines added on the packed words: (h(r0 + r1) + 1024) >> 11 is
                // (h(r0)·512 + h(r1)·512 + 2^19) >> 20, one unpack and one pass instead of two.
                int const shift = wy == 0 ? 10 : 11;
                if (wy == 0)
                {
                    k_->unpack(line(r0), g0, g1, s.sy[0].data(), s.scb[0].data(), s.scr[0].data());
                }
                else
                {
                    k_->unpackSum(line(r0), line(r1), g0, g1, s.sy[0].data(), s.scb[0].data(), s.scr[0].data());
                }
                if (t.lumaPairs)
                {
                    k_->hfilterRoundPairs(s.sy[0].data() + *idx, wp, n, s.y.data() + sp.x0, shift);
                }
                else
                {
                    k_->hfilterRound(s.sy[0].data(), idx, wp, n, s.y.data() + sp.x0, shift);
                }
                if (t.chromaPairs && cn > 0)
                {
                    k_->hfilterRoundPairs(s.scb[0].data() + *cidx, cwp, cn, s.cb.data() + sp.x0 / 2, shift);
                    k_->hfilterRoundPairs(s.scr[0].data() + *cidx, cwp, cn, s.cr.data() + sp.x0 / 2, shift);
                }
                else
                {
                    k_->hfilterRound(s.scb[0].data(), cidx, cwp, cn, s.cb.data() + sp.x0 / 2, shift);
                    k_->hfilterRound(s.scr[0].data(), cidx, cwp, cn, s.cr.data() + sp.x0 / 2, shift);
                }
            }
            else
            {
                for (int r = 0; r < 2; ++r)
                {
                    k_->unpack(line(r == 0 ? r0 : r1), g0, g1, s.sy[r].data(), s.scb[r].data(), s.scr[r].data());
                }
                for (int r = 0; r < 2; ++r)
                {
                    k_->hfilter(s.sy[r].data(), idx, wp, n, s.hy[r].data());
                    k_->hfilter(s.scb[r].data(), cidx, cwp, cn, s.hcb[r].data());
                    k_->hfilter(s.scr[r].data(), cidx, cwp, cn, s.hcr[r].data());
                }
                k_->vcombine(s.hy[0].data(), s.hy[1].data(), wy, n, s.y.data() + sp.x0);
                k_->vcombine(s.hcb[0].data(), s.hcb[1].data(), wy, cn, s.cb.data() + sp.x0 / 2);
                k_->vcombine(s.hcr[0].data(), s.hcr[1].data(), wy, cn, s.cr.data() + sp.x0 / 2);
            }
        }
        break;
    }
    }
}

void RowCompositor::draw(std::uint8_t* out, int rowBytes, int rowBegin, int rowEnd, Scratch& s) const
{
    int const W = frame_.width;
    int const cw = W / 2;
    int const fullGroups = W / 6;
    int const groups = (W + 5) / 6;
    ensure(s.y, static_cast<std::size_t>(groups) * 6);
    ensure(s.cb, static_cast<std::size_t>(groups) * 3);
    ensure(s.cr, static_cast<std::size_t>(groups) * 3);
    int maxSrc = 0;
    int maxSpan = W;
    for (auto const& layer : layers_)
    {
        if (layer.spec.kind == ComposeLayer::Kind::Packed)
        {
            maxSrc = std::max(maxSrc, (layer.spec.src.width + 5) / 6 * 6);
        }
    }
    for (int r = 0; r < 2; ++r)
    {
        ensure(s.sy[r], static_cast<std::size_t>(maxSrc));
        ensure(s.scb[r], static_cast<std::size_t>(maxSrc / 2));
        ensure(s.scr[r], static_cast<std::size_t>(maxSrc / 2));
        ensure(s.hy[r], static_cast<std::size_t>(maxSpan));
        ensure(s.hcb[r], static_cast<std::size_t>(maxSpan / 2));
        ensure(s.hcr[r], static_cast<std::size_t>(maxSpan / 2));
    }
    s.direct.assign(static_cast<std::size_t>(groups) + 1, 0);
    auto const* overlay = frame_.overlay != nullptr && frame_.overlay->width == W && frame_.overlay->height == frame_.height ? frame_.overlay : nullptr;
    std::size_t band = 0;
    std::vector<std::uint8_t> touched(static_cast<std::size_t>(groups) + 1, 0);
    for (int y = std::max(0, rowBegin); y < std::min(frame_.height, rowEnd); ++y)
    {
        while (band < bands_.size() && bands_[band].y1 <= y)
        {
            ++band;
        }
        auto const& b = bands_[band];
        // Groups copied straight from a 1:1 source: inside a visible span of it, not touched by
        // the overlay or by a keyed layer, and not the partial last group.
        std::fill(s.direct.begin(), s.direct.end(), 0);
        bool anyDirect = false;
        for (std::size_t i = 0; i < layers_.size(); ++i)
        {
            anyDirect = anyDirect || (layers_[i].taps.wordsAlign && !b.visible[i].empty());
        }
        if (anyDirect)
        {
            std::fill(touched.begin(), touched.end(), 0);
            auto const touch = [&](int x0, int x1) {
                for (int g = x0 / 6; g <= (x1 - 1) / 6 && g < groups; ++g)
                {
                    touched[static_cast<std::size_t>(g)] = 1;
                }
            };
            if (overlay != nullptr)
            {
                for (auto const& [x0, x1] : overlay->spans[static_cast<std::size_t>(y)])
                {
                    touch(x0, x1);
                }
            }
            for (std::size_t i = 0; i < layers_.size(); ++i)
            {
                if (!layers_[i].opaque)
                {
                    for (auto const& sp : b.visible[i])
                    {
                        touch(sp.x0, sp.x1);
                    }
                }
            }
            for (std::size_t i = 0; i < layers_.size(); ++i)
            {
                if (!layers_[i].taps.wordsAlign)
                {
                    continue;
                }
                for (auto const& sp : b.visible[i])
                {
                    for (int g = (sp.x0 + 5) / 6; g < sp.x1 / 6 && g < fullGroups; ++g)
                    {
                        if (touched[static_cast<std::size_t>(g)] == 0)
                        {
                            s.direct[static_cast<std::size_t>(g)] = static_cast<std::uint8_t>(i);
                        }
                    }
                }
            }
        }
        for (std::size_t i = 0; i < layers_.size(); ++i)
        {
            if (!b.visible[i].empty())
            {
                drawLayerRow(layers_[i], b.visible[i], y, s);
            }
        }
        if (overlay != nullptr)
        {
            // blendOverlay() on this row.
            auto const rowOffset = static_cast<std::size_t>(y) * static_cast<std::size_t>(W);
            auto const chromaOffset = static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
            for (auto const& [x0, x1] : overlay->spans[static_cast<std::size_t>(y)])
            {
                for (int x = x0; x < x1; ++x)
                {
                    int const a = overlay->a[rowOffset + static_cast<std::size_t>(x)];
                    auto& dstY = s.y[static_cast<std::size_t>(x)];
                    dstY = static_cast<std::uint16_t>((overlay->y[rowOffset + static_cast<std::size_t>(x)] * a + dstY * (255 - a) + 127) / 255);
                    if ((x & 1) == 0 && x / 2 < cw)
                    {
                        auto const c = chromaOffset + static_cast<std::size_t>(x / 2);
                        int const a2 = overlay->ca[c];
                        if (a2 != 0)
                        {
                            auto& cb = s.cb[static_cast<std::size_t>(x / 2)];
                            auto& cr = s.cr[static_cast<std::size_t>(x / 2)];
                            cb = static_cast<std::uint16_t>((overlay->cb[c] * a2 + cb * (255 - a2) + 127) / 255);
                            cr = static_cast<std::uint16_t>((overlay->cr[c] * a2 + cr * (255 - a2) + 127) / 255);
                        }
                    }
                }
            }
        }
        auto* dst = out + static_cast<std::size_t>(y) * static_cast<std::size_t>(rowBytes);
        if (fullGroups < groups)
        {
            // packV210Line()'s last partial group: zeros past the width.
            for (int x = W; x < groups * 6; ++x)
            {
                s.y[static_cast<std::size_t>(x)] = 0;
            }
            for (int c = cw; c < groups * 3; ++c)
            {
                s.cb[static_cast<std::size_t>(c)] = 0;
                s.cr[static_cast<std::size_t>(c)] = 0;
            }
        }
        if (!anyDirect)
        {
            k_->pack(s.y.data(), s.cb.data(), s.cr.data(), 0, groups, dst);
        }
        else
        {
            int g = 0;
            while (g < groups)
            {
                int end = g + 1;
                auto const mark = s.direct[static_cast<std::size_t>(g)];
                while (end < groups && s.direct[static_cast<std::size_t>(end)] == mark)
                {
                    ++end;
                }
                if (mark == 0)
                {
                    k_->pack(s.y.data(), s.cb.data(), s.cr.data(), g, end, dst);
                }
                else
                {
                    auto const& layer = layers_[mark];
                    auto const& t = layer.taps;
                    int const srcRow = y - layer.spec.dst.y - t.shiftY;
                    int const srcGroup = (g * 6 - layer.spec.dst.x - t.shiftX) / 6;
                    copyWords(layer.spec.src.data + static_cast<std::size_t>(srcRow) * static_cast<std::size_t>(layer.spec.src.rowBytes) + static_cast<std::size_t>(srcGroup) * 16u,
                        dst + static_cast<std::size_t>(g) * 16u, (end - g) * 4);
                }
                g = end;
            }
        }
        if (static_cast<std::size_t>(groups) * 16u < static_cast<std::size_t>(rowBytes))
        {
            std::memset(dst + static_cast<std::size_t>(groups) * 16u, 0, static_cast<std::size_t>(rowBytes) - static_cast<std::size_t>(groups) * 16u);
        }
    }
}
} // namespace mv

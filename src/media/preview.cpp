#include "media/preview.hpp"

#include "media/nv12scale.hpp"
#include "media/v210kernels.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace mv
{
PreviewRegion mosaicRegion(int head, int heads, VideoFormat const& format)
{
    PreviewRegion cell{0, 0, kMosaicWidth, kMosaicHeight};
    if (heads > 1)
    {
        cell.w = kMosaicWidth / 2;
        cell.h = kMosaicHeight / 2;
        cell.x = ((head - 1) % 2) * cell.w;
        cell.y = ((head - 1) / 2) * cell.h;
    }
    if (format.width <= 0 || format.height <= 0)
    {
        return cell;
    }
    // Fit, keeping the aspect: the full width when the raster is at least as wide as the cell.
    int w = cell.w;
    int h = static_cast<int>(static_cast<long long>(cell.w) * format.height / format.width);
    if (h > cell.h)
    {
        h = cell.h;
        w = static_cast<int>(static_cast<long long>(cell.h) * format.width / format.height);
    }
    w = std::max(2, w & ~1);
    h = std::max(2, h & ~1);
    return {cell.x + ((cell.w - w) / 2 & ~1), cell.y + ((cell.h - h) / 2 & ~1), w, h};
}

PreviewPlan previewPlan(Config const& cfg)
{
    PreviewPlan plan;
    plan.webrtc = cfg.previewMode == "webrtc";
    plan.jpeg = !plan.webrtc;
    plan.ownMediamtx = plan.webrtc && cfg.previewPublishUrl.empty();
    plan.path = cfg.previewPathPrefix + "/heads";
    auto const base = cfg.previewPublishUrl.empty() ? "rtsp://127.0.0.1:" + std::to_string(cfg.mediamtxRtspPort) : cfg.previewPublishUrl;
    plan.publishUrl = base + "/" + plan.path;
    return plan;
}

namespace
{
std::string ownHost(Config const& cfg)
{
    return cfg.nmosHostAddress.empty() ? std::string("127.0.0.1") : cfg.nmosHostAddress;
}
} // namespace

std::string previewWhepUrl(Config const& cfg)
{
    auto const base = cfg.previewWhepUrl.empty() ? "http://" + ownHost(cfg) + ":" + std::to_string(cfg.mediamtxWhepPort) : cfg.previewWhepUrl;
    return base + "/" + previewPlan(cfg).path + "/whep";
}

std::string previewHlsUrl(Config const& cfg)
{
    auto const base = cfg.previewHlsUrl.empty() ? "http://" + ownHost(cfg) + ":" + std::to_string(cfg.mediamtxHlsPort) : cfg.previewHlsUrl;
    return base + "/" + previewPlan(cfg).path + "/index.m3u8";
}

void scaleToNv12(Frame422 const& src, int width, int height, std::uint8_t* nv12, int blockRowBegin, int blockRowEnd)
{
    std::uint8_t* chroma = nv12 + static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    int const end = blockRowEnd < 0 ? height / 2 : std::min(blockRowEnd, height / 2);
    for (int by = std::max(0, blockRowBegin); by < end; ++by)
    {
        for (int bx = 0; bx < width / 2; ++bx)
        {
            nv12::block(src.y.data(), src.cb.data(), src.cr.data(), src.width, src.height, width, height, bx, by, nv12, width, chroma, width);
        }
    }
}

void scaleV210ToNv12(V210View const& src, int width, int height, std::uint8_t* nv12, int blockRowBegin, int blockRowEnd)
{
    if (src.data == nullptr || src.width < 2 || src.height < 1 || width < 2 || height < 2)
    {
        return;
    }
    auto const& k = v210k::active();
    int const srcW = src.width;
    int const srcH = src.height;
    int const cw = srcW / 2;
    int const groups = (srcW + 5) / 6;
    std::uint8_t* chroma = nv12 + static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    int const end = blockRowEnd < 0 ? height / 2 : std::min(blockRowEnd, height / 2);
    // Unpacked source lines [first, first + count) of the current block row.
    std::vector<std::uint16_t> y, cb, cr;
    int first = 0;
    int count = 0;
    std::size_t const yStride = static_cast<std::size_t>(groups) * 6 + v210k::kSlack;
    std::size_t const cStride = static_cast<std::size_t>(groups) * 3 + v210k::kSlack;
    for (int by = std::max(0, blockRowBegin); by < end; ++by)
    {
        // nv12::block() reads the luma lines of both output rows and the chroma lines of the pair.
        int a0 = 0, a1 = 0, b0 = 0, b1 = 0, c0 = 0, c1 = 0;
        nv12::span(by * 2, 1, srcH, height, a0, a1);
        nv12::span(by * 2 + 1, 1, srcH, height, b0, b1);
        nv12::span(by * 2, 2, srcH, height, c0, c1);
        first = std::min({a0, b0, c0});
        count = std::max({a1, b1, c1}) - first;
        y.resize(yStride * static_cast<std::size_t>(count));
        cb.resize(cStride * static_cast<std::size_t>(count));
        cr.resize(cb.size());
        for (int r = 0; r < count; ++r)
        {
            k.unpack(src.data + static_cast<std::size_t>(first + r) * static_cast<std::size_t>(src.rowBytes), 0, groups, y.data() + yStride * static_cast<std::size_t>(r),
                cb.data() + cStride * static_cast<std::size_t>(r), cr.data() + cStride * static_cast<std::size_t>(r));
        }
        auto const yAt = [&](int sy, int sx) { return y[yStride * static_cast<std::size_t>(sy - first) + static_cast<std::size_t>(sx)]; };
        auto const cbAt = [&](int sy, int c) { return cb[cStride * static_cast<std::size_t>(sy - first) + static_cast<std::size_t>(c)]; };
        auto const crAt = [&](int sy, int c) { return cr[cStride * static_cast<std::size_t>(sy - first) + static_cast<std::size_t>(c)]; };
        for (int bx = 0; bx < width / 2; ++bx)
        {
            // nv12::block() with the lines from the unpacked band.
            for (int dy = 0; dy < 2; ++dy)
            {
                int y0 = 0, y1 = 0;
                nv12::span(by * 2 + dy, 1, srcH, height, y0, y1);
                for (int dx = 0; dx < 2; ++dx)
                {
                    int x0 = 0, x1 = 0;
                    nv12::span(bx * 2 + dx, 1, srcW, width, x0, x1);
                    unsigned sum = 0;
                    for (int sy = y0; sy < y1; ++sy)
                    {
                        for (int sx = x0; sx < x1; ++sx)
                        {
                            sum += yAt(sy, sx);
                        }
                    }
                    nv12[(by * 2 + dy) * width + bx * 2 + dx] = nv12::to8(sum, static_cast<unsigned>((y1 - y0) * (x1 - x0)));
                }
            }
            int y0 = 0, y1 = 0, x0 = 0, x1 = 0;
            nv12::span(by * 2, 2, srcH, height, y0, y1);
            nv12::span(bx * 2, 2, srcW, width, x0, x1);
            int const cc0 = x0 / 2 < cw ? x0 / 2 : cw - 1;
            int const cc1 = (x1 + 1) / 2 > cc0 ? ((x1 + 1) / 2 < cw ? (x1 + 1) / 2 : cw) : cc0 + 1;
            unsigned sumCb = 0;
            unsigned sumCr = 0;
            for (int sy = y0; sy < y1; ++sy)
            {
                for (int c = cc0; c < cc1; ++c)
                {
                    sumCb += cbAt(sy, c);
                    sumCr += crAt(sy, c);
                }
            }
            unsigned const n = static_cast<unsigned>((y1 - y0) * (cc1 - cc0));
            chroma[by * width + bx * 2] = nv12::to8(sumCb, n);
            chroma[by * width + bx * 2 + 1] = nv12::to8(sumCr, n);
        }
    }
}

PreviewMosaic::PreviewMosaic(int heads)
    : heads_(heads)
    , nv12_(static_cast<std::size_t>(kMosaicWidth) * kMosaicHeight * 3 / 2, 128)
    , regions_(static_cast<std::size_t>(std::max(1, heads)))
{
    // Limited-range black: Y 16, Cb and Cr 128.
    std::fill(nv12_.begin(), nv12_.begin() + static_cast<std::ptrdiff_t>(kMosaicWidth) * kMosaicHeight, std::uint8_t{16});
}

void PreviewMosaic::put(int head, VideoFormat const& format, std::uint8_t const* nv12)
{
    if (head < 1 || head > heads_ || nv12 == nullptr)
    {
        return;
    }
    auto const region = mosaicRegion(head, heads_, format);
    std::uint8_t* luma = nv12_.data();
    std::uint8_t* chroma = luma + static_cast<std::size_t>(kMosaicWidth) * kMosaicHeight;
    std::lock_guard lock{mu_};
    auto& last = regions_[static_cast<std::size_t>(head - 1)];
    if (last.w != region.w || last.h != region.h || last.x != region.x || last.y != region.y)
    {
        // A new raster of this head: the old picture's edges must not stay around the new one.
        for (int y = last.y; y < last.y + last.h; ++y)
        {
            std::memset(luma + y * kMosaicWidth + last.x, 16, static_cast<std::size_t>(last.w));
        }
        for (int y = last.y / 2; y < (last.y + last.h) / 2; ++y)
        {
            std::memset(chroma + y * kMosaicWidth + last.x, 128, static_cast<std::size_t>(last.w));
        }
        last = region;
    }
    for (int y = 0; y < region.h; ++y)
    {
        std::memcpy(luma + (region.y + y) * kMosaicWidth + region.x, nv12 + static_cast<std::size_t>(y) * region.w, static_cast<std::size_t>(region.w));
    }
    std::uint8_t const* tileChroma = nv12 + static_cast<std::size_t>(region.w) * region.h;
    for (int y = 0; y < region.h / 2; ++y)
    {
        std::memcpy(chroma + (region.y / 2 + y) * kMosaicWidth + region.x, tileChroma + static_cast<std::size_t>(y) * region.w,
            static_cast<std::size_t>(region.w));
    }
}

void PreviewMosaic::copy(std::uint8_t* luma, int lumaPitch, std::uint8_t* chroma, int chromaPitch) const
{
    std::uint8_t const* srcLuma = nv12_.data();
    std::uint8_t const* srcChroma = srcLuma + static_cast<std::size_t>(kMosaicWidth) * kMosaicHeight;
    std::lock_guard lock{mu_};
    for (int y = 0; y < kMosaicHeight; ++y)
    {
        std::memcpy(luma + static_cast<std::ptrdiff_t>(y) * lumaPitch, srcLuma + static_cast<std::size_t>(y) * kMosaicWidth, kMosaicWidth);
    }
    for (int y = 0; y < kMosaicHeight / 2; ++y)
    {
        std::memcpy(chroma + static_cast<std::ptrdiff_t>(y) * chromaPitch, srcChroma + static_cast<std::size_t>(y) * kMosaicWidth, kMosaicWidth);
    }
}
} // namespace mv

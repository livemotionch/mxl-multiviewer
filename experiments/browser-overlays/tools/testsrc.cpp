// Browser-overlay experiment: N test inputs in one process (one thread per input).
// Video: a solid colour per input (its "palette" colour, used by the browser to find the
// layout from the picture), grey bars, a band of fine lines, and a box that moves.
// Audio: 8 channels of 1 kHz tone, a different level per input and channel; inputs above
// --silent-from and the last channel of every input are silent.
// Sync: input 1 flashes white for two frames every 100 frames (2 s at 50p); at the same TAI
// instant its channels 1-2 jump from -40 to -3 dBFS for 100 ms (meter-to-picture latency).
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace
{
std::atomic<bool> gRun{true};
void onSignal(int) { gRun = false; }

std::string arg(int argc, char** argv, char const* name, std::string const& fallback)
{
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::string(argv[i]) == name)
        {
            return argv[i + 1];
        }
    }
    return fallback;
}

// 16 colours, BT.709 limited range, far apart in RGB. Also in client/overlay.js (PALETTE).
struct Rgb
{
    int r, g, b;
};
Rgb const kPalette[16] = {{200, 40, 40}, {40, 160, 40}, {40, 60, 200}, {200, 180, 30}, {160, 40, 160}, {30, 170, 170}, {220, 120, 30}, {110, 110, 110},
    {120, 30, 30}, {30, 90, 30}, {30, 30, 110}, {120, 110, 20}, {90, 20, 90}, {20, 100, 100}, {230, 160, 160}, {160, 200, 230}};

struct Ycc
{
    std::uint16_t y, cb, cr;
};
Ycc toYcc(Rgb c)
{
    double const r = c.r / 255.0, g = c.g / 255.0, b = c.b / 255.0;
    double const y = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    double const cb = (b - y) / 1.8556;
    double const cr = (r - y) / 1.5748;
    return {static_cast<std::uint16_t>(std::lround(64 + 876 * y)), static_cast<std::uint16_t>(std::lround(512 + 896 * cb)),
        static_cast<std::uint16_t>(std::lround(512 + 896 * cr))};
}

std::size_t v210Row(int width) { return static_cast<std::size_t>((width + 47) / 48) * 128; }

// Planar 10-bit picture packed to v210 (width a multiple of 6 here).
void pack(std::vector<std::uint16_t> const& y, std::vector<std::uint16_t> const& cb, std::vector<std::uint16_t> const& cr, int w, int h, std::uint8_t* out)
{
    std::size_t const row = v210Row(w);
    for (int line = 0; line < h; ++line)
    {
        auto* dst = reinterpret_cast<std::uint32_t*>(out + row * static_cast<std::size_t>(line));
        std::memset(dst, 0, row);
        auto const* Y = &y[static_cast<std::size_t>(line) * w];
        auto const* B = &cb[static_cast<std::size_t>(line) * (w / 2)];
        auto const* R = &cr[static_cast<std::size_t>(line) * (w / 2)];
        for (int g = 0; g < w / 6; ++g)
        {
            int const x = g * 6, c = g * 3;
            dst[g * 4 + 0] = B[c] | (Y[x] << 10) | (static_cast<std::uint32_t>(R[c]) << 20);
            dst[g * 4 + 1] = Y[x + 1] | (B[c + 1] << 10) | (static_cast<std::uint32_t>(Y[x + 2]) << 20);
            dst[g * 4 + 2] = R[c + 1] | (Y[x + 3] << 10) | (static_cast<std::uint32_t>(B[c + 2]) << 20);
            dst[g * 4 + 3] = Y[x + 4] | (R[c + 2] << 10) | (static_cast<std::uint32_t>(Y[x + 5]) << 20);
        }
    }
}

void runInput(std::string const& domain, int input, int w, int h, int rate, int channels, int silentFrom, bool flash)
{
    auto* instance = mxlCreateInstance(domain.c_str(), nullptr);
    char vid[64], aud[64];
    std::snprintf(vid, sizeof(vid), "11111111-0000-4000-8000-%012d", input);
    std::snprintf(aud, sizeof(aud), "22222222-0000-4000-8000-%012d", input);
    std::string const label = "TEST " + std::to_string(input);
    std::string const vdef = std::string("{\"id\":\"") + vid + "\",\"format\":\"urn:x-nmos:format:video\",\"label\":\"" + label +
                             "\",\"description\":\"testsrc\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"" + label + ":Video\"]},\"parents\":[],\"media_type\":\"video/v210\",\"grain_rate\":{\"numerator\":" +
                             std::to_string(rate) + ",\"denominator\":1},\"frame_width\":" + std::to_string(w) + ",\"frame_height\":" + std::to_string(h) +
                             ",\"interlace_mode\":\"progressive\",\"colorspace\":\"BT709\",\"components\":[]}";
    std::string const adef = std::string("{\"id\":\"") + aud + "\",\"format\":\"urn:x-nmos:format:audio\",\"label\":\"" + label +
                             " audio\",\"description\":\"testsrc\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"" + label + ":Audio\"]},\"parents\":[],\"media_type\":\"audio/float32\",\"sample_rate\":{\"numerator\":48000,\"denominator\":1},"
                             "\"channel_count\":" + std::to_string(channels) + ",\"bit_depth\":32}";
    mxlFlowWriter writer = nullptr;
    mxlFlowWriter audioWriter = nullptr;
    if (instance == nullptr || mxlCreateFlowWriter(instance, vdef.c_str(), "{\"maxCommitBatchSizeHint\":1}", &writer, nullptr, nullptr) != MXL_STATUS_OK ||
        mxlCreateFlowWriter(instance, adef.c_str(), "{\"maxCommitBatchSizeHint\":480}", &audioWriter, nullptr, nullptr) != MXL_STATUS_OK)
    {
        std::cerr << "input " << input << ": writer failed\n";
        return;
    }
    // Base picture, planar.
    std::vector<std::uint16_t> Y(static_cast<std::size_t>(w) * h), CB(static_cast<std::size_t>(w / 2) * h), CR(static_cast<std::size_t>(w / 2) * h);
    Ycc const bg = toYcc(kPalette[(input - 1) % 16]);
    for (int line = 0; line < h; ++line)
    {
        for (int x = 0; x < w; ++x)
        {
            std::uint16_t yv = bg.y, cbv = bg.cb, crv = bg.cr;
            double const fy = static_cast<double>(line) / h;
            if (fy >= 0.55 && fy < 0.68)
            {
                int const bar = x * 8 / w;
                yv = static_cast<std::uint16_t>(64 + bar * 876 / 7);
                cbv = crv = 512;
            }
            else if (fy >= 0.70 && fy < 0.76)
            {
                // Fine detail: 1-pixel lines every 4 pixels, a 2-pixel checker in the right half.
                bool const on = x < w / 2 ? (x % 4 == 0) : (((x / 2) + (line / 2)) % 2 == 0);
                yv = on ? 900 : 120;
                cbv = crv = 512;
            }
            Y[static_cast<std::size_t>(line) * w + x] = yv;
            if (x % 2 == 0)
            {
                CB[static_cast<std::size_t>(line) * (w / 2) + x / 2] = cbv;
                CR[static_cast<std::size_t>(line) * (w / 2) + x / 2] = crv;
            }
        }
    }
    std::size_t const bytes = v210Row(w) * static_cast<std::size_t>(h);
    // One packed picture per box position (50 positions, one per frame of a 1 s cycle at 50p),
    // and a white flash picture: no packing in the loop, one memcpy per grain.
    int const positions = rate;
    std::vector<std::vector<std::uint8_t>> frames(static_cast<std::size_t>(positions));
    int const boxW = w / 10, boxY0 = h * 80 / 100, boxY1 = h * 92 / 100;
    for (int p = 0; p < positions; ++p)
    {
        auto y = Y;
        auto cb = CB;
        auto cr = CR;
        int const x0 = (w - boxW) * p / positions / 2 * 2;
        for (int line = boxY0; line < boxY1; ++line)
        {
            for (int x = x0; x < x0 + boxW; ++x)
            {
                y[static_cast<std::size_t>(line) * w + x] = 940;
                if (x % 2 == 0)
                {
                    cb[static_cast<std::size_t>(line) * (w / 2) + x / 2] = 512;
                    cr[static_cast<std::size_t>(line) * (w / 2) + x / 2] = 512;
                }
            }
        }
        frames[static_cast<std::size_t>(p)].resize(bytes);
        pack(y, cb, cr, w, h, frames[static_cast<std::size_t>(p)].data());
    }
    std::vector<std::uint8_t> white(bytes);
    {
        std::vector<std::uint16_t> y(Y.size(), 940), c(CB.size(), 512);
        pack(y, c, c, w, h, white.data());
    }
    mxlRational grainRate{rate, 1};
    mxlRational audioRate{48000, 1};
    std::uint64_t index = mxlGetCurrentIndex(&grainRate);
    std::vector<float> gain(static_cast<std::size_t>(channels));
    for (int ch = 0; ch < channels; ++ch)
    {
        double db = -6.0 - 4.0 * ch - 3.0 * ((input - 1) % 4);
        bool const silent = input >= silentFrom || ch == channels - 1;
        gain[static_cast<std::size_t>(ch)] = silent ? 0.f : static_cast<float>(std::pow(10.0, db / 20.0));
    }
    std::size_t const perGrain = static_cast<std::size_t>(48000 / rate);
    std::uint64_t const period = static_cast<std::uint64_t>(rate) * 2;
    while (gRun.load())
    {
        auto const now = mxlGetCurrentIndex(&grainRate);
        if (now > index)
        {
            index = now;
        }
        mxlSleepUntil(mxlIndexToTimestamp(&grainRate, index));
        mxlGrainInfo grain{};
        std::uint8_t* payload = nullptr;
        if (mxlFlowWriterOpenGrain(writer, index, &grain, &payload) == MXL_STATUS_OK && payload != nullptr)
        {
            bool const lit = flash && (index % period) < 2;
            auto const& picture = lit ? white : frames[static_cast<std::size_t>(index % static_cast<std::uint64_t>(positions))];
            std::memcpy(payload, picture.data(), std::min<std::size_t>(bytes, grain.grainSize));
            grain.validSlices = grain.totalSlices;
            grain.flags = 0;
            mxlFlowWriterCommitGrain(writer, &grain);
        }
        std::size_t count = perGrain;
        std::size_t maxWrite = count;
        mxlFlowWriterGetMaxWriteLengthSamples(audioWriter, &maxWrite);
        count = std::min(count, maxWrite);
        std::uint64_t const first = mxlTimestampToIndex(&audioRate, mxlIndexToTimestamp(&grainRate, index));
        std::uint64_t const end = first + count;
        // The burst starts at the TAI time of the flash grain and lasts 100 ms.
        std::uint64_t const flashGrain = index - (index % period);
        std::uint64_t const burstStart = mxlTimestampToIndex(&audioRate, mxlIndexToTimestamp(&grainRate, flashGrain));
        mxlMutableWrappedMultiBufferSlice slice{};
        if (count > 0 && mxlFlowWriterOpenSamples(audioWriter, end, count, &slice) == MXL_STATUS_OK)
        {
            for (int ch = 0; ch < channels && ch < static_cast<int>(slice.count); ++ch)
            {
                std::size_t filled = 0;
                for (int frag = 0; frag < 2 && filled < count; ++frag)
                {
                    auto* pointer = static_cast<char*>(slice.base.fragments[frag].pointer);
                    if (pointer == nullptr)
                    {
                        continue;
                    }
                    auto* dst = reinterpret_cast<float*>(pointer + static_cast<std::size_t>(ch) * slice.stride);
                    std::size_t const room = slice.base.fragments[frag].size / sizeof(float);
                    std::size_t const take = std::min(room, count - filled);
                    for (std::size_t s = 0; s < take; ++s)
                    {
                        std::uint64_t const n = first + filled + s;
                        float g = gain[static_cast<std::size_t>(ch)];
                        if (flash && ch < 2)
                        {
                            g = (n >= burstStart && n < burstStart + 4800) ? 0.708f : 0.01f;
                        }
                        dst[s] = g * static_cast<float>(std::sin(2.0 * M_PI * (1000.0 + 50.0 * ch) * static_cast<double>(n % 48000) / 48000.0));
                    }
                    filled += take;
                }
            }
            mxlFlowWriterCommitSamples(audioWriter);
        }
        ++index;
    }
    mxlReleaseFlowWriter(instance, writer);
    mxlReleaseFlowWriter(instance, audioWriter);
    mxlDestroyInstance(instance);
}
} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    auto const domain = arg(argc, argv, "--domain", "");
    int const inputs = std::stoi(arg(argc, argv, "--inputs", "16"));
    int const w = std::stoi(arg(argc, argv, "--width", "1920"));
    int const h = std::stoi(arg(argc, argv, "--height", "1080"));
    int const rate = std::stoi(arg(argc, argv, "--rate", "50"));
    int const channels = std::stoi(arg(argc, argv, "--channels", "8"));
    int const silentFrom = std::stoi(arg(argc, argv, "--silent-from", "13"));
    if (domain.empty() || w % 6 != 0)
    {
        std::cerr << "usage: mxl-mv-testsrc --domain DIR [--inputs 16 --width 1920 --height 1080 --rate 50 --channels 8 --silent-from 13] (width % 6 == 0)\n";
        return 2;
    }
    std::vector<std::thread> threads;
    for (int input = 1; input <= inputs; ++input)
    {
        threads.emplace_back(runInput, domain, input, w, h, rate, channels, silentFrom, input == 1);
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    return 0;
}

// mxl-mv-compare <domain A> <flow A> <domain B> <flow B> <seconds>: grain by grain, from the
// current index on, whether two video flows hold the same bytes for the same index (Livemotion
// 1.5.1-lm.3: a head with MV_GPU_FLOWS=auto against the same head of a multiviewer with off).
// One JSON line per second and a summary line; exit 0 when no index differed.
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace
{
mxlFlowReader open(mxlInstance instance, char const* flow)
{
    for (int i = 0; i < 100; ++i)
    {
        mxlFlowReader reader = nullptr;
        if (mxlCreateFlowReader(instance, flow, nullptr, &reader) == MXL_STATUS_OK)
        {
            return reader;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return nullptr;
}

// The grain's bytes are valid only while the writer has not lapped it: read it again after use.
bool still(mxlFlowReader reader, std::uint64_t index)
{
    mxlGrainInfo info{};
    std::uint8_t* payload = nullptr;
    return mxlFlowReaderGetGrainNonBlocking(reader, index, &info, &payload) == MXL_STATUS_OK && info.index == index;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc < 6)
    {
        std::fprintf(stderr, "usage: mxl-mv-compare domainA flowA domainB flowB seconds\n");
        return 2;
    }
    auto* instA = mxlCreateInstance(argv[1], nullptr);
    auto* instB = mxlCreateInstance(argv[3], nullptr);
    if (instA == nullptr || instB == nullptr)
    {
        std::fprintf(stderr, "no instance\n");
        return 1;
    }
    auto* a = open(instA, argv[2]);
    auto* b = open(instB, argv[4]);
    if (a == nullptr || b == nullptr)
    {
        std::fprintf(stderr, "no flow\n");
        return 1;
    }
    mxlFlowInfo info{};
    mxlFlowReaderGetInfo(a, &info);
    mxlRational rate = info.config.common.grainRate;
    std::uint64_t const period = mxlIndexToTimestamp(&rate, 1001) - mxlIndexToTimestamp(&rate, 1000);
    double const seconds = std::atof(argv[5]);
    std::uint64_t index = mxlGetCurrentIndex(&rate);
    std::uint64_t const end = index + static_cast<std::uint64_t>(seconds * rate.numerator / std::max<std::int64_t>(1, rate.denominator));
    std::uint64_t same = 0, different = 0, missing = 0, lapped = 0;
    std::uint64_t secSame = 0, secDifferent = 0, secMissing = 0;
    std::uint64_t firstDifferent = 0;
    std::string differentAt; // the first indices that differ, relative to the start
    std::uint64_t const start = index;
    auto next = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (; index < end; ++index)
    {
        mxlGrainInfo ga{}, gb{};
        std::uint8_t* pa = nullptr;
        std::uint8_t* pb = nullptr;
        bool const okA = mxlFlowReaderGetGrain(a, index, 4 * period, &ga, &pa) == MXL_STATUS_OK && ga.index == index && pa != nullptr &&
                         (ga.flags & MXL_GRAIN_FLAG_INVALID) == 0;
        bool const okB = mxlFlowReaderGetGrain(b, index, 4 * period, &gb, &pb) == MXL_STATUS_OK && gb.index == index && pb != nullptr &&
                         (gb.flags & MXL_GRAIN_FLAG_INVALID) == 0;
        if (!okA || !okB)
        {
            ++missing;
            ++secMissing;
        }
        else
        {
            bool const equal = ga.grainSize == gb.grainSize && std::memcmp(pa, pb, ga.grainSize) == 0;
            if (!still(a, index) || !still(b, index))
            {
                ++lapped;
            }
            else if (equal)
            {
                ++same;
                ++secSame;
            }
            else
            {
                if (different == 0)
                {
                    firstDifferent = index;
                }
                if (different < 20)
                {
                    differentAt += (differentAt.empty() ? "" : ",") + std::to_string(index - start);
                }
                ++different;
                ++secDifferent;
            }
        }
        // Behind by more than a few grains (the rings are short): skip ahead.
        std::uint64_t const now = mxlGetCurrentIndex(&rate);
        if (now > index + 6)
        {
            missing += now - 2 - index;
            index = now - 2;
        }
        if (std::chrono::steady_clock::now() >= next)
        {
            next += std::chrono::seconds(1);
            std::printf("{\"same\":%llu,\"different\":%llu,\"missing\":%llu}\n", (unsigned long long)secSame, (unsigned long long)secDifferent,
                (unsigned long long)secMissing);
            std::fflush(stdout);
            secSame = secDifferent = secMissing = 0;
        }
    }
    std::printf("{\"summary\":true,\"same\":%llu,\"different\":%llu,\"missing\":%llu,\"lapped\":%llu,\"first_different\":%llu,\"different_at\":[%s]}\n",
        (unsigned long long)same, (unsigned long long)different, (unsigned long long)missing, (unsigned long long)lapped, (unsigned long long)firstDifferent,
        differentAt.c_str());
    mxlReleaseFlowReader(instA, a);
    mxlReleaseFlowReader(instB, b);
    mxlDestroyInstance(instA);
    mxlDestroyInstance(instB);
    return different == 0 && same > 0 ? 0 : 1;
}

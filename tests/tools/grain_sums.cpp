// mxl-mv-sums <domain> <flow> <seconds>: every grain of a video flow from its current index on,
// one line each: `<index> <hash> <flags>` (Livemotion, handover: tests/integration/handover.py).
// The hash is FNV-1a 64 of the payload; flags 0: valid, 1: committed invalid, or still partial
// four grains after its time,
// 2: missing (not there within four grains, or another index in its slot), 3: lapped while read.
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        std::fprintf(stderr, "usage: mxl-mv-sums domain flow seconds\n");
        return 2;
    }
    auto* instance = mxlCreateInstance(argv[1], nullptr);
    if (instance == nullptr)
    {
        std::fprintf(stderr, "no instance\n");
        return 1;
    }
    mxlFlowReader reader = nullptr;
    for (int i = 0; i < 100 && mxlCreateFlowReader(instance, argv[2], nullptr, &reader) != MXL_STATUS_OK; ++i)
    {
        reader = nullptr;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (reader == nullptr)
    {
        std::fprintf(stderr, "no flow\n");
        return 1;
    }
    mxlFlowInfo info{};
    mxlFlowReaderGetInfo(reader, &info);
    mxlRational rate = info.config.common.grainRate;
    std::uint64_t const period = mxlIndexToTimestamp(&rate, 1001) - mxlIndexToTimestamp(&rate, 1000);
    std::uint64_t index = mxlGetCurrentIndex(&rate);
    std::uint64_t const end = index + static_cast<std::uint64_t>(std::atof(argv[3]) * rate.numerator / (rate.denominator > 0 ? rate.denominator : 1));
    for (; index < end; ++index)
    {
        mxlGrainInfo grain{};
        std::uint8_t* payload = nullptr;
        auto const status = mxlFlowReaderGetGrain(reader, index, 4 * period, &grain, &payload);
        if (status != MXL_STATUS_OK || payload == nullptr || grain.index != index)
        {
            std::printf("%llu - 2\n", static_cast<unsigned long long>(index));
            continue;
        }
        // MXL moves the head when a grain is opened: wait (up to four grains) until it is complete.
        auto const deadline = mxlGetTime() + 4 * period;
        while (grain.validSlices < grain.totalSlices && (grain.flags & MXL_GRAIN_FLAG_INVALID) == 0 && mxlGetTime() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
            if (mxlFlowReaderGetGrainNonBlocking(reader, index, &grain, &payload) != MXL_STATUS_OK || grain.index != index)
            {
                break;
            }
        }
        std::uint64_t hash = 1469598103934665603ull;
        for (std::uint32_t i = 0; i < grain.grainSize; ++i)
        {
            hash = (hash ^ payload[i]) * 1099511628211ull;
        }
        int flags = (grain.flags & MXL_GRAIN_FLAG_INVALID) != 0 || grain.validSlices != grain.totalSlices ? 1 : 0;
        mxlGrainInfo again{};
        std::uint8_t* still = nullptr;
        if (mxlFlowReaderGetGrainNonBlocking(reader, index, &again, &still) != MXL_STATUS_OK || again.index != index)
        {
            flags = 3;
        }
        std::printf("%llu %016llx %d\n", static_cast<unsigned long long>(index), static_cast<unsigned long long>(hash), flags);
    }
    std::fflush(stdout);
    mxlReleaseFlowReader(instance, reader);
    mxlDestroyInstance(instance);
    return 0;
}

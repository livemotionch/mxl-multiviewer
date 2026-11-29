// mxl-mv-grab <domain dir> <flow id> <grain index> <out file>: waits (up to 5 s) for that grain, writes its payload.
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
int main(int argc, char** argv)
{
    if (argc < 5) { std::fprintf(stderr, "usage: mxl-mv-grab domain flow index out\n"); return 2; }
    auto inst = mxlCreateInstance(argv[1], nullptr);
    if (!inst) { std::fprintf(stderr, "no instance\n"); return 1; }
    mxlFlowReader r = nullptr;
    if (mxlCreateFlowReader(inst, argv[2], nullptr, &r) != MXL_STATUS_OK) { std::fprintf(stderr, "no flow\n"); return 1; }
    std::uint64_t const index = std::strtoull(argv[3], nullptr, 10);
    mxlGrainInfo g{};
    std::uint8_t* p = nullptr;
    auto const st = mxlFlowReaderGetGrain(r, index, 5'000'000'000ull, &g, &p);
    if (st != MXL_STATUS_OK || !p) { std::fprintf(stderr, "grain %llu: status %d\n", (unsigned long long)index, (int)st); return 1; }
    if (g.index != index) { std::fprintf(stderr, "slot holds %llu\n", (unsigned long long)g.index); return 1; }
    FILE* f = std::fopen(argv[4], "wb");
    std::fwrite(p, 1, g.grainSize, f);
    std::fclose(f);
    std::printf("%llu %u\n", (unsigned long long)g.index, g.grainSize);
    mxlReleaseFlowReader(inst, r);
    mxlDestroyInstance(inst);
}

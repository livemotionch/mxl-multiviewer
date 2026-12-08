#pragma once

// Livemotion 1.5.1-lm.3 (MV_GPU_FLOWS): GPU copies of MXL flows (libmxl-gpu,
// https://github.com/livemotionch/mxl-gpu). An input whose flow has a GPU copy on this
// process's GPU takes its frames from there (a device-to-device copy) instead of uploading the
// host grain; each head publishes its video as a GPU copy next to the host flow. Built without
// libmxl-gpu (MV_WITH_MXL_GPU) every call here reports "not available" and nothing changes.

#include "media/cuda_compose.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace mv
{
// True when this binary was built with libmxl-gpu and the CUDA backend.
bool gpuFlowsCompiled();

// One input's reader of its flow's GPU copy. While it exists it holds the copy's demand, so
// mxl-gpu-agent fills the copy (or the flow's own writer does). Used by one reader thread.
class GpuFlowInput
{
public:
    GpuFlowInput();
    ~GpuFlowInput();
    GpuFlowInput(GpuFlowInput const&) = delete;
    GpuFlowInput& operator=(GpuFlowInput const&) = delete;

    // Ask for the GPU copy of `flowId` in the domain directory `domain` (no-op while it is
    // already the one asked for). False when GPU copies are not available here.
    bool want(std::string const& domain, std::string const& flowId);
    // Drop the demand and the imported memory.
    void drop();
    [[nodiscard]] bool wanted() const;

    enum class Result
    {
        Copied,     // `out` holds the grain, copied on the device and checked afterwards
        NotReady,   // no filler, no memory yet, or the filler's heartbeat is stale
        TooLate,    // the slot already holds a newer grain, or was reused while it was copied
        Timeout,    // the grain was not in the copy within the wait
        Stale,      // a new filler took over: imported again for the next grain
        Mismatch,   // the copy's grain size differs from the host grain's
        Failed      // a CUDA or system call failed
    };

    // Grain `index` of the copy into a device frame: waits up to `timeoutNs` for it (only while the
    // copy already holds the grain before it: a filler that stopped costs one wait), copies the
    // fill (and the key at `keyOffset` bytes when keyRowBytes > 0) into a frame of the pool and
    // checks that the slot still held the grain once the copy completed. On anything but Copied
    // the caller reads the host grain exactly as without GPU copies.
    Result frame(std::uint64_t index, std::uint64_t grainSize, int rowBytes, std::uint64_t keyOffset, int keyRowBytes, int width, int height,
        std::uint64_t timeoutNs, std::shared_ptr<CudaFrame const>& out);

    // "off" (not asked for), "reading" (the last grain came from the copy) or "waiting" (asked
    // for, the last grain did not).
    [[nodiscard]] char const* state() const;
    // Imports so far (a new filler, the first memory).
    [[nodiscard]] std::uint64_t imports() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// One head's GPU copy of its video flow, written natively (the head composes on the GPU): agents
// keep out of it. Used by one head thread.
class GpuFlowOutput
{
public:
    GpuFlowOutput();
    ~GpuFlowOutput();
    GpuFlowOutput(GpuFlowOutput const&) = delete;
    GpuFlowOutput& operator=(GpuFlowOutput const&) = delete;

    // Become the writer of the GPU copy of `flowId` in `domain` with `slots` slots of
    // `grainSize` bytes, waiting up to `lockTimeoutNs` for an agent that fills it to let go. False
    // when not available or it failed (`error`; logged by the caller).
    bool open(std::string const& domain, std::string const& flowId, std::uint64_t grainSize, std::uint32_t slots, std::uint64_t lockTimeoutNs,
        std::string& error);
    void close();
    [[nodiscard]] bool isOpen() const;
    [[nodiscard]] std::uint64_t grainSize() const;

    // Marks the slot of `index` as being written; its device address, or nullptr.
    std::uint8_t* begin(std::uint64_t index);
    // Publishes `index` (only after the GPU work writing it has completed).
    bool commit(std::uint64_t index);
    // Whether a reader holds the copy's demand.
    [[nodiscard]] bool hasReaders() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace mv

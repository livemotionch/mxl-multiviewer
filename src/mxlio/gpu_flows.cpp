#include "mxlio/gpu_flows.hpp"

#if defined(MV_WITH_MXL_GPU) && defined(MV_WITH_CUDA)
#include <mxl-gpu/gpu.h>

#include <unistd.h>

#include <chrono>
#include <cstring>
#include <future>
#endif

namespace mv
{
#if defined(MV_WITH_MXL_GPU) && defined(MV_WITH_CUDA)

bool gpuFlowsCompiled()
{
    return true;
}

namespace
{
// The UUID and the driver ordinal of this process's GPU (device 0 of the CUDA runtime), with its
// primary context made current on the calling thread.
bool deviceOf(std::uint8_t uuid[16], int& ordinal)
{
    if (!cudaDeviceUuid(uuid))
    {
        return false;
    }
    return mxlGpuCudaOrdinal(uuid, &ordinal) == MXL_GPU_OK;
}
} // namespace

struct GpuFlowInput::Impl
{
    std::string domain;
    std::string flowId;
    mxlGpuReader reader = nullptr;
    std::uint8_t uuid[16]{};
    int ordinal = 0;
    // The imported memory of `generation`.
    mxlGpuCudaMemory imported = nullptr;
    std::uint64_t base = 0;
    std::uint64_t generation = 0;
    std::uint64_t grainSize = 0;
    bool attached = false;
    // The last grain came from the copy (state "reading"; else "waiting").
    bool copied = false;
    std::uint64_t imports = 0;
    // An import running on its own thread (it maps the allocation: 20-40 ms were seen, more than a
    // grain's budget on the reader thread).
    struct Import
    {
        mxlGpuCudaMemory memory = nullptr;
        std::uint64_t base = 0;
        std::uint64_t generation = 0;
        std::uint64_t grainSize = 0;
    };
    std::future<Import> pending;

    void dropPending()
    {
        if (pending.valid())
        {
            auto const done = pending.get();
            if (done.memory != nullptr)
            {
                mxlGpuCudaFree(done.memory);
            }
        }
    }

    void detach()
    {
        // Every copy from the memory has completed (cudaCopyFrame waits for it).
        if (imported != nullptr)
        {
            mxlGpuCudaFree(imported);
            imported = nullptr;
        }
        attached = false;
        base = 0;
    }

    void release()
    {
        dropPending();
        detach();
        if (reader != nullptr)
        {
            mxlGpuReleaseReader(reader);
            reader = nullptr;
        }
        domain.clear();
        flowId.clear();
        copied = false;
    }

    // Never waits: GetMemory only hands out what the library's own thread fetched, and the import
    // runs on a thread of its own; the grains until it is done are read from the host.
    bool attach()
    {
        if (attached)
        {
            return true;
        }
        if (pending.valid())
        {
            if (pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            {
                return false;
            }
            auto const done = pending.get();
            if (done.memory == nullptr)
            {
                return false;
            }
            detach();
            imported = done.memory;
            base = done.base;
            generation = done.generation;
            grainSize = done.grainSize;
            attached = true;
            ++imports;
            return true;
        }
        mxlGpuMemory memory{};
        if (mxlGpuReaderGetMemory(reader, &memory) != MXL_GPU_OK)
        {
            return false;
        }
        // libmxl-gpu makes the device's primary context (the CUDA runtime's) current on the new thread.
        pending = std::async(std::launch::async, [device = ordinal, memory]() mutable {
            Import done;
            std::uint64_t pointer = 0;
            if (mxlGpuCudaImport(device, &memory, &pointer, &done.memory) != MXL_GPU_OK) // consumes memory.fd
            {
                done.memory = nullptr;
                return done;
            }
            done.base = pointer;
            done.generation = memory.generation;
            done.grainSize = memory.grainSize;
            return done;
        });
        return false;
    }
};

GpuFlowInput::GpuFlowInput()
    : impl_(std::make_unique<Impl>())
{
}

GpuFlowInput::~GpuFlowInput()
{
    impl_->release();
}

bool GpuFlowInput::want(std::string const& domain, std::string const& flowId)
{
    auto& d = *impl_;
    if (d.reader != nullptr && d.domain == domain && d.flowId == flowId)
    {
        return true;
    }
    d.release();
    if (!deviceOf(d.uuid, d.ordinal))
    {
        return false;
    }
    if (mxlGpuCreateReader(domain.c_str(), flowId.c_str(), d.uuid, nullptr, &d.reader) != MXL_GPU_OK)
    {
        d.reader = nullptr;
        return false;
    }
    d.domain = domain;
    d.flowId = flowId;
    return true;
}

void GpuFlowInput::drop()
{
    impl_->release();
}

bool GpuFlowInput::wanted() const
{
    return impl_->reader != nullptr;
}

GpuFlowInput::Result GpuFlowInput::frame(std::uint64_t index, std::uint64_t grainSize, int rowBytes, std::uint64_t keyOffset, int keyRowBytes, int width,
    int height, std::uint64_t timeoutNs, std::shared_ptr<CudaFrame const>& out)
{
    auto& d = *impl_;
    out.reset();
    d.copied = false;
    if (d.reader == nullptr || !d.attach())
    {
        return Result::NotReady;
    }
    if (d.grainSize != grainSize)
    {
        return Result::Mismatch;
    }
    // Wait only while the filler keeps up: the copy holds the grain before this one. A filler that
    // died or froze still looks alive until its heartbeat is stale (100 ms); without this every
    // grain of that time would wait the whole timeout before the host upload.
    std::uint64_t head = UINT64_MAX;
    if (timeoutNs > 0 && (mxlGpuReaderGetHead(d.reader, &head) != MXL_GPU_OK || head == UINT64_MAX || head + 1 < index))
    {
        timeoutNs = 0;
    }
    std::uint64_t offset = 0;
    auto status = mxlGpuReaderWaitGrain(d.reader, d.generation, index, timeoutNs, &offset, nullptr);
    if (status == MXL_GPU_OK)
    {
        auto const* slot = reinterpret_cast<std::uint8_t const*>(static_cast<std::uintptr_t>(d.base + offset));
        auto frame = cudaCopyFrame(slot, rowBytes, keyRowBytes > 0 ? slot + keyOffset : nullptr, keyRowBytes, width, height);
        if (frame == nullptr)
        {
            return Result::Failed;
        }
        // The copy has completed: what it read is the grain only if the slot still holds it.
        status = mxlGpuReaderCheckGrain(d.reader, d.generation, index);
        if (status == MXL_GPU_OK)
        {
            out = std::move(frame);
            d.copied = true;
            return Result::Copied;
        }
    }
    switch (status)
    {
    case MXL_GPU_ERR_STALE:
        // A new filler: import its memory before the next grain.
        d.detach();
        return Result::Stale;
    case MXL_GPU_ERR_NOT_READY:
        return Result::NotReady;
    case MXL_GPU_ERR_TOO_LATE:
        return Result::TooLate;
    case MXL_GPU_ERR_TIMEOUT:
        return Result::Timeout;
    default:
        return Result::Failed;
    }
}

char const* GpuFlowInput::state() const
{
    if (impl_->reader == nullptr)
    {
        return "off";
    }
    return impl_->attached && impl_->copied ? "reading" : "waiting";
}

std::uint64_t GpuFlowInput::imports() const
{
    return impl_->imports;
}

struct GpuFlowOutput::Impl
{
    mxlGpuWriter writer = nullptr;
    mxlGpuCudaMemory memory = nullptr;
    std::uint64_t base = 0;
    std::uint64_t grainSize = 0;

    void release()
    {
        if (writer != nullptr)
        {
            mxlGpuReleaseWriter(writer);
            writer = nullptr;
        }
        // Readers that imported the allocation keep it alive; nothing of ours is pending (compose
        // synchronises before a slot is committed).
        if (memory != nullptr)
        {
            mxlGpuCudaFree(memory);
            memory = nullptr;
        }
        base = 0;
        grainSize = 0;
    }
};

GpuFlowOutput::GpuFlowOutput()
    : impl_(std::make_unique<Impl>())
{
}

GpuFlowOutput::~GpuFlowOutput()
{
    impl_->release();
}

bool GpuFlowOutput::open(std::string const& domain, std::string const& flowId, std::uint64_t grainSize, std::uint32_t slots, std::uint64_t lockTimeoutNs,
    std::string& error)
{
    auto& d = *impl_;
    d.release();
    std::uint8_t uuid[16]{};
    int ordinal = 0;
    if (!deviceOf(uuid, ordinal))
    {
        error = "no_device";
        return false;
    }
    mxlGpuWriterConfig config{};
    std::uint64_t pointer = 0;
    auto status = mxlGpuCudaAllocate(ordinal, grainSize, slots, &config, &pointer, &d.memory);
    if (status != MXL_GPU_OK)
    {
        d.memory = nullptr;
        error = std::string("allocate: ") + mxlGpuStatusName(status);
        return false;
    }
    config.flags = MXL_GPU_WRITER_NATIVE;
    // An agent that fills this copy for host readers lets go within its poll interval.
    status = mxlGpuCreateWriter(domain.c_str(), flowId.c_str(), &config, lockTimeoutNs, &d.writer);
    ::close(config.fd);
    if (status != MXL_GPU_OK)
    {
        d.writer = nullptr;
        d.release();
        error = std::string("writer: ") + mxlGpuStatusName(status);
        return false;
    }
    d.base = pointer;
    d.grainSize = grainSize;
    return true;
}

void GpuFlowOutput::close()
{
    impl_->release();
}

bool GpuFlowOutput::isOpen() const
{
    return impl_->writer != nullptr;
}

std::uint64_t GpuFlowOutput::grainSize() const
{
    return impl_->grainSize;
}

std::uint8_t* GpuFlowOutput::begin(std::uint64_t index)
{
    std::uint64_t offset = 0;
    if (impl_->writer == nullptr || mxlGpuWriterBeginGrain(impl_->writer, index, &offset) != MXL_GPU_OK)
    {
        return nullptr;
    }
    return reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(impl_->base + offset));
}

bool GpuFlowOutput::commit(std::uint64_t index)
{
    return impl_->writer != nullptr && mxlGpuWriterCommitGrain(impl_->writer, index) == MXL_GPU_OK;
}

bool GpuFlowOutput::hasReaders() const
{
    bool readers = false;
    return impl_->writer != nullptr && mxlGpuWriterHasReaders(impl_->writer, &readers) == MXL_GPU_OK && readers;
}

#else // without libmxl-gpu or CUDA: GPU copies are never available.

bool gpuFlowsCompiled()
{
    return false;
}

struct GpuFlowInput::Impl
{
};

GpuFlowInput::GpuFlowInput() = default;
GpuFlowInput::~GpuFlowInput() = default;

bool GpuFlowInput::want(std::string const&, std::string const&)
{
    return false;
}

void GpuFlowInput::drop()
{
}

bool GpuFlowInput::wanted() const
{
    return false;
}

GpuFlowInput::Result GpuFlowInput::frame(std::uint64_t, std::uint64_t, int, std::uint64_t, int, int, int, std::uint64_t, std::shared_ptr<CudaFrame const>& out)
{
    out.reset();
    return Result::NotReady;
}

char const* GpuFlowInput::state() const
{
    return "off";
}

std::uint64_t GpuFlowInput::imports() const
{
    return 0;
}

struct GpuFlowOutput::Impl
{
};

GpuFlowOutput::GpuFlowOutput() = default;
GpuFlowOutput::~GpuFlowOutput() = default;

bool GpuFlowOutput::open(std::string const&, std::string const&, std::uint64_t, std::uint32_t, std::uint64_t, std::string& error)
{
    error = "not_compiled";
    return false;
}

void GpuFlowOutput::close()
{
}

bool GpuFlowOutput::isOpen() const
{
    return false;
}

std::uint64_t GpuFlowOutput::grainSize() const
{
    return 0;
}

std::uint8_t* GpuFlowOutput::begin(std::uint64_t)
{
    return nullptr;
}

bool GpuFlowOutput::commit(std::uint64_t)
{
    return false;
}

bool GpuFlowOutput::hasReaders() const
{
    return false;
}
#endif
} // namespace mv

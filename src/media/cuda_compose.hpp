#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace mv
{
// One source grain on the device, packed as in MXL. The input thread uploads each
// grain once; every output head composes from the same frame.
struct CudaFrame;

// One head's overlay (straight RGBA) on the device, uploaded by its overlay thread.
struct CudaOverlay;

struct CudaTileView
{
    int dstX = 0;
    int dstY = 0;
    int dstW = 0;
    int dstH = 0;
    float srcX = 0;
    float srcY = 0;
    float srcW = 0;
    float srcH = 0;
    int srcWidth = 0;
    int srcHeight = 0;
    std::uint16_t const* y = nullptr;
    std::uint16_t const* cb = nullptr;
    std::uint16_t const* cr = nullptr;
    std::uint16_t const* a = nullptr;
    // Device-resident source; when set, y/cb/cr/a are not used.
    CudaFrame const* frame = nullptr;
    // Bob (scale.hpp): -1 off, 0 the top field's lines (even), 1 the bottom field's (odd).
    int bobField = -1;
    bool solid = false;
};

struct CudaRect
{
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

// GPU time per compose stage in milliseconds, from CUDA events.
struct CudaComposeTiming
{
    float background = 0;
    float tiles = 0;
    float overlay = 0;
    float pack = 0;
    float download = 0;
    // Livemotion 1.5.1-lm.3: the device copy of the packed frame into the head's GPU copy slot.
    float publish = 0;
};

struct CudaComposeDesc
{
    int width = 0;
    int height = 0;
    // The canvas colour where no tile is (the layout background).
    std::uint16_t bgY = 64;
    std::uint16_t bgCb = 512;
    std::uint16_t bgCr = 512;
    // Solid tiles (no picture, letterbox areas): limited-range black.
    std::uint16_t solidY = 64;
    std::uint16_t solidCb = 512;
    std::uint16_t solidCr = 512;
    std::uint16_t const* backgroundY = nullptr;
    std::uint16_t const* backgroundCb = nullptr;
    std::uint16_t const* backgroundCr = nullptr;
    int backgroundWidth = 0;
    int backgroundHeight = 0;
    // Bump when the background or the RGBA overlay changes; the device keeps its copy
    // until then. 0 uploads every frame.
    std::uint64_t backgroundVersion = 0;
    CudaTileView const* tiles = nullptr;
    int tileCount = 0;
    // The overlay already on the device (preferred), else the host copy, uploaded here
    // when rgbaVersion changes.
    CudaOverlay const* overlay = nullptr;
    std::uint8_t const* rgba = nullptr;
    int rgbaStride = 0;
    std::uint64_t rgbaVersion = 0;
    std::uint8_t* v210Out = nullptr;
    int v210RowBytes = 0;
    // v210Out is an MXL grain of the calling thread's writer: it is page-locked on first
    // use and written by DMA (release with cudaReleaseHostMemory before the writer).
    bool v210OutIsGrain = false;
    // Livemotion 1.5.1-lm.3 (MV_GPU_FLOWS): a slot of the head's GPU copy (device memory of at
    // least v210RowBytes × height bytes). When set, the packed frame is also copied there on the
    // device; when compose returns Ok that copy has completed, so the slot can be committed.
    std::uint8_t* deviceOut = nullptr;
    // Filled when set and compose succeeds.
    CudaComposeTiming* timing = nullptr;
};

enum class CudaComposeStatus
{
    Ok,
    Unavailable,
    Failed
};

// True when this binary was compiled with nvcc.
bool cudaSupportCompiled();

int cudaDeviceCount();
bool cudaRuntimeAvailable();
void cudaDeviceMemory(std::uint64_t* freeBytes, std::uint64_t* totalBytes);

// Upload one packed grain (v210 fill, optional packed 10-bit key) on the calling
// thread's own stream. Returns once the copy is queued; compose waits for it on the
// GPU and reads the packed samples in place. The MXL grain memory is page-locked on
// first use, so the copy is a direct DMA without a CPU copy. nullptr when CUDA is not
// usable or the grain is not standard v210 row layout.
std::shared_ptr<CudaFrame const> cudaUploadFrame(std::uint8_t const* v210, int v210RowBytes, std::uint8_t const* alpha10, int alphaRowBytes, int width,
    int height);

// Interlaced input (1.4.4): one frame woven on the device from two field grains of height / 2
// lines each (MXL stores an interlaced flow as fields). `top` gives the even lines, `bottom` the
// odd ones; alpha10 is the field's key plane or nullptr. Like cudaUploadFrame, the grains are
// locked on first use and copied by DMA, as strided copies into every second device line.
struct CudaField
{
    std::uint8_t const* v210 = nullptr;
    std::uint8_t const* alpha10 = nullptr;
};
std::shared_ptr<CudaFrame const> cudaUploadFields(CudaField const& top, CudaField const& bottom, int v210RowBytes, int alphaRowBytes, int width, int height);

// Black and freeze alarm numbers of an uploaded grain, computed on the device (1.4.2): the same
// values as v210LumaSum (sum, count) and lumaHash (hash) on the CPU, bit for bit.
struct CudaAlarmScan
{
    std::uint64_t sum = 0;
    int count = 0;
    std::uint64_t hash = 0;
    std::uint64_t tag = 0; // what the caller passed to cudaAlarmScan (the grain index)
};

// Queues the scan of `frame` (just uploaded by this thread) on the thread's upload stream.
// False when it was not queued (no CUDA, or two scans still wait for cudaAlarmTake).
bool cudaAlarmScan(CudaFrame const& frame, int sumStep, std::uint64_t tag);

// The oldest finished scan of this thread, without waiting; false when none is ready yet.
// Each scan is returned once, in grain order.
bool cudaAlarmTake(CudaAlarmScan& out);

// The device copy of a new overlay version, made on the calling thread's stream so
// compose never waits for overlay copies: `previous` (the device copy of the version
// before) is copied on the device and only `changes` are uploaded; without `previous`
// the whole overlay is uploaded. nullptr when CUDA is not usable.
std::shared_ptr<CudaOverlay const> cudaUploadOverlay(std::shared_ptr<CudaOverlay const> const& previous, std::uint8_t const* rgba, int width, int height,
    CudaRect const* changes, int changeCount);

// Livemotion 1.5.1-lm.3 (MV_GPU_FLOWS): a grain that is already on this GPU (a slot of a flow's
// GPU copy, same byte layout as the MXL payload) copied on the device into a frame of the pool,
// on the calling thread's upload stream. Returns once the copy has completed (the caller then
// checks that the slot still held the grain), so the slot is never read after this returns.
// nullptr when CUDA is not usable or the copy failed.
std::shared_ptr<CudaFrame const> cudaCopyFrame(std::uint8_t const* v210Device, int v210RowBytes, std::uint8_t const* alpha10Device, int alphaRowBytes, int width,
    int height);

// The UUID of this process's device (device 0) and makes its primary context current on the
// calling thread, for libmxl-gpu's CUDA helpers. False without CUDA.
bool cudaDeviceUuid(std::uint8_t uuid[16]);

// Unlock the MXL grain memory the calling thread passed to the functions here. Call it
// before releasing that MXL reader or writer.
void cudaReleaseHostMemory();

// Scale, composite, blend, and pack on the device. `v210Out` receives one packed frame.
CudaComposeStatus cudaComposeFrame(CudaComposeDesc const& desc);

// WebRTC preview (§8.4): the frame the calling thread composed last, scaled on the device to
// width × height NV12 (nv12scale.hpp) and copied into `nv12` (host: the luma rows, then the
// interleaved CbCr rows). `gpuMs` gets the kernel and copy time. False when this thread has not
// composed a frame or CUDA failed.
bool cudaPreviewTile(int width, int height, std::uint8_t* nv12, float* gpuMs);

// The CUDA context of this process's device (the runtime's primary context) and a non-blocking
// stream in it, as CUcontext and CUstream, for the H.264 encoder: NVENC then works in the same
// context as the compositor. False without CUDA.
bool cudaPreviewContext(void** context, void** stream);
} // namespace mv

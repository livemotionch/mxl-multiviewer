#include "mxlio/engine.hpp"

#include "control/tsl.hpp"
#include "media/alarm.hpp"
#include "media/audioring.hpp"
#include "domain/scan.hpp"
#include "layout/geometry.hpp"
#include "media/cuda_compose.hpp"
#include "media/feed.hpp"
#include "mxlio/gpu_flows.hpp"
#include "media/flowtext.hpp"
#include "media/interlace.hpp"
#include "media/compose.hpp"
#include "media/jpeg.hpp"
#include "media/overlay.hpp"
#include "media/ppm.hpp"
#include "media/preview.hpp"
#include "media/scale.hpp"
#include "media/timebase.hpp"
#include "nmos/ids.hpp"
#include "util/httpclient.hpp"
#include "util/jsonutil.hpp"
#include "util/logging.hpp"
#include "util/taskpool.hpp"
#include "version.hpp"

#include <mxl_handover/mxl_handover.hpp>

#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <pthread.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace mv
{
namespace
{
// How long an input waits for its next grain before it republishes its state.
constexpr std::uint64_t kGrainWaitNs = 50'000'000;
// MV_GPU_FLOWS: how long an input waits for a grain it has read from the host flow to be in the
// flow's GPU copy: half a grain, 4-10 ms. The agent uploads a grain as the writer commits it (about
// 0.2-0.8 ms at 1080p), but writers on the same clock commit together and the agent's uploads of
// them queue (7 × 1080p50: up to about 6 ms on a PCIe 4.0 x8 card). A head shows a grain at the
// earliest MV_INPUT_OFFSET_GRAINS later, so the wait never delays the picture.
constexpr std::uint64_t kGpuCopyWaitMinNs = 4'000'000;
constexpr std::uint64_t kGpuCopyWaitMaxNs = 10'000'000;
// MV_GPU_FLOWS: slots of a head's GPU copy, and how long a head waits before it tries again to
// become the writer of its copy after that failed.
constexpr std::uint32_t kGpuCopySlots = 8;
constexpr std::uint64_t kGpuCopyRetryNs = 30'000'000'000;
// Handover: a head that takes over a flow asks for its GPU copy without waiting for the one that
// handed over to let go of it (the head would be late), again every 100 ms until it has it.
constexpr std::uint64_t kGpuCopyTakeOverRetryNs = 100'000'000;
// Handover: a standby is ready once every head drew this many frames with the state, its
// overlay drawn, at the earliest this long after the state came (its readers follow new routes),
// and its pictures loaded (or this long: a URL that doesn't answer gets NO IMAGE as on the other).
constexpr int kWarmFrames = 10;
constexpr std::int64_t kWarmMinMs = 500;
constexpr std::int64_t kWarmImagesMaxMs = 8000;

char const* gpuCopyReason(GpuFlowInput::Result result)
{
    switch (result)
    {
    case GpuFlowInput::Result::Copied:
        return "copied";
    case GpuFlowInput::Result::NotReady:
        return "not_ready";
    case GpuFlowInput::Result::TooLate:
        return "too_late";
    case GpuFlowInput::Result::Timeout:
        return "timeout";
    case GpuFlowInput::Result::Stale:
        return "stale";
    case GpuFlowInput::Result::Mismatch:
        return "mismatch";
    case GpuFlowInput::Result::Failed:
        break;
    }
    return "failed";
}

struct Route
{
    bool enable = false;
    std::string domainId;
    std::string flowId;
    std::string senderId;
};

// An MXL instance and a flow reader, shared by the reader thread and the grains it keeps in
// place: a ring stays mapped until no head draws from it any more (releases take the
// instance's lock, so the last holder may be a head thread).
struct InstanceHold
{
    mxlInstance instance = nullptr;
    ~InstanceHold()
    {
        if (instance != nullptr)
        {
            mxlDestroyInstance(instance);
        }
    }
};

struct ReaderHold
{
    std::shared_ptr<InstanceHold> owner;
    mxlFlowReader reader = nullptr;
    ~ReaderHold()
    {
        if (reader != nullptr && owner != nullptr && owner->instance != nullptr)
        {
            mxlReleaseFlowReader(owner->instance, reader);
        }
    }
};

struct SavedGrain
{
    // CUDA backend: `gpu` (uploaded and unpacked on the device), `frame` only when the
    // upload failed. CPU backend: `v210`, a copy of the packed grain the compositor scales
    // from directly; `frame` for inputs with a key.
    std::shared_ptr<Frame422> frame;
    std::shared_ptr<CudaFrame const> gpu;
    std::shared_ptr<std::vector<std::uint8_t> const> v210;
    // CPU backend: the packed frame the compositor reads, v210's copy or (in place) the grain
    // in the writer's ring, kept mapped by `ring`. A ring grain is valid until the writer laps
    // it: the composer takes it only while it is younger than ringGrains − 4 grains.
    std::uint8_t const* packed = nullptr;
    std::shared_ptr<ReaderHold const> ring;
    std::uint32_t ringGrains = 0;
    int rowBytes = 0;
    std::uint64_t index = 0;
    std::uint64_t origin = 0;
    int width = 0;
    int height = 0;
    // The flow definition's grain_rate (an interlaced flow: the frame rate) for the format label.
    int rateNum = 0;
    int rateDen = 1;
    // One MXL grain: a frame, or a field of an interlaced flow (1.4.4).
    std::uint64_t grainNs = 20'000'000;
    bool interlaced = false;
    // Interlaced: the newest field's lines, which the composer bobs (a woven frame keeps both).
    Bob bob = Bob::Off;
    bool alpha = false;
    std::string mediaType;
};

// One input's video leg, published by its reader thread.
struct Snap
{
    std::vector<SavedGrain> grains;
    std::string videoState = "not_routed";
    std::string videoReason;
    std::string senderId;
    // The MXL flow label of the routed flow.
    std::string label;
    std::uint64_t grainsRead = 0;
    std::uint64_t resyncs = 0;
    // MV_GPU_FLOWS (CUDA backend): the GPU copy's state and where the device frames came from.
    std::string gpuCopy = "off";
    std::uint64_t gpuCopyFrames = 0;
    std::uint64_t hostFrames = 0;
    bool alarmNoSignal = false;
    bool alarmBlack = false;
    bool alarmFreeze = false;
    bool alarmFormat = false;
    std::array<std::int64_t, kAlarmCount> alarmSince{};
};

// One input's audio leg, published by its audio thread.
struct AudioSnap
{
    std::string state = "not_routed";
    std::string reason;
    int channels = 0;
    std::array<double, 16> ppm = silentMeters();
    std::array<double, 16> hold = silentMeters();
    std::array<double, 16> rms = silentMeters();
    std::array<bool, 16> clip{};
    bool alarmSilence = false;
    bool alarmClip = false;
    std::array<std::int64_t, kAlarmCount> alarmSince{};
    // Browser-overlay feed: the 48 kHz sample index after the newest metered sample.
    std::uint64_t headIndex = 0;
};

std::int64_t wallClockMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

struct FlowMeta
{
    int width = 0;
    int height = 0;
    int rateNum = 25;
    int rateDen = 1;
    int channels = 0;
    bool interlaced = false;
    bool bottomFieldFirst = false;
    bool alpha = false;
    std::string mediaType;
    std::string label;
};

FlowMeta parseFlow(std::string const& body)
{
    FlowMeta meta;
    std::string error;
    auto const root = json::parse(body, error);
    if (!error.empty() || !root.is<picojson::object>())
    {
        return meta;
    }
    auto const& obj = root.get<picojson::object>();
    auto num = [&](char const* key, double fallback) {
        auto const it = obj.find(key);
        if (it == obj.end() || !it->second.is<double>())
        {
            return fallback;
        }
        return it->second.get<double>();
    };
    meta.width = static_cast<int>(num("frame_width", 0));
    meta.height = static_cast<int>(num("frame_height", 0));
    meta.channels = static_cast<int>(num("channel_count", 0));
    meta.mediaType = json::fieldString(root, "media_type").value_or("");
    meta.label = json::fieldString(root, "label").value_or("");
    meta.alpha = meta.mediaType == "video/v210a";
    auto const interlace = json::fieldString(root, "interlace_mode").value_or("");
    meta.interlaced = interlace.find("interlaced") == 0;
    meta.bottomFieldFirst = interlace == "interlaced_bff";
    if (obj.count("grain_rate") != 0 && obj.at("grain_rate").is<picojson::object>())
    {
        auto const& rate = obj.at("grain_rate").get<picojson::object>();
        if (rate.count("numerator") != 0 && rate.at("numerator").is<double>())
        {
            meta.rateNum = static_cast<int>(rate.at("numerator").get<double>());
        }
        if (rate.count("denominator") != 0 && rate.at("denominator").is<double>())
        {
            meta.rateDen = std::max(1, static_cast<int>(rate.at("denominator").get<double>()));
        }
    }
    return meta;
}

std::string readFlowDef(mxlInstance instance, std::string const& flowId)
{
    std::size_t size = 0;
    mxlGetFlowDef(instance, flowId.c_str(), nullptr, &size);
    if (size == 0)
    {
        size = 8192;
    }
    std::string buffer(size, '\0');
    if (mxlGetFlowDef(instance, flowId.c_str(), buffer.data(), &size) != MXL_STATUS_OK)
    {
        return {};
    }
    buffer.resize(std::strlen(buffer.c_str()));
    return buffer;
}

bool allowedRate(int num, int den)
{
    double const hz = static_cast<double>(num) / std::max(1, den);
    return hz >= 23.0 && hz <= 60.5;
}

Rgba tallyRgba(int tally)
{
    switch (tally)
    {
    case 1:
        return {220, 32, 32, 255};
    case 2:
        return {32, 180, 64, 255};
    case 3:
        return {220, 160, 32, 255};
    default:
        return {255, 255, 255, 255};
    }
}
} // namespace

struct Engine::Impl
{
    Config config;
    RuntimeModel& runtime;
    LayoutBookStore& layouts;
    Metrics& metrics;
    ImageStore& images;
    std::atomic<bool> run{false};
    std::string domainId;
    std::mutex routeMu;
    std::vector<Route> videoRoutes;
    std::vector<Route> audioRoutes;
    std::vector<std::shared_ptr<Snap>> snaps;
    std::vector<std::shared_ptr<AudioSnap>> audioSnaps;
    std::mutex snapMu;
    // Per input: recent audio samples for audio-follow (appended by audioMain, copied by headMain).
    std::vector<std::shared_ptr<AudioRing>> rings;
    struct SenderLabel
    {
        std::string key;
        std::string label;
    };
    // Per input: the registry label of the routed sender (labelMain).
    std::vector<SenderLabel> senderLabels;
    std::mutex labelMu;
    std::vector<std::thread> threads;
    std::function<void(int, std::string const&, std::string const&, VideoFormat const&)> onFlow;
    int tslUdp = -1;
    int tslListen = -1;
    bool loadingRoutes = false;
    Frame422 background;
    // Input threads read it per grain; a head turns it off when CUDA keeps failing.
    std::atomic<bool> useCuda{false};
    // MV_GPU_FLOWS=auto on the CUDA backend with libmxl-gpu built in (set by start()). Inputs and
    // heads use GPU copies only while useCuda is also still set.
    bool gpuFlows = false;
    // Per head, the overlay thread's latest finished drawing (straight RGBA).
    struct OverlayFrame
    {
        std::vector<std::uint8_t> rgba;
        int width = 0;
        int height = 0;
        std::uint64_t version = 0;
        // CUDA backend: the same overlay on the device, uploaded by the overlay thread.
        std::shared_ptr<CudaOverlay const> device;
        // CPU backend: the same overlay in YCbCr, converted by the overlay thread so the
        // compose thread only blends it.
        std::shared_ptr<PreparedOverlay const> prepared;
    };
    std::vector<std::shared_ptr<OverlayFrame const>> overlays;
    std::mutex overlayMu;
    // Per head, the inputs its layout shows (bit n − 1 for input n), set by the head thread on
    // every frame. A CPU reader copies the pixels of an input only while a head shows it; the
    // alarms of the others are taken from the grain in place. All set until a head has run.
    std::unique_ptr<std::atomic<std::uint64_t>[]> shownInputs;

    // Per head, the inputs a tile keys (`key`, bit n − 1 for input n). A v210a input no tile keys is
    // read as v210 (the fill only, in place on the CPU backend). None until a head has run.
    std::unique_ptr<std::atomic<std::uint64_t>[]> keyedInputs;

    bool inputKeyed(int input) const
    {
        for (int head = 0; head < config.outputs; ++head)
        {
            if ((keyedInputs[static_cast<std::size_t>(head)].load(std::memory_order_relaxed) >> (input - 1)) & 1u)
            {
                return true;
            }
        }
        return false;
    }

    bool inputShown(int input) const
    {
        for (int head = 0; head < config.outputs; ++head)
        {
            if ((shownInputs[static_cast<std::size_t>(head)].load(std::memory_order_relaxed) >> (input - 1)) & 1u)
            {
                return true;
            }
        }
        return false;
    }
    // MV_PREVIEW_MODE=webrtc: the mosaic the heads draw into (§8.4); null in JPEG mode.
    PreviewMosaic* mosaic = nullptr;

    // ---- Head feed (§6.5) ----
    // Each committed output grain is handed to one feed thread with its index, layout and whether
    // the overlay was blended in; serialising never runs on a compose thread.
    struct FeedTick
    {
        int head = 1;
        std::uint64_t index = 0;
        std::uint64_t taiNs = 0;
        std::shared_ptr<Layout const> layout;
        std::string layoutName;
        VideoFormat format;
        bool burned = true;
    };
    std::mutex feedMu;
    std::condition_variable feedCv;
    std::deque<FeedTick> feedQueue;
    std::function<void(int, std::string const&, bool)> feedSink;
    // The newest layout and state message per head, sent to a client when it connects.
    mutable std::mutex feedWelcomeMu;
    std::map<int, std::string> feedLayoutMsg;
    std::map<int, std::string> feedStateMsg;

    // ---- Handover (Livemotion, src/app/handover.hpp) ----
    // Null: this process writes every grain.
    mxl_handover::Handover* handover = nullptr;
    // Per head: the grain it composes (its own rate), whether its video flow is open, the last
    // handover grain its written grains cover, warm frames since the state came, the warm-up an
    // overlay was last drawn in, whether pictures of its image tiles are still loading.
    struct HeadHandover
    {
        std::atomic<std::uint64_t> composing{0};
        // The rate `composing` counts in (numerator << 32 | denominator).
        std::atomic<std::uint64_t> composingRate{(50ull << 32) | 1ull};
        std::atomic<bool> writerOpen{false};
        std::atomic<std::uint64_t> doneThrough{0};
        std::atomic<int> warmFrames{0};
        std::atomic<std::uint64_t> overlayWarmUp{0};
        std::atomic<bool> imagesPending{false};
    };
    std::unique_ptr<HeadHandover[]> headHandover;
    // Bumped by every load (handoverWarmUp); 0 before the first.
    std::atomic<std::uint64_t> warmUp{0};
    std::atomic<std::int64_t> warmUpSinceMs{0};
    // The handover's grain rate (numerator << 32 | denominator): head 1's configured rate, or
    // the old process's from the snapshot. Not head 1's format now: a head's format changes at
    // run time, the index both processes split the grains by must not.
    std::atomic<std::uint64_t> handoverRatePacked{(50ull << 32) | 1ull};

    static mxlRational unpackRate(std::uint64_t packed)
    {
        mxlRational rate{};
        rate.numerator = static_cast<decltype(rate.numerator)>(packed >> 32);
        rate.denominator = static_cast<decltype(rate.denominator)>(packed & 0xffffffffull);
        return rate;
    }

    static std::uint64_t packRate(mxlRational const& rate)
    {
        return (static_cast<std::uint64_t>(rate.numerator) << 32) | (static_cast<std::uint64_t>(rate.denominator) & 0xffffffffull);
    }

    mxlRational handoverRate() const { return unpackRate(handoverRatePacked.load(std::memory_order_relaxed)); }

    void setHandoverRate(std::int64_t numerator, std::int64_t denominator)
    {
        if (numerator > 0 && denominator > 0)
        {
            handoverRatePacked.store((static_cast<std::uint64_t>(numerator) << 32) | (static_cast<std::uint64_t>(denominator) & 0xffffffffull),
                std::memory_order_relaxed);
        }
    }

    HeadHandover& headState(int head) { return headHandover[static_cast<std::size_t>(head - 1)]; }

    // Grain `index` of a head at `rate` as a grain of the handover's index (head 1's): the same on
    // both sides, so every grain of every head is written by exactly one of them.
    std::uint64_t handoverIndexOf(mxlRational const& rate, std::uint64_t index) const
    {
        auto const handoverRate = this->handoverRate();
        if (rate.numerator == handoverRate.numerator && rate.denominator == handoverRate.denominator)
        {
            return index;
        }
        return mxlTimestampToIndex(&handoverRate, mxlIndexToTimestamp(&rate, index));
    }

    // Whether this process writes grain `index` of a head at `rate`.
    bool writesGrain(mxlRational const& rate, std::uint64_t index) const
    {
        return handover == nullptr || handover->writes(handoverIndexOf(rate, index));
    }

    // The flows are this process's (not a standby's, not handed over): GPU copies, preview.
    bool ownsFlows() const
    {
        return handover == nullptr || (!handover->is_standby() && !handover->is_releasing());
    }

    // The overlay threads draw: for the heads written, or a warm standby.
    bool overlayWanted() const
    {
        return handover == nullptr || handover->owns_state() || handover->warms();
    }

    // A head wrote a grain whose time runs up to handover grain `through`: the handover's
    // last written grain is the lowest every head with an open flow has covered.
    void headWrote(int head, std::uint64_t through)
    {
        if (handover == nullptr)
        {
            return;
        }
        headState(head).doneThrough.store(through, std::memory_order_relaxed);
        std::uint64_t low = UINT64_MAX;
        for (int h = 1; h <= config.outputs; ++h)
        {
            auto const& state = headState(h);
            if (state.writerOpen.load(std::memory_order_relaxed))
            {
                low = std::min(low, state.doneThrough.load(std::memory_order_relaxed));
            }
        }
        if (low != UINT64_MAX && low != 0)
        {
            handover->wrote(low);
        }
    }

    // Ready to take over: every head's flow open; once loaded, every head warm and its overlay
    // drawn with the state.
    void updateHandoverReady()
    {
        if (handover == nullptr || !handover->is_standby())
        {
            return;
        }
        bool ready = true;
        auto const warm = warmUp.load();
        auto const since = steadyMs() - warmUpSinceMs.load();
        for (int h = 1; h <= config.outputs && ready; ++h)
        {
            auto const& state = headState(h);
            ready = state.writerOpen.load();
            if (ready && warm != 0)
            {
                bool const overlay = !runtime.headOverlayBurned(h) ||
                                     (state.overlayWarmUp.load() == warm && (!state.imagesPending.load() || since >= kWarmImagesMaxMs));
                ready = state.warmFrames.load() >= kWarmFrames && overlay && since >= kWarmMinMs;
            }
        }
        handover->set_ready(ready);
    }

    explicit Impl(Config cfg, RuntimeModel& runtimeIn, LayoutBookStore& layoutsIn, Metrics& metricsIn, ImageStore& imagesIn)
        : config(std::move(cfg))
        , runtime(runtimeIn)
        , layouts(layoutsIn)
        , metrics(metricsIn)
        , images(imagesIn)
    {
        videoRoutes.resize(static_cast<std::size_t>(config.maxInputs));
        shownInputs = std::make_unique<std::atomic<std::uint64_t>[]>(static_cast<std::size_t>(std::max(1, config.outputs)));
        keyedInputs = std::make_unique<std::atomic<std::uint64_t>[]>(static_cast<std::size_t>(std::max(1, config.outputs)));
        for (int head = 0; head < std::max(1, config.outputs); ++head)
        {
            shownInputs[static_cast<std::size_t>(head)].store(~0ull);
            keyedInputs[static_cast<std::size_t>(head)].store(0);
        }
        audioRoutes.resize(static_cast<std::size_t>(config.maxInputs));
        snaps.resize(static_cast<std::size_t>(config.maxInputs));
        for (auto& snap : snaps)
        {
            snap = std::make_shared<Snap>();
        }
        audioSnaps.resize(static_cast<std::size_t>(config.maxInputs));
        for (auto& sound : audioSnaps)
        {
            sound = std::make_shared<AudioSnap>();
        }
        rings.resize(static_cast<std::size_t>(config.maxInputs));
        for (auto& ring : rings)
        {
            ring = std::make_shared<AudioRing>();
        }
        senderLabels.resize(static_cast<std::size_t>(config.maxInputs));
        headHandover = std::make_unique<HeadHandover[]>(static_cast<std::size_t>(std::max(1, config.outputs)));
    }

    // Labels, tally, slates and alarms of the inputs a layout shows (§6.5 state).
    std::vector<FeedInput> feedInputs(Layout const* layout, VideoFormat const& format)
    {
        std::vector<FeedInput> out;
        if (layout == nullptr)
        {
            return out;
        }
        auto const inputs = runtime.inputs();
        auto const now = mxlGetTime();
        std::uint64_t const frameNs = 1000000000ull * static_cast<std::uint64_t>(std::max(1, format.rateDen)) / static_cast<std::uint64_t>(std::max(1, format.rateNum));
        std::uint64_t const staleNs = static_cast<std::uint64_t>(config.holdMs) * 1000000ull + frameNs * static_cast<std::uint64_t>(config.inputOffsetGrains);
        for (auto const& tile : layout->tiles)
        {
            if (tile.content != TileContent::Input || tile.input < 1 || tile.input > config.maxInputs ||
                std::any_of(out.begin(), out.end(), [&](FeedInput const& seen) { return seen.input == tile.input; }))
            {
                continue;
            }
            auto const& view = inputs[static_cast<std::size_t>(tile.input - 1)];
            auto const current = snap(tile.input);
            auto const sound = audioSnap(tile.input);
            FeedInput in;
            in.input = tile.input;
            std::string const inputName = "MV In " + std::to_string(tile.input);
            if (tile.umdSource == UmdSource::Manual)
            {
                in.text = tile.umdText;
            }
            else if (tile.umdSource == UmdSource::Tsl)
            {
                in.text = !view.tslText.empty() ? view.tslText : !tile.umdText.empty() ? tile.umdText : inputName;
            }
            else
            {
                auto const registered = senderLabel(tile.input);
                in.text = !registered.empty() ? registered : !tile.umdText.empty() ? tile.umdText : !current->label.empty() ? current->label : inputName;
            }
            auto const route = videoRoute(tile.input);
            bool const routed = route.enable && !route.flowId.empty() && !route.domainId.empty();
            bool const picture = !current->grains.empty() && now <= current->grains.back().origin + staleNs;
            if (!routed)
            {
                in.slate = "NOT ROUTED";
            }
            else if (!picture)
            {
                in.slate = current->videoState == "waiting" ? "WAITING" : current->videoState == "unsupported" ? "UNSUPPORTED" : "NO SIGNAL";
            }
            if (in.slate.empty() && !current->grains.empty())
            {
                auto const& grain = current->grains.back();
                in.format = formatLabel(grain.width, grain.height, grain.rateNum, grain.rateDen, grain.interlaced);
            }
            in.tally = view.tally;
            in.lh = view.tslLh;
            in.rh = view.tslRh;
            in.textTally = view.tslTextTally;
            in.tallyLink = view.tallyLink;
            in.audio = sound->state;
            in.channels = sound->channels;
            auto add = [&](bool on, char const* name) {
                if (on)
                {
                    in.alarms.emplace_back(name);
                }
            };
            add(current->alarmNoSignal, "no_signal");
            add(current->alarmBlack, "black");
            add(current->alarmFreeze, "freeze");
            add(sound->alarmClip, "clip");
            add(sound->alarmSilence, "silence");
            add(current->alarmFormat, "format");
            out.push_back(std::move(in));
        }
        return out;
    }

    // Meters of the inputs a layout shows: the channels its tiles meter (§6.5 meters).
    FeedMeters feedMeters(FeedTick const& tick, std::uint64_t version)
    {
        FeedMeters meters;
        meters.head = tick.head;
        meters.version = version;
        meters.index = tick.index;
        meters.taiNs = tick.taiNs;
        struct Want
        {
            int input;
            int first;
            int count;
        };
        std::vector<Want> wants;
        if (tick.layout != nullptr)
        {
            for (auto const& tile : tick.layout->tiles)
            {
                if (tile.content != TileContent::Input || !tile.audioBars || tile.input < 1 || tile.input > config.maxInputs)
                {
                    continue;
                }
                auto const same = std::find_if(wants.begin(), wants.end(), [&](Want const& want) { return want.input == tile.input; });
                if (same != wants.end())
                {
                    int const end = std::max(same->first + same->count, tile.audioBarFirst + tile.audioBarChannels);
                    same->first = std::min(same->first, tile.audioBarFirst);
                    same->count = end - same->first;
                }
                else
                {
                    wants.push_back({tile.input, tile.audioBarFirst, tile.audioBarChannels});
                }
            }
        }
        std::uint64_t audioHead = 0;
        for (auto const& want : wants)
        {
            auto const sound = audioSnap(want.input);
            audioHead = std::max(audioHead, sound->headIndex);
            FeedMeterRow row;
            row.input = want.input;
            row.first = want.first;
            for (int c = 0; c < want.count && want.first + c < 16; ++c)
            {
                auto const ch = static_cast<std::size_t>(want.first + c);
                row.channels.push_back({sound->ppm[ch], sound->hold[ch], sound->rms[ch]});
            }
            meters.rows.push_back(std::move(row));
        }
        mxlRational audioRate{48000, 1};
        meters.audioNs = audioHead == 0 ? 0 : mxlIndexToTimestamp(&audioRate, audioHead);
        return meters;
    }

    void feedMain()
    {
        pthread_setname_np(pthread_self(), "mv-feed");
        struct HeadFeed
        {
            std::shared_ptr<Layout const> layout;
            std::string name;
            std::string formatToken;
            bool burned = true;
            std::uint64_t version = 0;
            std::string inputs;
            std::uint64_t lastFullIndex = 0;
            int meterDiv = 0;
        };
        std::map<int, HeadFeed> heads;
        while (run.load())
        {
            FeedTick tick;
            {
                std::unique_lock lock{feedMu};
                feedCv.wait_for(lock, std::chrono::milliseconds(100), [&] { return !feedQueue.empty() || !run.load(); });
                if (feedQueue.empty())
                {
                    continue;
                }
                tick = std::move(feedQueue.front());
                feedQueue.pop_front();
            }
            auto& state = heads[tick.head];
            std::string const headLabel = std::to_string(tick.head);
            bool const watched = runtime.feedClients(tick.head) > 0;
            auto const send = [&](std::string const& data, bool binary, char const* kind) {
                if (!watched)
                {
                    return;
                }
                if (feedSink)
                {
                    feedSink(tick.head, data, binary);
                }
                metrics.inc("feed_messages_total", {{"head", headLabel}, {"kind", kind}});
                metrics.inc("feed_bytes_total", {{"head", headLabel}, {"kind", kind}}, static_cast<double>(data.size()));
            };
            // A new layout version: another layout, format or overlay mode, from this grain on.
            if (tick.layout != state.layout || tick.layoutName != state.name || tick.format.token() != state.formatToken || tick.burned != state.burned)
            {
                state.layout = tick.layout;
                state.name = tick.layoutName;
                state.formatToken = tick.format.token();
                state.burned = tick.burned;
                ++state.version;
                FeedLayoutInfo info;
                info.head = tick.head;
                info.version = state.version;
                info.index = tick.index;
                info.taiNs = tick.taiNs;
                info.name = tick.layoutName;
                info.format = tick.format;
                info.offsetGrains = config.inputOffsetGrains;
                info.burned = tick.burned;
                info.taiMinusUtcNs = static_cast<std::int64_t>(mxlGetTime()) -
                                     static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
                info.timezone = localZoneName();
                info.utcOffsetS = utcOffsetSeconds();
                info.layout = tick.layout.get();
                auto msg = feedLayoutJson(info);
                send(msg, false, "layout");
                std::lock_guard lock{feedWelcomeMu};
                feedLayoutMsg[tick.head] = std::move(msg);
            }
            std::uint64_t const rate = static_cast<std::uint64_t>(std::max(1, tick.format.rateNum / std::max(1, tick.format.rateDen)));
            bool const refresh = tick.index >= state.lastFullIndex + rate;
            // Unwatched heads only keep the welcome state fresh, once a second.
            if (watched || refresh)
            {
                auto inputs = feedInputsJson(feedInputs(tick.layout.get(), tick.format));
                if (inputs != state.inputs || refresh)
                {
                    bool const changed = inputs != state.inputs;
                    state.inputs = std::move(inputs);
                    state.lastFullIndex = tick.index;
                    auto msg = feedStateJson(tick.head, state.version, tick.index, tick.taiNs, changed, state.inputs);
                    send(msg, false, changed ? "state" : "state_refresh");
                    std::lock_guard lock{feedWelcomeMu};
                    feedStateMsg[tick.head] = std::move(msg);
                }
            }
            int const div = std::max(1, static_cast<int>(rate) / config.feedMeterHz);
            if (watched && ++state.meterDiv >= div)
            {
                state.meterDiv = 0;
                send(feedMetersBinary(feedMeters(tick, state.version)), true, "meters");
            }
        }
    }

    void feedPush(FeedTick tick)
    {
        {
            std::lock_guard lock{feedMu};
            if (feedQueue.size() > 200)
            {
                feedQueue.pop_front();
            }
            feedQueue.push_back(std::move(tick));
        }
        feedCv.notify_one();
    }

    Route videoRoute(int input)
    {
        std::lock_guard lock{routeMu};
        return videoRoutes[static_cast<std::size_t>(input - 1)];
    }

    Route audioRoute(int input)
    {
        std::lock_guard lock{routeMu};
        return audioRoutes[static_cast<std::size_t>(input - 1)];
    }

    std::shared_ptr<Snap> snap(int input)
    {
        std::lock_guard lock{snapMu};
        return snaps[static_cast<std::size_t>(input - 1)];
    }

    void publish(int input, std::shared_ptr<Snap> next)
    {
        std::lock_guard lock{snapMu};
        snaps[static_cast<std::size_t>(input - 1)] = std::move(next);
    }

    std::shared_ptr<AudioSnap> audioSnap(int input)
    {
        std::lock_guard lock{snapMu};
        return audioSnaps[static_cast<std::size_t>(input - 1)];
    }

    void publishAudio(int input, std::shared_ptr<AudioSnap> next)
    {
        std::lock_guard lock{snapMu};
        audioSnaps[static_cast<std::size_t>(input - 1)] = std::move(next);
    }

    std::string senderLabel(int input)
    {
        std::lock_guard lock{labelMu};
        return senderLabels[static_cast<std::size_t>(input - 1)].label;
    }

    static std::int64_t steadyMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Debounces one alarm of an input (§6.3) and keeps the wall-clock time it became active.
    // Freeze passes `assertMs` 0: MV_FREEZE_MS is its debounce.
    void bumpAlarm(int input, char const* name, Debounce& debounce, bool raw, bool& flag, std::int64_t& since, int assertMs)
    {
        if (debounce.update(raw, steadyMs(), assertMs, config.alarmClearMs))
        {
            if (debounce.active)
            {
                metrics.inc("alarms_total", {{"input", std::to_string(input)}, {"name", name}});
                since = wallClockMs();
            }
            else
            {
                since = 0;
            }
        }
        flag = debounce.active;
        metrics.set("alarms", {{"input", std::to_string(input)}, {"name", name}}, flag ? 1 : 0);
    }

    void ensureDomain()
    {
        if (isMirrorDomain(config.outputDomainDir))
        {
            throw ConfigError("output domain is a fabrics mirror");
        }
        std::filesystem::create_directories(config.outputDomainDir);
        if (isMirrorDomain(config.outputDomainDir))
        {
            throw ConfigError("output domain is a fabrics mirror");
        }
        auto const ids = makeNmosIds(config.nmosSeed);
        domainId = config.outputDomainId.empty() ? ids.domain : config.outputDomainId;
        auto const defPath = std::filesystem::path(config.outputDomainDir) / "domain_def.json";
        if (!std::filesystem::exists(defPath))
        {
            std::ofstream out(defPath);
            // BCP-007-03 requires id, label, description and tags.
            out << "{\"id\":\"" << domainId << "\",\"label\":\"mxl-multiviewer\",\"description\":\"Multiviewer output domain\",\"tags\":{}}\n";
        }
        else if (auto const existing = readDomainId(config.outputDomainDir))
        {
            if (*existing != domainId)
            {
                logError("domain_id_mismatch", {{"path", defPath.string()}, {"file", *existing}, {"configured", domainId}});
            }
            domainId = *existing;
        }
        auto const options = std::filesystem::path(config.outputDomainDir) / "options.json";
        if (!std::filesystem::exists(options))
        {
            std::ofstream out(options);
            out << "{\"urn:x-mxl:option:history_duration/v1.0\":" << config.historyNs << "}\n";
        }
    }

    void readerMain(int input)
    {
        mxlInstance instance = nullptr;
        mxlFlowReader video = nullptr;
        // Owners of the two: grains read in place hold them too (see SavedGrain::ring).
        std::shared_ptr<InstanceHold> instanceHold;
        std::shared_ptr<ReaderHold> videoHold;
        // CUDA locks the reader's grain memory; unlock it before the reader unmaps it.
        auto const releaseVideo = [&] {
            cudaReleaseHostMemory();
            videoHold.reset();
        };
        auto const destroyInstance = [&] {
            instanceHold.reset();
            instance = nullptr;
        };
        std::string openKey;
        // The route the grains in the snapshot came from: a re-route drops them at once.
        std::string grainsKey;
        FlowMeta meta;
        std::string metaKey;
        int backoff = 250;
        AlarmSet alarms;
        // MV_IN_PLACE=0: always copy (for comparison).
        bool const inPlaceOff = [] {
            char const* v = std::getenv("MV_IN_PLACE");
            return v != nullptr && std::string(v) == "0";
        }();
        // Interlaced input on the paths that need a whole packed frame in host memory (a key, the
        // CUDA fallback, the alarm check): the two fields woven (reused).
        std::vector<std::uint8_t> wovenFill;
        std::vector<std::uint8_t> wovenKey;
        // The flow and reason last logged as unsupported: one log line each.
        std::string unsupportedKey;
        // MV_CUDA_ALARM_VERIFY=1: CPU alarm numbers by grain index, to compare with the device's.
        bool const verifyGpuAlarms = std::getenv("MV_CUDA_ALARM_VERIFY") != nullptr && std::string(std::getenv("MV_CUDA_ALARM_VERIFY")) == "1";
        std::map<std::uint64_t, V210Scan> verifyRefs;
        // MV_GPU_FLOWS: the routed flow's GPU copy, asked for while a head shows this input
        // (CUDA backend, progressive). Its imports so far, for gpu_copy_imports_total.
        GpuFlowInput gpuCopy;
        std::uint64_t gpuImports = 0;
        std::string prevState;
        std::uint64_t const holdNs = static_cast<std::uint64_t>(config.holdMs) * 1000000ull;
        auto const bump = [&](std::shared_ptr<Snap> const& snap, char const* name, AlarmIndex index, Debounce& debounce, bool raw, bool& flag) {
            bumpAlarm(input, name, debounce, raw, flag, snap->alarmSince[index], index == kAlarmFreeze ? 0 : config.alarmDebounceMs);
        };
        // Without a new grain only the no-signal alarm can rise; the picture alarms clear.
        auto const idleAlarms = [&](std::shared_ptr<Snap> const& snap, bool noSignal) {
            bump(snap, AlarmNames::noSignal, kAlarmNoSignal, alarms.noSignal, noSignal, snap->alarmNoSignal);
            bump(snap, AlarmNames::black, kAlarmBlack, alarms.black, false, snap->alarmBlack);
            bump(snap, AlarmNames::freeze, kAlarmFreeze, alarms.freeze, false, snap->alarmFreeze);
            bump(snap, AlarmNames::formatMismatch, kAlarmFormat, alarms.formatMismatch, false, snap->alarmFormat);
        };
        // No new grain in this wait (§5.3): `holding` once the last grain is three of its
        // frames old, `no_signal` after MV_HOLD_MS. Until then black, freeze, and format keep
        // their state: a slow or jittery source (below 20 fps, a mirror, a loaded host) misses
        // the 50 ms wait between grains, and clearing them then kept those alarms from rising.
        // CPU backend: buffers for copies of the packed grains (see SavedGrain::v210).
        std::vector<std::shared_ptr<std::vector<std::uint8_t>>> grainPool;
        auto const poolBuffer = [&](std::size_t bytes) {
            std::shared_ptr<std::vector<std::uint8_t>> buffer;
            for (auto const& candidate : grainPool)
            {
                if (candidate.use_count() == 1)
                {
                    buffer = candidate;
                    break;
                }
            }
            if (buffer == nullptr)
            {
                buffer = std::make_shared<std::vector<std::uint8_t>>();
                if (grainPool.size() < 20)
                {
                    grainPool.push_back(buffer);
                }
            }
            buffer->resize(bytes);
            return buffer;
        };
        auto const staleState = [&](std::shared_ptr<Snap> const& snap) {
            auto const now = mxlGetTime();
            if (!snap->grains.empty() && snap->grains.back().ring != nullptr)
            {
                // The writer stalls: the last grain must hold (MV_HOLD_MS) longer than the ring
                // keeps it, so it is copied once, while the writer does not write.
                auto& last = snap->grains.back();
                auto buffer = poolBuffer(static_cast<std::size_t>(last.rowBytes) * static_cast<std::size_t>(last.height));
                std::memcpy(buffer->data(), last.packed, buffer->size());
                last.packed = buffer->data();
                last.v210 = std::move(buffer);
                last.ring.reset();
                last.ringGrains = 0;
            }
            if (snap->grains.empty() || now > snap->grains.back().origin + holdNs)
            {
                // A later `unsupported` is logged and counted again.
                unsupportedKey.clear();
                snap->videoState = "no_signal";
                idleAlarms(snap, true);
                return;
            }
            auto const& last = snap->grains.back();
            // Three grains: fields of an interlaced flow (1.4.4).
            if (now > last.origin + 3 * last.grainNs)
            {
                snap->videoState = "holding";
            }
            bump(snap, AlarmNames::noSignal, kAlarmNoSignal, alarms.noSignal, false, snap->alarmNoSignal);
        };
        // 1.4.4: a grain this reader cannot read (smaller than the flow definition says, or an
        // interlaced flow with an odd height) is never read: state `unsupported`, no picture, the
        // format alarm, and one log line per flow and reason.
        auto const unsupported = [&](std::shared_ptr<Snap> const& snap, std::string const& flowKey, std::string const& reason, std::size_t grainSize,
                                     std::size_t expected) {
            snap->videoState = "unsupported";
            snap->videoReason = reason;
            snap->grains.clear();
            alarms.picture.reset();
            if (unsupportedKey != flowKey + "|" + reason)
            {
                unsupportedKey = flowKey + "|" + reason;
                logError("input_unsupported", {{"input", std::to_string(input)}, {"reason", reason}, {"grain_size", std::to_string(grainSize)},
                                                  {"expected", std::to_string(expected)}, {"width", std::to_string(meta.width)},
                                                  {"height", std::to_string(meta.height)}, {"interlaced", meta.interlaced ? "true" : "false"},
                                                  {"media_type", meta.mediaType}});
                metrics.inc("input_unsupported_total", {{"input", std::to_string(input)}, {"reason", reason}});
            }
            bump(snap, AlarmNames::noSignal, kAlarmNoSignal, alarms.noSignal, false, snap->alarmNoSignal);
            bump(snap, AlarmNames::black, kAlarmBlack, alarms.black, false, snap->alarmBlack);
            bump(snap, AlarmNames::freeze, kAlarmFreeze, alarms.freeze, false, snap->alarmFreeze);
            bump(snap, AlarmNames::formatMismatch, kAlarmFormat, alarms.formatMismatch, true, snap->alarmFormat);
        };
        auto const waiting = [&](std::shared_ptr<Snap> const& snap, char const* reason) {
            snap->videoState = "waiting";
            snap->videoReason = reason;
            idleAlarms(snap, true);
        };
        auto const publishState = [&](std::shared_ptr<Snap> const& snap) {
            auto const route = videoRoute(input);
            InputView view;
            view.index = input;
            view.video.enable = route.enable;
            view.video.domainId = route.domainId;
            view.video.flowId = route.flowId;
            view.video.senderId = route.senderId;
            view.video.state = snap->videoState;
            view.video.reason = snap->videoReason;
            auto const registered = senderLabel(input);
            view.video.label = registered.empty() ? snap->label : registered;
            view.video.grains = snap->grainsRead;
            view.video.resyncs = snap->resyncs;
            view.video.gpuCopy = snap->gpuCopy;
            view.video.gpuCopyFrames = snap->gpuCopyFrames;
            view.video.hostFrames = snap->hostFrames;
            if (!snap->grains.empty())
            {
                auto const& grain = snap->grains.back();
                view.video.width = grain.width;
                view.video.height = grain.height;
                view.video.rateNum = grain.rateNum;
                view.video.rateDen = grain.rateDen;
                view.video.interlaced = grain.interlaced;
                view.video.format = formatLabel(grain.width, grain.height, grain.rateNum, grain.rateDen, grain.interlaced);
                auto const now = mxlGetTime();
                if (now > grain.origin)
                {
                    view.video.latencyMs = static_cast<double>(now - grain.origin) / 1e6;
                }
            }
            view.alarmNoSignal = snap->alarmNoSignal;
            view.alarmBlack = snap->alarmBlack;
            view.alarmFreeze = snap->alarmFreeze;
            view.alarmFormat = snap->alarmFormat;
            view.alarmSinceMs = snap->alarmSince;
            runtime.setInputVideo(view);
            if (prevState != snap->videoState)
            {
                if (!prevState.empty())
                {
                    metrics.set("input_state", {{"input", std::to_string(input)}, {"kind", "video"}, {"state", prevState}}, 0);
                }
                metrics.set("input_state", {{"input", std::to_string(input)}, {"kind", "video"}, {"state", snap->videoState}}, 1);
                prevState = snap->videoState;
            }
            publish(input, snap);
        };

        while (run.load())
        {
            auto route = videoRoute(input);
            auto next = std::make_shared<Snap>(*snap(input));
            if (!route.enable || route.flowId.empty() || route.domainId.empty())
            {
                next->videoState = "not_routed";
                next->videoReason.clear();
                next->grains.clear();
                next->label.clear();
                gpuCopy.drop();
                next->gpuCopy = gpuCopy.state();
                grainsKey.clear();
                alarms.picture.reset();
                if (video != nullptr)
                {
                    releaseVideo();
                    video = nullptr;
                }
                destroyInstance();
                openKey.clear();
                idleAlarms(next, false);
                publishState(next);
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            auto const domain = resolveDomain(config.scanPath, route.domainId);
            if (!domain)
            {
                waiting(next, "domain_not_found");
                publishState(next);
                std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
                backoff = std::min(5000, backoff * 2);
                continue;
            }
            auto const key = domain->path + "|" + route.flowId;
            if (!next->grains.empty() && grainsKey != key)
            {
                // Another flow is routed now: never show the previous source under it.
                next->grains.clear();
                next->label.clear();
                alarms.picture.reset();
            }
            if (instance == nullptr || openKey.substr(0, domain->path.size()) != domain->path)
            {
                if (video != nullptr)
                {
                    releaseVideo();
                    video = nullptr;
                }
                destroyInstance();
                instance = mxlCreateInstance(domain->path.c_str(), nullptr);
                if (instance != nullptr)
                {
                    instanceHold = std::make_shared<InstanceHold>();
                    instanceHold->instance = instance;
                }
                openKey.clear();
            }
            if (instance == nullptr)
            {
                waiting(next, "domain_not_found");
                publishState(next);
                std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
                backoff = std::min(5000, backoff * 2);
                continue;
            }
            if (openKey != key)
            {
                if (video != nullptr)
                {
                    releaseVideo();
                    video = nullptr;
                }
                if (mxlCreateFlowReader(instance, route.flowId.c_str(), nullptr, &video) != MXL_STATUS_OK)
                {
                    video = nullptr;
                    waiting(next, "flow_not_found");
                    publishState(next);
                    std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
                    backoff = std::min(5000, backoff * 2);
                    continue;
                }
                videoHold = std::make_shared<ReaderHold>();
                videoHold->owner = instanceHold;
                videoHold->reader = video;
                openKey = key;
                backoff = 250;
            }

            // A flow definition never changes for a flow id: parse it once per opened flow.
            if (metaKey != openKey)
            {
                meta = parseFlow(readFlowDef(instance, route.flowId));
                metaKey = meta.width > 0 ? openKey : std::string{};
            }
            mxlFlowInfo info{};
            if (mxlFlowReaderGetInfo(video, &info) != MXL_STATUS_OK)
            {
                waiting(next, "flow_not_found");
                publishState(next);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            mxlGrainInfo grain{};
            std::uint8_t* payload = nullptr;
            mxlStatus status = MXL_STATUS_OK;
            if (!next->grains.empty() && next->grains.back().index >= info.runtime.headIndex)
            {
                // Caught up: block until the next grain is committed instead of polling the head.
                status = mxlFlowReaderGetGrain(video, next->grains.back().index + 1, kGrainWaitNs, &grain, &payload);
            }
            else
            {
                status = mxlFlowReaderGetGrainNonBlocking(video, info.runtime.headIndex, &grain, &payload);
            }
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_LATE)
            {
                ++next->resyncs;
                metrics.inc("input_resyncs_total", {{"input", std::to_string(input)}});
                status = mxlFlowReaderGetGrainNonBlocking(video, info.runtime.headIndex, &grain, &payload);
            }
            if (status == MXL_ERR_TIMEOUT)
            {
                staleState(next);
                publishState(next);
                continue;
            }
            if (status == MXL_ERR_FLOW_INVALID)
            {
                // The writer re-created the flow (a restart deletes and re-creates it): open the
                // new one. The last frame holds meanwhile.
                releaseVideo();
                video = nullptr;
                openKey.clear();
                metaKey.clear();
                staleState(next);
                publishState(next);
                continue;
            }
            if (status != MXL_STATUS_OK || payload == nullptr || (grain.flags & MXL_GRAIN_FLAG_INVALID) != 0)
            {
                staleState(next);
                publishState(next);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            if (!next->grains.empty() && next->grains.back().index == grain.index)
            {
                publishState(next);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            int const width = meta.width > 0 ? meta.width : 1920;
            int const height = meta.height > 0 ? meta.height : 1080;
            int const rowBytes = static_cast<int>(v210RowBytes(width));
            // 1.4.4: an interlaced grain is one field of height / 2 lines (MXL 218ddaa), so the
            // size of every grain is checked before it is read. A grain smaller than the flow
            // definition says never crashes the reader: the input is `unsupported` instead.
            auto const layout = videoGrainLayout(width, height, meta.interlaced, meta.alpha);
            if (auto const problem = checkVideoGrain(layout, width, height, grain.grainSize); !problem.empty())
            {
                unsupported(next, key, problem, grain.grainSize, layout.fillBytes);
                // Open the flow again on the next try: a writer that re-creates it (with a
                // definition that fits its grains) is read then; this reader would keep the
                // deleted flow's last grain and the old definition.
                releaseVideo();
                video = nullptr;
                openKey.clear();
                metaKey.clear();
                publishState(next);
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            unsupportedKey.clear();
            // MXL indexes grains at the flow's own grain rate: the field rate of an interlaced flow.
            mxlRational grainRate{meta.rateNum * (meta.interlaced ? 2 : 1), meta.rateDen};
            if (info.config.common.grainRate.numerator > 0 && info.config.common.grainRate.denominator > 0)
            {
                grainRate = info.config.common.grainRate;
            }
            auto const fillBytes = static_cast<std::size_t>(rowBytes) * static_cast<std::size_t>(height);
            // The key plane only for an input a tile keys (`key`); else the fill alone, read like
            // v210 (in place on the CPU backend, no unpack, no blend).
            bool const withKey = meta.alpha && inputKeyed(input) && grain.grainSize >= layout.fillBytes + layout.keyBytes && layout.keyBytes > 0;
            std::uint8_t const* alphaKey = withKey ? payload + layout.fillBytes : nullptr;
            // Interlaced: the frame is this field and the one before it (grain index - 1), woven
            // (§5.3). The newest field is shown (bobbed); without the field before it (the first
            // grain, or it left the ring) this field gives both line sets.
            std::uint8_t const* top = payload;
            std::uint8_t const* bottom = payload;
            Bob bob = Bob::Off;
            if (layout.fields)
            {
                int const parity = fieldLineParity(grain.index, meta.bottomFieldFirst);
                std::uint8_t const* other = payload;
                if (grain.index > 0)
                {
                    mxlGrainInfo before{};
                    std::uint8_t* previous = nullptr;
                    if (mxlFlowReaderGetGrainNonBlocking(video, grain.index - 1, &before, &previous) == MXL_STATUS_OK && previous != nullptr &&
                        before.index == grain.index - 1 && (before.flags & MXL_GRAIN_FLAG_INVALID) == 0 &&
                        checkVideoGrain(layout, width, height, before.grainSize).empty() &&
                        (!withKey || before.grainSize >= layout.fillBytes + layout.keyBytes))
                    {
                        other = previous;
                    }
                }
                top = parity == 0 ? payload : other;
                bottom = parity == 0 ? other : payload;
                bob = parity == 0 ? Bob::Top : Bob::Bottom;
            }
            // The whole frame packed in host memory: the grain itself, or (interlaced) the two
            // fields woven into a reused buffer. Only the paths that need it ask for it.
            std::uint8_t const* framePacked = nullptr;
            std::uint8_t const* frameKey = nullptr;
            auto const packedFrame = [&]() {
                if (framePacked != nullptr)
                {
                    return framePacked;
                }
                if (!layout.fields)
                {
                    framePacked = payload;
                    frameKey = alphaKey;
                    return framePacked;
                }
                wovenFill.resize(fillBytes);
                weaveRows(top, bottom, wovenFill.data(), rowBytes, height);
                framePacked = wovenFill.data();
                if (alphaKey != nullptr)
                {
                    int const keyRow = static_cast<int>(alpha10RowBytes(width));
                    wovenKey.resize(static_cast<std::size_t>(keyRow) * static_cast<std::size_t>(height));
                    weaveRows(top + layout.fillBytes, bottom + layout.fillBytes, wovenKey.data(), keyRow, height);
                    frameKey = wovenKey.data();
                }
                return framePacked;
            };
            SavedGrain saved;
            V210Scan scan;
            bool scanned = false;
            bool gpuAlarms = false; // the black and freeze numbers come from the device (1.4.2)
            // MV_GPU_FLOWS: the flow's GPU copy is asked for only while a head shows this input
            // (progressive flows; an interlaced input keeps the host path).
            bool const gpuCopyWanted = gpuFlows && useCuda.load() && !layout.fields && inputShown(input);
            if (gpuCopyWanted)
            {
                gpuCopy.want(domain->path, route.flowId);
            }
            else if (gpuCopy.wanted())
            {
                gpuCopy.drop();
            }
            next->gpuCopy = gpuCopy.state();
            if (useCuda.load())
            {
                // Straight from the MXL grain to the GPU; the CPU neither copies nor unpacks it.
                int const keyRow = static_cast<int>(alpha10RowBytes(width));
                if (gpuCopyWanted && gpuCopy.wanted())
                {
                    // The grain is already on this GPU: a device copy of the slot, checked once it has
                    // completed. Anything else (no copy yet, a lapped or re-filled slot) reads the
                    // host grain below exactly as without GPU copies.
                    std::uint64_t const grainNs = mxlIndexToTimestamp(&grainRate, grain.index + 1) - mxlIndexToTimestamp(&grainRate, grain.index);
                    auto const waitStart = std::chrono::steady_clock::now();
                    auto const result = gpuCopy.frame(grain.index, grain.grainSize, rowBytes, layout.fillBytes, alphaKey != nullptr ? keyRow : 0, width,
                        height, std::clamp<std::uint64_t>(grainNs / 2, kGpuCopyWaitMinNs, kGpuCopyWaitMaxNs), saved.gpu);
                    metrics.observe("gpu_copy_wait_seconds", {{"input", std::to_string(input)}},
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - waitStart).count());
                    if (result != GpuFlowInput::Result::Copied)
                    {
                        metrics.inc("gpu_copy_fallbacks_total", {{"input", std::to_string(input)}, {"reason", gpuCopyReason(result)}});
                    }
                    if (gpuCopy.imports() != gpuImports)
                    {
                        metrics.inc("gpu_copy_imports_total", {{"input", std::to_string(input)}}, static_cast<double>(gpuCopy.imports() - gpuImports));
                        gpuImports = gpuCopy.imports();
                    }
                }
                bool const fromGpuCopy = saved.gpu != nullptr;
                if (fromGpuCopy)
                {
                    // Taken from the GPU copy: no upload.
                }
                else if (layout.fields)
                {
                    CudaField topField{top, alphaKey != nullptr ? top + layout.fillBytes : nullptr};
                    CudaField bottomField{bottom, alphaKey != nullptr ? bottom + layout.fillBytes : nullptr};
                    saved.gpu = cudaUploadFields(topField, bottomField, rowBytes, keyRow, width, height);
                }
                else
                {
                    saved.gpu = cudaUploadFrame(payload, rowBytes, alphaKey, keyRow, width, height);
                }
                if (saved.gpu != nullptr && gpuFlows)
                {
                    ++(fromGpuCopy ? next->gpuCopyFrames : next->hostFrames);
                    metrics.inc("input_frames_total", {{"input", std::to_string(input)}, {"source", fromGpuCopy ? "gpu_copy" : "host"}});
                }
                next->gpuCopy = gpuCopy.state();
                // The alarms read the grain on the GPU too: on the CPU they were two more passes
                // over every grain, most of a reader thread's CPU (platform: 36-42 % of a core per
                // 1080p50 input). The result comes back one grain later, without waiting.
                gpuAlarms = saved.gpu != nullptr;
                if (gpuAlarms && !cudaAlarmScan(*saved.gpu, 32, grain.index))
                {
                    metrics.inc("cuda_alarm_scans_skipped_total", {{"input", std::to_string(input)}}); // two scans still pending
                }
                if (gpuAlarms && verifyGpuAlarms && grain.index % 50 == 0 && verifyRefs.size() < 4)
                {
                    // MV_CUDA_ALARM_VERIFY=1 (lab): the CPU numbers of every 50th grain, compared
                    // with the device's when its result comes back.
                    V210Scan ref;
                    int n = 0;
                    auto const* frame = packedFrame();
                    ref.sum = v210LumaSum(frame, rowBytes, width, height, 32, &n);
                    ref.count = n;
                    ref.hash = lumaHash(frame, rowBytes, width, height);
                    verifyRefs[grain.index] = ref;
                }
            }
            // In place (CPU backend): the compositor reads the grain in the writer's ring, without a
            // copy, when the ring outlasts the input offset by a margin (200 ms at 50p is enough)
            // and the writer is not ahead of the clock; a head takes it only while it is younger
            // than the ring less 4 grains.
            std::uint32_t const ringGrains = info.config.discrete.grainCount;
            std::uint64_t const nowIndex = mxlTimestampToIndex(&grainRate, mxlGetTime());
            bool const ringSafe = videoHold != nullptr && ringGrains >= 8u + static_cast<std::uint32_t>(std::max(0, config.inputOffsetGrains)) &&
                                  nowIndex != MXL_UNDEFINED_INDEX && info.runtime.headIndex <= nowIndex + 2 && !inPlaceOff;
            bool const cpuPacked = saved.gpu == nullptr && !useCuda.load() && alphaKey == nullptr;
            if (cpuPacked && !layout.fields && ringSafe)
            {
                // Shown or not, the grain stays where it is: a layout that shows the input next
                // has its picture at once.
                scanV210(payload, rowBytes, width, height, 32, scan);
                scanned = true;
                saved.packed = payload;
                saved.ring = videoHold;
                saved.ringGrains = ringGrains;
                saved.rowBytes = rowBytes;
            }
            else if (cpuPacked && !layout.fields && !inputShown(input))
            {
                // No head shows this input and the ring is too short to keep it in place: only the
                // alarms read it, in one pass.
                scanV210(payload, rowBytes, width, height, 32, scan);
                scanned = true;
                saved.rowBytes = rowBytes;
            }
            else if (cpuPacked)
            {
                // A copy of the packed grain from a small pool (a buffer is free again once
                // only the pool holds it): unpacking every input completely each frame was
                // the largest cost of the CPU backend, and the compositor needs only the
                // source lines a tile touches.
                auto buffer = poolBuffer(fillBytes);
                // The alarms read their samples from each line while it is in cache: as a
                // separate pass they read most of the frame from memory again. Interlaced: the
                // two fields are woven into the copy in the same pass.
                if (layout.fields)
                {
                    weaveV210Scan(top, bottom, buffer->data(), rowBytes, width, height, 32, scan);
                }
                else
                {
                    copyV210Scan(payload, buffer->data(), rowBytes, width, height, 32, scan);
                }
                scanned = true;
                saved.packed = buffer->data();
                saved.v210 = std::move(buffer);
                saved.rowBytes = rowBytes;
                metrics.inc("grains_copied_total", {{"input", std::to_string(input)}});
            }
            else if (saved.gpu == nullptr)
            {
                auto frame = std::make_shared<Frame422>();
                frame->allocate(width, height, alphaKey != nullptr);
                unpackV210(packedFrame(), rowBytes, *frame);
                if (frameKey != nullptr)
                {
                    unpackAlpha10(frameKey, static_cast<int>(alpha10RowBytes(width)), *frame);
                }
                saved.frame = std::move(frame);
            }
            saved.index = grain.index;
            saved.origin = mxlIndexToTimestamp(&grainRate, grain.index);
            saved.grainNs = std::max<std::uint64_t>(1, mxlIndexToTimestamp(&grainRate, grain.index + 1) - saved.origin);
            saved.width = width;
            saved.height = height;
            saved.rateNum = meta.rateNum;
            saved.rateDen = meta.rateDen;
            saved.interlaced = meta.interlaced;
            saved.bob = bob;
            saved.alpha = alphaKey != nullptr;
            saved.mediaType = meta.mediaType;
            next->grains.push_back(saved);
            std::uint64_t slowestHeadNs = 0;
            for (int head = 1; head <= config.outputs; ++head)
            {
                auto const format = runtime.headFormat(head);
                if (format.rateNum > 0)
                {
                    slowestHeadNs = std::max<std::uint64_t>(
                        slowestHeadNs, 1000000000ull * static_cast<std::uint64_t>(std::max(1, format.rateDen)) / static_cast<std::uint64_t>(format.rateNum));
                }
            }
            auto const keep = grainsToKeep(saved.grainNs, slowestHeadNs, config.inputOffsetGrains);
            while (next->grains.size() > keep)
            {
                next->grains.erase(next->grains.begin());
            }
            grainsKey = key;
            ++next->grainsRead;
            metrics.inc("grains_read_total", {{"input", std::to_string(input)}});
            next->videoState = "running";
            next->videoReason.clear();
            next->label = meta.label.empty() ? next->label : meta.label;
            next->senderId = route.senderId;
            double sum = 0;
            int samples = 0;
            CudaAlarmScan gpuScan;
            bool gpuScanned = false;
            if (gpuAlarms)
            {
                // Every finished device scan, oldest first; the alarms take the newest.
                for (CudaAlarmScan r; cudaAlarmTake(r);)
                {
                    if (auto const ref = verifyRefs.find(r.tag); ref != verifyRefs.end())
                    {
                        bool const same = r.sum == ref->second.sum && r.count == ref->second.count && r.hash == ref->second.hash;
                        metrics.inc("cuda_alarm_verify_total", {{"input", std::to_string(input)}, {"result", same ? "equal" : "different"}});
                        verifyRefs.erase(ref);
                    }
                    gpuScan = r;
                    gpuScanned = true;
                }
                // A reference whose scan was skipped never comes back.
                std::erase_if(verifyRefs, [&](auto const& entry) { return gpuScanned && entry.first < gpuScan.tag; });
                if (!gpuScanned)
                {
                    // Not back yet: the alarms keep their state for this grain.
                    publishState(next);
                    continue;
                }
            }
            // Without an unpacked frame (CUDA, and the CPU backend's packed copy) the same luma
            // samples are read from the packed grain in one pass.
            if (gpuScanned)
            {
                sum = static_cast<double>(gpuScan.sum);
                samples = gpuScan.count;
            }
            else if (scanned)
            {
                sum = static_cast<double>(scan.sum);
                samples = scan.count;
            }
            else if (saved.frame)
            {
                for (int i = 0; i < width * height; i += 32)
                {
                    sum += saved.frame->y[static_cast<std::size_t>(i)];
                    ++samples;
                }
            }
            else
            {
                sum = static_cast<double>(v210LumaSum(packedFrame(), rowBytes, width, height, 32, &samples));
            }
            bool const black = samples > 0 && (sum / samples) <= config.blackY;
            auto const hash = gpuScanned ? gpuScan.hash : scanned ? scan.hash : saved.frame ? lumaHash(*saved.frame) : lumaHash(packedFrame(), rowBytes, width, height);
            bool const freeze = alarms.picture.update(hash, steadyMs(), config.freezeMs);
            bool const formatBad = width > 3840 || height > 2160 || !allowedRate(meta.rateNum, meta.rateDen) ||
                                   (meta.mediaType != "video/v210" && meta.mediaType != "video/v210a" && !meta.mediaType.empty());
            bump(next, AlarmNames::noSignal, kAlarmNoSignal, alarms.noSignal, false, next->alarmNoSignal);
            bump(next, AlarmNames::black, kAlarmBlack, alarms.black, black, next->alarmBlack);
            bump(next, AlarmNames::freeze, kAlarmFreeze, alarms.freeze, freeze, next->alarmFreeze);
            bump(next, AlarmNames::formatMismatch, kAlarmFormat, alarms.formatMismatch, formatBad, next->alarmFormat);
            publishState(next);
        }
        if (video != nullptr && instance != nullptr)
        {
            releaseVideo();
        }
        destroyInstance();
    }

    // True while a head copies this input's audio (audio-follow).
    bool followed(int input) const
    {
        for (int head = 1; head <= config.outputs; ++head)
        {
            if (runtime.headAudioFollow(head) == input && runtime.headAudioChannels(head) > 0)
            {
                return true;
            }
        }
        return false;
    }

    // The audio leg of one input, independent of its video leg (§4.2: they may come from
    // different senders and domains). Meters every new sample from the flow's own head.
    void audioMain(int input)
    {
        mxlInstance instance = nullptr;
        mxlFlowReader reader = nullptr;
        std::string openDomain;
        std::string openFlow;
        PpmMeter meters[16];
        PpmConfig ballistics;
        ballistics.clipLinear = config.clipLinear;
        std::uint64_t lastEnd = 0;
        std::uint64_t lastHead = 0;
        auto lastMove = std::chrono::steady_clock::now();
        Debounce silenceAlarm;
        Debounce clipAlarm;
        int backoff = 250;
        std::string prevState;
        auto& ring = *rings[static_cast<std::size_t>(input - 1)];
        auto lastProbe = std::chrono::steady_clock::now();
        auto const release = [&] {
            if (reader != nullptr)
            {
                mxlReleaseFlowReader(instance, reader);
                reader = nullptr;
            }
            openFlow.clear();
        };
        // The writer re-created the flow: drop the reader and its instance, open again.
        auto const reopen = [&] {
            release();
            if (instance != nullptr)
            {
                mxlDestroyInstance(instance);
                instance = nullptr;
            }
            openDomain.clear();
        };
        auto const resetMeters = [&](AudioSnap& sound) {
            for (auto& meter : meters)
            {
                meter = PpmMeter{};
            }
            sound.ppm = silentMeters();
            sound.hold = silentMeters();
            sound.rms = silentMeters();
            sound.clip = {};
            ring.clear();
            lastEnd = 0;
        };
        auto const publishState = [&](std::shared_ptr<AudioSnap> const& sound, bool silence, bool clip) {
            bumpAlarm(input, AlarmNames::silence, silenceAlarm, silence, sound->alarmSilence, sound->alarmSince[kAlarmSilence], config.alarmDebounceMs);
            bumpAlarm(input, AlarmNames::clip, clipAlarm, clip, sound->alarmClip, sound->alarmSince[kAlarmClip], config.alarmDebounceMs);
            auto const route = audioRoute(input);
            InputView view;
            view.index = input;
            view.audio.enable = route.enable;
            view.audio.domainId = route.domainId;
            view.audio.flowId = route.flowId;
            view.audio.senderId = route.senderId;
            view.audio.state = sound->state;
            view.audio.reason = sound->reason;
            view.audio.channels = sound->channels;
            view.ppmDbfs = sound->ppm;
            view.holdDbfs = sound->hold;
            view.rmsDbfs = sound->rms;
            view.clip = sound->clip;
            view.alarmSilence = sound->alarmSilence;
            view.alarmClip = sound->alarmClip;
            view.alarmSinceMs = sound->alarmSince;
            runtime.setInputAudio(view);
            if (prevState != sound->state)
            {
                if (!prevState.empty())
                {
                    metrics.set("input_state", {{"input", std::to_string(input)}, {"kind", "audio"}, {"state", prevState}}, 0);
                }
                metrics.set("input_state", {{"input", std::to_string(input)}, {"kind", "audio"}, {"state", sound->state}}, 1);
                prevState = sound->state;
            }
            publishAudio(input, sound);
        };
        auto const waitingFor = [&](std::shared_ptr<AudioSnap> const& sound, char const* reason) {
            sound->state = "waiting";
            sound->reason = reason;
            resetMeters(*sound);
            // Routed audio that does not arrive is silence on the wall.
            publishState(sound, true, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff));
            backoff = std::min(5000, backoff * 2);
        };

        while (run.load())
        {
            auto const route = audioRoute(input);
            auto next = std::make_shared<AudioSnap>(*audioSnap(input));
            if (!route.enable || route.flowId.empty())
            {
                release();
                if (instance != nullptr)
                {
                    mxlDestroyInstance(instance);
                    instance = nullptr;
                    openDomain.clear();
                }
                next->state = "not_routed";
                next->reason.clear();
                next->channels = 0;
                resetMeters(*next);
                publishState(next, false, false);
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            auto const domain = resolveDomain(config.scanPath, route.domainId.empty() ? videoRoute(input).domainId : route.domainId);
            if (!domain)
            {
                waitingFor(next, "domain_not_found");
                continue;
            }
            if (instance == nullptr || openDomain != domain->path)
            {
                release();
                if (instance != nullptr)
                {
                    mxlDestroyInstance(instance);
                }
                instance = mxlCreateInstance(domain->path.c_str(), nullptr);
                openDomain = instance != nullptr ? domain->path : std::string{};
            }
            if (instance == nullptr)
            {
                waitingFor(next, "domain_not_found");
                continue;
            }
            if (openFlow != route.flowId)
            {
                // A re-route to another audio flow opens that flow (§4.2).
                release();
                resetMeters(*next);
                if (mxlCreateFlowReader(instance, route.flowId.c_str(), nullptr, &reader) != MXL_STATUS_OK)
                {
                    reader = nullptr;
                    waitingFor(next, "flow_not_found");
                    continue;
                }
                openFlow = route.flowId;
                backoff = 250;
                lastHead = 0;
            }
            mxlFlowInfo info{};
            if (mxlFlowReaderGetInfo(reader, &info) != MXL_STATUS_OK)
            {
                release();
                waitingFor(next, "flow_not_found");
                continue;
            }
            // Continuous flows only move runtime.headIndex; a head that stops for
            // MV_HOLD_MS is no signal.
            auto const head = info.runtime.headIndex;
            auto const now = std::chrono::steady_clock::now();
            if (head != lastHead)
            {
                lastHead = head;
                lastMove = now;
            }
            bool const moving = head != 0 && head != MXL_UNDEFINED_INDEX && now - lastMove <= std::chrono::milliseconds(config.holdMs);
            if (moving && head > lastEnd)
            {
                std::size_t maxRead = 0;
                mxlFlowReaderGetMaxReadLengthSamples(reader, &maxRead);
                // Every sample since the last read, at most 100 ms (a first read, or after a stall).
                std::uint64_t const fresh = lastEnd == 0 ? 4800 : head - lastEnd;
                auto const count = static_cast<std::size_t>(std::min<std::uint64_t>({fresh, maxRead == 0 ? 960 : maxRead, 4800}));
                mxlWrappedMultiBufferSlice slice{};
                auto const read = count > 0 ? mxlFlowReaderGetSamplesNonBlocking(reader, head, count, &slice) : MXL_ERR_UNKNOWN;
                if (read == MXL_ERR_FLOW_INVALID)
                {
                    reopen();
                    continue;
                }
                if (read == MXL_STATUS_OK)
                {
                    int const channels = static_cast<int>(std::min<std::size_t>(slice.count, 64));
                    next->channels = channels;
                    for (int ch = 0; ch < std::min(channels, 16); ++ch)
                    {
                        auto const index = static_cast<std::size_t>(ch);
                        for (int frag = 0; frag < 2; ++frag)
                        {
                            auto const* pointer = static_cast<char const*>(slice.base.fragments[frag].pointer);
                            auto const samples = slice.base.fragments[frag].size / sizeof(float);
                            if (pointer != nullptr && samples > 0)
                            {
                                meters[ch].process(reinterpret_cast<float const*>(pointer + static_cast<std::size_t>(ch) * slice.stride), static_cast<int>(samples),
                                    48000.0, ballistics);
                            }
                        }
                        next->ppm[index] = meters[ch].levelDbfs();
                        next->hold[index] = meters[ch].holdDbfs();
                        next->rms[index] = meters[ch].rmsDbfs();
                        next->clip[index] = meters[ch].clip;
                    }
                    if (followed(input))
                    {
                        // Only the new samples go into the ring (an output carries at most 16 channels).
                        std::uint64_t first = head - count;
                        for (int frag = 0; frag < 2; ++frag)
                        {
                            auto const* pointer = static_cast<char const*>(slice.base.fragments[frag].pointer);
                            auto const samples = slice.base.fragments[frag].size / sizeof(float);
                            if (pointer == nullptr || samples == 0)
                            {
                                continue;
                            }
                            std::vector<float const*> planes;
                            for (int ch = 0; ch < std::min(channels, 16); ++ch)
                            {
                                planes.push_back(reinterpret_cast<float const*>(pointer + static_cast<std::size_t>(ch) * slice.stride));
                            }
                            ring.push(first, planes, samples);
                            first += samples;
                        }
                    }
                    lastEnd = head;
                    next->headIndex = head;
                }
            }
            next->reason.clear();
            bool silence = true;
            bool clip = false;
            if (moving)
            {
                next->state = "running";
                for (int ch = 0; ch < std::min(next->channels, 16); ++ch)
                {
                    silence = silence && next->ppm[static_cast<std::size_t>(ch)] < config.silenceDbfs;
                    clip = clip || next->clip[static_cast<std::size_t>(ch)];
                }
            }
            else
            {
                next->state = "no_signal";
                resetMeters(*next);
                // A stopped head never reads, and MXL reports a re-created flow only on a
                // read past the head: probe once a second.
                if (now - lastProbe >= std::chrono::seconds(1))
                {
                    lastProbe = now;
                    mxlWrappedMultiBufferSlice probe{};
                    if (mxlFlowReaderGetSamplesNonBlocking(reader, head + 1, 1, &probe) == MXL_ERR_FLOW_INVALID)
                    {
                        reopen();
                        publishState(next, true, false);
                        continue;
                    }
                }
            }
            publishState(next, silence, clip);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        release();
        if (instance != nullptr)
        {
            mxlDestroyInstance(instance);
        }
    }

    // Looks up the routed senders' labels in the registry Query API for UMD source is04
    // (§4.3). A route without a sender id is looked up by its flow id. A failed lookup
    // keeps the previous label; a re-route clears it.
    void labelMain()
    {
        std::string const base = "http://" + config.nmosQueryAddress + ":" + std::to_string(config.nmosQueryPort) + "/x-nmos/query/v1.3/senders";
        std::vector<std::chrono::steady_clock::time_point> checked(static_cast<std::size_t>(config.maxInputs));
        while (run.load())
        {
            for (int input = 1; input <= config.maxInputs && run.load(); ++input)
            {
                auto const index = static_cast<std::size_t>(input - 1);
                auto const route = videoRoute(input);
                std::string const key = !route.enable || route.flowId.empty() ? std::string{} : route.senderId.empty() ? "flow:" + route.flowId : route.senderId;
                {
                    std::lock_guard lock{labelMu};
                    if (senderLabels[index].key != key)
                    {
                        senderLabels[index] = {key, {}};
                        checked[index] = {};
                    }
                }
                auto const now = std::chrono::steady_clock::now();
                if (key.empty() || (checked[index] != std::chrono::steady_clock::time_point{} && now - checked[index] < std::chrono::seconds(10)))
                {
                    continue;
                }
                checked[index] = now;
                auto const result = httpGet(route.senderId.empty() ? base + "?flow_id=" + route.flowId : base + "/" + route.senderId, 500);
                if (result.status != 200)
                {
                    continue;
                }
                std::string error;
                auto root = json::parse(result.body, error);
                if (!error.empty())
                {
                    continue;
                }
                if (root.is<picojson::array>())
                {
                    auto const& items = root.get<picojson::array>();
                    if (items.empty())
                    {
                        continue;
                    }
                    root = picojson::value(items.front());
                }
                if (auto const label = json::fieldString(root, "label"))
                {
                    std::lock_guard lock{labelMu};
                    if (senderLabels[index].key == key)
                    {
                        senderLabels[index].label = *label;
                    }
                }
            }
            for (int i = 0; i < 10 && run.load(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }

    // The overlay items of one head (UMD, tally, meters, alarms, slates, clocks), from
    // input snapshots and runtime state only, so the overlay thread can build them. Clocks,
    // timecode and animated pictures show `drawTai` (the TAI time of the grain the overlay is
    // for; 0: now), so two processes drawing the same grain draw the same time (handover).
    // `pendingImages`: set when a picture of an image tile is still loading.
    std::vector<OverlayTile> overlayTiles(Layout const& layout, VideoFormat const& format, std::uint64_t drawTai = 0, bool* pendingImages = nullptr)
    {
        auto const& tiles = layout.tiles;
        std::vector<OverlayTile> drawn;
        auto const inputs = runtime.inputs();
        auto const now = mxlGetTime();
        auto const shownTai = drawTai != 0 ? drawTai : now;
        // The composer shows a grain until it is older than MV_HOLD_MS at its read point.
        std::uint64_t const frameNs = 1000000000ull * static_cast<std::uint64_t>(std::max(1, format.rateDen)) / static_cast<std::uint64_t>(std::max(1, format.rateNum));
        std::uint64_t const staleNs = static_cast<std::uint64_t>(config.holdMs) * 1000000ull + frameNs * static_cast<std::uint64_t>(config.inputOffsetGrains);
        for (auto const& tile : tiles)
        {
            OverlayTile item;
            item.rect = rectToPixels(tile.rect, format.width, format.height);
            bool const isInput = tile.content == TileContent::Input && tile.input >= 1 && tile.input <= config.maxInputs;
            item.umd = tile.umd && isInput;
            auto const current = isInput ? snap(tile.input) : nullptr;
            auto const sound = isInput ? audioSnap(tile.input) : nullptr;
            auto const viewIn = isInput ? inputs[static_cast<std::size_t>(tile.input - 1)] : InputView{};
            std::string const inputName = "MV In " + std::to_string(tile.input);
            if (tile.umdSource == UmdSource::Manual)
            {
                item.umdText = tile.umdText;
            }
            else if (tile.umdSource == UmdSource::Tsl)
            {
                item.umdText = !viewIn.tslText.empty() ? viewIn.tslText : !tile.umdText.empty() ? tile.umdText : inputName;
            }
            else if (current != nullptr)
            {
                // §4.3: the routed sender's registry label, then the tile's text, then the
                // MXL flow label (a lab without a registry), then MV In <n>.
                auto const registered = senderLabel(tile.input);
                item.umdText = !registered.empty() ? registered : !tile.umdText.empty() ? tile.umdText : !current->label.empty() ? current->label : inputName;
            }
            item.umdPosition = tile.umdPosition;
            item.umdAlign = tile.umdAlign;
            item.umdFont = umdFontPx(tile.umdFont, format.height);
            item.umdBg = parseHexColor(tile.umdBg, {0, 0, 0, 192});
            item.tally = viewIn.tally;
            item.lhTally = viewIn.tslLh;
            item.rhTally = viewIn.tslRh;
            item.textTally = viewIn.tslTextTally;
            item.textTallyBg = tallyTextOn(layout, tile);
            item.tallyBorder = tile.tallyBorder;
            item.tallyLamp = tile.tallyLamp;
            item.tallyLost = isInput && viewIn.tallyLink == "lost";
            item.umdFg = tallyRgba(item.tally);
            // Bars only on input tiles; the flag is ignored on clock, label, and empty tiles.
            item.bars = tile.audioBars && isInput;
            item.showRms = tile.audioBarRms;
            item.barScale = tile.audioBarScale;
            item.barChannels = tile.audioBarChannels;
            item.barsPosition = tile.audioBarPosition;
            item.barsOverlay = tile.audioBarOverlay;
            item.zoneGreen = tile.zoneGreen;
            item.zoneAmber = tile.zoneAmber;
            if (sound != nullptr)
            {
                item.audioRouted = sound->state != "not_routed";
                for (int c = 0; c < 16; ++c)
                {
                    int const src = tile.audioBarFirst + c;
                    if (src < 16)
                    {
                        auto const from = static_cast<std::size_t>(src);
                        auto const to = static_cast<std::size_t>(c);
                        item.ppmDbfs[to] = sound->ppm[from];
                        item.holdDbfs[to] = sound->hold[from];
                        item.rmsDbfs[to] = sound->rms[from];
                        item.clip[to] = sound->clip[from];
                    }
                }
            }
            if (current != nullptr)
            {
                if (tile.formatLabel && !current->grains.empty())
                {
                    auto const& grain = current->grains.back();
                    item.formatText = formatLabel(grain.width, grain.height, grain.rateNum, grain.rateDen, grain.interlaced);
                }
                if (tile.latency && !current->grains.empty())
                {
                    auto const origin = current->grains.back().origin;
                    item.latencyText = std::to_string(static_cast<int>((now > origin ? now - origin : 0) / 1000000ull)) + " ms";
                }
                // §6.4: after the hold time the tile is black with a slate and the input name.
                auto const route = videoRoute(tile.input);
                bool const routed = route.enable && !route.flowId.empty() && !route.domainId.empty();
                bool const picture = !current->grains.empty() && now <= current->grains.back().origin + staleNs;
                if (!routed)
                {
                    item.slate = "NOT ROUTED";
                }
                else if (!picture)
                {
                    item.slate = current->videoState == "waiting" ? "WAITING" : current->videoState == "unsupported" ? "UNSUPPORTED" : "NO SIGNAL";
                }
                if (!item.slate.empty())
                {
                    item.slateLabel = inputName;
                    item.formatText.clear();
                    item.latencyText.clear();
                }
                bool const clip = sound != nullptr && sound->alarmClip;
                bool const silence = sound != nullptr && sound->alarmSilence;
                showAlarms(item, tile, ActiveAlarms{current->alarmNoSignal, current->alarmBlack, current->alarmFreeze, clip, silence, current->alarmFormat});
            }
            item.safeArea = tile.safeArea;
            item.centre = tile.centre;
            item.aspectMarkers = tile.aspectMarkers;
            if (tile.content == TileContent::Label)
            {
                item.labelText = tile.labelText;
            }
            if (tile.content == TileContent::Image)
            {
                // Fetched, decoded, and scaled on the image store's thread; until then the tile is empty.
                auto const picture = images.get(tile.imageUrl, tile.imageFile, item.rect.w, item.rect.h, tile.scale);
                item.image = picture.image;
                if (picture.image != nullptr)
                {
                    // On the TAI clock, so every process shows the same frame of an animation.
                    item.imageFrame = imageFrameAt(picture.image->delaysMs, static_cast<std::int64_t>(shownTai / 1000000ull));
                }
                else if (!picture.error.empty())
                {
                    item.slate = "NO IMAGE";
                    item.slateLabel = picture.error;
                }
                else if (pendingImages != nullptr)
                {
                    *pendingImages = true;
                }
            }
            if (tile.content == TileContent::Clock)
            {
                item.clock = true;
                item.analogue = tile.clockStyle == ClockStyle::Analogue;
                // The time of the grain the overlay is for (the UTC clock as far from the system
                // clock as that is from now).
                std::uint64_t const utcNow = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
                std::uint64_t const clockNs = tile.clockZone == ClockZone::Utc ? utcNow + shownTai - now : shownTai;
                std::time_t const sec = static_cast<std::time_t>(clockNs / 1000000000ull);
                std::tm tm{};
                if (tile.clockZone == ClockZone::Local)
                {
                    localtime_r(&sec, &tm);
                }
                else
                {
                    gmtime_r(&sec, &tm);
                }
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
                item.clockText = buf;
                item.clockHour = tm.tm_hour;
                item.clockMinute = tm.tm_min;
                item.clockSecond = tm.tm_sec;
                int rateNum = 0;
                int rateDen = 1;
                if (parseRateToken(tile.timecodeRate, rateNum, rateDen))
                {
                    item.timecodeText = formatTimecode(shownTai, rateNum, rateDen);
                }
            }
            drawn.push_back(std::move(item));
        }
        return drawn;
    }

    std::shared_ptr<OverlayFrame const> overlayOf(int head)
    {
        std::lock_guard<std::mutex> lock(overlayMu);
        return overlays[static_cast<std::size_t>(head - 1)];
    }

    // Redraws one head's overlay at MV_OVERLAY_HZ on its own thread. Drawing took up to
    // 15 ms per redraw on the output thread and made frames late; compose now only
    // takes the latest finished overlay.
    void overlayMain(int head)
    {
        Overlay overlay;
        std::uint64_t version = 0;
        std::shared_ptr<OverlayFrame const> last;
        std::vector<OverlayTile> lastTiles;
        auto due = std::chrono::steady_clock::now();
        auto const sleepUntilDue = [this](std::chrono::steady_clock::time_point& next) {
            next += std::chrono::milliseconds(1000 / std::max(1, config.overlayHz));
            auto const now = std::chrono::steady_clock::now();
            if (next < now)
            {
                next = now;
            }
            std::this_thread::sleep_until(next);
        };
        while (run.load())
        {
            if (!overlayWanted())
            {
                // A standby before the state, or handed over: nothing is drawn.
                sleepUntilDue(due);
                continue;
            }
            auto const warm = warmUp.load();
            if (!runtime.headOverlayBurned(head))
            {
                // Overlay "none" (§6.5): nothing to blend; the next "burned" draws afresh.
                if (last != nullptr)
                {
                    std::lock_guard<std::mutex> lock(overlayMu);
                    overlays[static_cast<std::size_t>(head - 1)] = nullptr;
                    last = nullptr;
                    lastTiles.clear();
                }
                sleepUntilDue(due);
                continue;
            }
            auto const format = runtime.headFormat(head);
            auto const layout = layouts.layout(runtime.headLayout(head));
            Layout shown = layout ? *layout : Layout{};
            std::sort(shown.tiles.begin(), shown.tiles.end(), [](Tile const& a, Tile const& b) { return a.z < b.z; });
            if (overlay.width != format.width || overlay.height != format.height)
            {
                overlay.resize(format.width, format.height);
            }
            // For the grain after the one the head composes: it blends this drawing next.
            std::uint64_t drawTai = 0;
            if (auto const composing = headState(head).composing.load(std::memory_order_relaxed); composing != 0)
            {
                mxlRational const rate{format.rateNum, format.rateDen};
                drawTai = mxlIndexToTimestamp(&rate, composing + 1);
            }
            bool pendingImages = false;
            auto tiles = overlayTiles(shown, format, drawTai, &pendingImages);
            headState(head).imagesPending.store(pendingImages);
            bool const cpuKept = !useCuda.load() && last != nullptr && last->prepared != nullptr && last->width == overlay.width && last->height == overlay.height;
            if (cpuKept && tiles == lastTiles)
            {
                // Nothing to draw differs (renderOverlay() is a function of the tiles): no clear,
                // no drawing, no conversion.
                headState(head).overlayWarmUp.store(warm);
                sleepUntilDue(due);
                continue;
            }
            overlay.clear();
            renderOverlay(overlay, tiles);
            lastTiles = std::move(tiles);
            if (cpuKept && last->rgba == overlay.rgba)
            {
                // The same drawing as last time (labels and borders change seldom): the CPU
                // backend keeps the converted overlay it has, without copying or converting
                // 8 MB again (most of this thread's time at 1080p).
                headState(head).overlayWarmUp.store(warm);
                sleepUntilDue(due);
                continue;
            }
            auto frame = std::make_shared<OverlayFrame>();
            frame->rgba = overlay.rgba;
            frame->width = overlay.width;
            frame->height = overlay.height;
            frame->version = ++version;
            if (useCuda.load())
            {
                // Only the areas that changed go over PCIe; compose then never waits for overlay copies.
                std::vector<CudaRect> changes;
                for (auto const& area : overlayChanges(last ? last->rgba : std::vector<std::uint8_t>{}, frame->rgba, frame->width, frame->height))
                {
                    changes.push_back({area.x, area.y, area.w, area.h});
                }
                frame->device = cudaUploadOverlay(last ? last->device : nullptr, frame->rgba.data(), frame->width, frame->height, changes.data(),
                    static_cast<int>(changes.size()));
            }
            else
            {
                frame->prepared = std::make_shared<PreparedOverlay const>(prepareOverlay(frame->rgba.data(), frame->width, frame->height, frame->width * 4));
            }
            last = frame;
            {
                std::lock_guard<std::mutex> lock(overlayMu);
                overlays[static_cast<std::size_t>(head - 1)] = std::move(frame);
            }
            headState(head).overlayWarmUp.store(warm);
            sleepUntilDue(due);
        }
    }

    void headMain(int head)
    {
        auto instance = mxlCreateInstance(config.outputDomainDir.c_str(), nullptr);
        if (instance == nullptr)
        {
            logError("output_domain_open_failed", {{"head", std::to_string(head)}});
            return;
        }
        mxlGarbageCollectFlows(instance);
        auto format = runtime.headFormat(head);
        std::string videoFlow = makeNmosIds(config.nmosSeed).videoFlow(head, format.token());
        std::string audioFlow = makeNmosIds(config.nmosSeed).audioFlow(head, runtime.headAudioChannels(head));
        mxlFlowWriter videoWriter = nullptr;
        mxlFlowWriter audioWriter = nullptr;
        // MV_GPU_FLOWS: the head's video flow as a GPU copy (written natively: this head composes
        // on the GPU), opened with the video writer; after a failure tried again every 30 s.
        GpuFlowOutput gpuOut;
        std::string gpuOutError;
        std::uint64_t gpuOutRetryAt = 0;
        // Handover: a standby (or one that handed over) doesn't publish the copy; it asks for it
        // when it starts writing, without waiting (kGpuCopyTakeOverRetryNs).
        bool gpuOutDeferred = false;
        bool gpuOutTakeOver = false;
        int gpuOutTakeOverTries = 0;
        auto openGpuCopy = [&](std::uint64_t lockTimeoutNs, std::uint64_t retryNs = kGpuCopyRetryNs) {
            gpuOut.close();
            if (!gpuFlows || !useCuda.load() || videoWriter == nullptr)
            {
                return;
            }
            std::string error;
            auto const grainSize = static_cast<std::uint64_t>(v210RowBytes(format.width)) * static_cast<std::uint64_t>(format.height);
            if (gpuOut.open(config.outputDomainDir, videoFlow, grainSize, kGpuCopySlots, lockTimeoutNs, error))
            {
                logInfo("gpu_copy_publishing", {{"head", std::to_string(head)}, {"flow", videoFlow}, {"slots", std::to_string(kGpuCopySlots)}});
                gpuOutError.clear();
                return;
            }
            if (error != gpuOutError)
            {
                logError("gpu_copy_open_failed", {{"head", std::to_string(head)}, {"flow", videoFlow}, {"error", error}});
            }
            gpuOutError = error;
            gpuOutRetryAt = mxlGetTime() + retryNs;
        };
        auto openWriters = [&] {
            gpuOut.close();
            if (videoWriter != nullptr)
            {
                // CUDA locks the writer's grain memory; unlock it before the writer unmaps it.
                cudaReleaseHostMemory();
                mxlReleaseFlowWriter(instance, videoWriter);
                videoWriter = nullptr;
            }
            if (audioWriter != nullptr)
            {
                mxlReleaseFlowWriter(instance, audioWriter);
                audioWriter = nullptr;
            }
            format = runtime.headFormat(head);
            videoFlow = makeNmosIds(config.nmosSeed).videoFlow(head, format.token());
            int const channels = runtime.headAudioChannels(head);
            audioFlow = makeNmosIds(config.nmosSeed).audioFlow(head, channels);
            auto const videoDef = videoFlowDefinition(videoFlow, "MV Out " + std::to_string(head) + " Video", "MV Out " + std::to_string(head) + ":Video",
                format.width, format.height, format.rateNum, format.rateDen);
            if (mxlCreateFlowWriter(instance, videoDef.c_str(), "{\"maxCommitBatchSizeHint\":1}", &videoWriter, nullptr, nullptr) != MXL_STATUS_OK)
            {
                videoWriter = nullptr;
            }
            if (channels == 2 || channels == 16)
            {
                auto const audioDef = audioFlowDefinition(audioFlow, "MV Out " + std::to_string(head) + " Audio", "MV Out " + std::to_string(head) + ":Audio", channels);
                if (mxlCreateFlowWriter(instance, audioDef.c_str(), "{\"maxCommitBatchSizeHint\":480}", &audioWriter, nullptr, nullptr) != MXL_STATUS_OK)
                {
                    audioWriter = nullptr;
                }
            }
            headState(head).writerOpen.store(videoWriter != nullptr);
            if (onFlow)
            {
                onFlow(head, videoFlow, audioWriter != nullptr ? audioFlow : std::string{}, format);
            }
            if (ownsFlows())
            {
                openGpuCopy(1'000'000'000ull);
            }
            else
            {
                gpuOutDeferred = gpuFlows;
                gpuOutRetryAt = 0;
            }
        };
        openWriters();
        std::string layoutToken = runtime.headLayout(head);
        std::string formatToken = format.token();
        mxlRational rate{format.rateNum, format.rateDen};
        std::uint64_t index = mxlGetCurrentIndex(&rate);
        Frame422 coveredBackground;
        // Bumped whenever coveredBackground is redrawn: the GPU keeps its copy until then.
        std::uint64_t backgroundVersion = 0;
        // The output when no grain is open, and the CPU compose target.
        std::vector<std::uint8_t> packedOut;
        int cudaFailures = 0;
        int previewDiv = 0;
        // WebRTC mode: this head's picture at its mosaic size (NV12).
        std::vector<std::uint8_t> previewTile;
        // CPU backend: tile workers, images of unpacked tiles (reused), the overlay in YCbCr, the
        // row compositor and its strips.
        TaskPool tilePool(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 16u), "mv-tile" + std::to_string(head));
        std::vector<Frame422> tileImages;
        RowCompositor rowCompositor;
        int const maxStrips = static_cast<int>(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 16u)) + 1;
        std::vector<RowCompositor::Scratch> scratch(static_cast<std::size_t>(maxStrips));
        int strips = 1;
        int slowFrames = 0;
        int quickFrames = 0;
        PreparedOverlay prepared;
        std::uint64_t preparedVersion = 0;
        OutputView view = runtime.output(head);
        startHeadCounters(metrics, head);
        view.domainId = domainId;
        view.backend = "cpu";
        view.videoFlowId = videoFlow;
        view.audioFlowId = audioWriter != nullptr ? audioFlow : "";

        while (run.load())
        {
            auto const nowIndex = mxlGetCurrentIndex(&rate);
            if (nowIndex > index && nowIndex != MXL_UNDEFINED_INDEX)
            {
                // Only grains this process was to write are missed (handover: not the other's).
                std::uint64_t skipped = handover == nullptr ? nowIndex - index : 0;
                for (auto i = index; handover != nullptr && i < nowIndex && i < index + 1000; ++i)
                {
                    skipped += writesGrain(rate, i) ? 1 : 0;
                }
                if (skipped > 0)
                {
                    view.missed += skipped;
                    view.late += skipped;
                    metrics.inc("output_frames_missed_total", {{"head", std::to_string(head)}}, static_cast<double>(skipped));
                    metrics.inc("output_frames_late_total", {{"head", std::to_string(head)}}, static_cast<double>(skipped));
                }
                index = nowIndex;
            }
            auto const when = mxlIndexToTimestamp(&rate, index);
            if (mxlGetTime() + 1000000 < when)
            {
                mxlSleepUntil(when);
            }
            if (runtime.headFormat(head).token() != formatToken || runtime.headLayout(head) != layoutToken)
            {
                if (runtime.headFormat(head).token() != formatToken)
                {
                    openWriters();
                    format = runtime.headFormat(head);
                    formatToken = format.token();
                    rate = mxlRational{format.rateNum, format.rateDen};
                    index = mxlGetCurrentIndex(&rate);
                    view.videoFlowId = videoFlow;
                    view.audioFlowId = audioWriter != nullptr ? audioFlow : "";
                    view.format = formatToken;
                }
                layoutToken = runtime.headLayout(head);
                view.layout = layoutToken;
            }
            // Handover: whether this process writes this grain; else whether it draws it anyway
            // (a warm standby: into nothing) or skips it (a standby before the state, or handed over).
            headState(head).composingRate.store(packRate(rate), std::memory_order_relaxed);
            headState(head).composing.store(index, std::memory_order_relaxed);
            bool const writing = writesGrain(rate, index);
            bool const warm = !writing && handover->warms();
            if (!writing && gpuOut.isOpen() && handover->is_releasing())
            {
                // Handed over: the other one becomes the writer of the copy (taken again on abort).
                gpuOut.close();
                gpuOutRetryAt = 0;
                gpuOutDeferred = true;
                logInfo("gpu_copy_released", {{"head", std::to_string(head)}, {"flow", videoFlow}});
            }
            if (writing && gpuOutDeferred)
            {
                gpuOutDeferred = false;
                gpuOutTakeOver = true;
                gpuOutRetryAt = 1;
            }
            updateHandoverReady();
            if (!writing && !warm)
            {
                runtime.touch();
                ++index;
                continue;
            }
            auto const started = std::chrono::steady_clock::now();
            auto layout = layouts.layout(layoutToken);
            std::vector<Tile> tiles = layout ? layout->tiles : std::vector<Tile>{};
            std::sort(tiles.begin(), tiles.end(), [](Tile const& a, Tile const& b) { return a.z < b.z; });
            struct Source
            {
                // The whole tile; place.dst is the picture inside it.
                PixelRect rect;
                Placement place;
                std::shared_ptr<Frame422> frame;
                // Held until compose returns, so the device frame is not recycled under it.
                std::shared_ptr<CudaFrame const> gpu;
                std::shared_ptr<std::vector<std::uint8_t> const> v210;
                std::uint8_t const* packed = nullptr;
                std::shared_ptr<ReaderHold const> ring;
                int rowBytes = 0;
                int width = 0;
                int height = 0;
                Bob bob = Bob::Off;
            };
            std::vector<Source> sources;
            std::uint64_t shownMask = 0;
            std::uint64_t keyedMask = 0;
            for (auto const& tile : tiles)
            {
                if (tile.content == TileContent::Input && tile.input >= 1 && tile.input <= 64)
                {
                    shownMask |= 1ull << (tile.input - 1);
                    if (tile.key)
                    {
                        keyedMask |= 1ull << (tile.input - 1);
                    }
                }
            }
            shownInputs[static_cast<std::size_t>(head - 1)].store(shownMask, std::memory_order_relaxed);
            keyedInputs[static_cast<std::size_t>(head - 1)].store(keyedMask, std::memory_order_relaxed);
            std::uint64_t const frameDur = mxlIndexToTimestamp(&rate, 1);
            std::uint64_t const offset = frameDur * static_cast<std::uint64_t>(config.inputOffsetGrains);
            std::uint64_t const outputTime = when;
            std::uint64_t const target = outputTime > offset ? outputTime - offset : 0;
            std::uint64_t const holdNs = static_cast<std::uint64_t>(config.holdMs) * 1000000ull;
            for (auto const& tile : tiles)
            {
                if (tile.content != TileContent::Input)
                {
                    continue;
                }
                auto const current = snap(tile.input);
                SavedGrain const* best = nullptr;
                for (auto const& grain : current->grains)
                {
                    if (grain.origin <= target && (best == nullptr || grain.origin > best->origin))
                    {
                        best = &grain;
                    }
                }
                if (best != nullptr && target > best->origin + frameDur * 2)
                {
                    runtime.addLate(tile.input);
                    metrics.inc("input_late_grains_total", {{"input", std::to_string(tile.input)}});
                }
                // §5.3/§6.4: the last frame holds for MV_HOLD_MS, then the tile is black
                // and the overlay draws the slate.
                if (best != nullptr && target > best->origin + holdNs)
                {
                    best = nullptr;
                }
                // A grain in the writer's ring is used only while the writer cannot have lapped it.
                auto const hasPixels = [&](SavedGrain const& grain) {
                    if (grain.ring != nullptr)
                    {
                        auto const now = mxlGetTime();
                        std::uint64_t const age = now > grain.origin ? (now - grain.origin) / std::max<std::uint64_t>(1, grain.grainNs) : 0;
                        return age + 4 < grain.ringGrains;
                    }
                    return grain.packed != nullptr || grain.frame != nullptr || grain.gpu != nullptr;
                };
                if (best != nullptr && !hasPixels(*best))
                {
                    // Read while no head showed the input (alarms only), or lapped in the ring:
                    // the newest grain with pixels, else black until the reader has one (a frame
                    // or two after a layout change).
                    SavedGrain const* withPixels = nullptr;
                    for (auto const& grain : current->grains)
                    {
                        if (grain.origin <= target && hasPixels(grain) && (withPixels == nullptr || grain.origin > withPixels->origin))
                        {
                            withPixels = &grain;
                        }
                    }
                    best = withPixels;
                }
                auto const px = rectToPixels(tile.rect, format.width, format.height);
                Source source;
                source.rect = px;
                // Audio bars beside the picture take a strip of the tile (§6.2); both backends use this placement.
                source.place = best != nullptr ? placeTile(pictureRect(px, tile, format.height), best->width, best->height, tile.scale) : Placement{};
                if (best == nullptr)
                {
                    source.place.dst = px;
                }
                if (best != nullptr)
                {
                    source.frame = best->frame;
                    source.gpu = best->gpu;
                    source.v210 = best->v210;
                    source.packed = best->packed;
                    source.ring = best->ring;
                    source.rowBytes = best->rowBytes;
                    source.width = best->width;
                    source.height = best->height;
                    source.bob = best->bob;
                }
                sources.push_back(std::move(source));
            }
            if (background.width > 0 && (coveredBackground.width != format.width || coveredBackground.height != format.height))
            {
                coveredBackground.allocate(format.width, format.height, false);
                coverFrame(coveredBackground, background);
                ++backgroundVersion;
            }
            // The layout's background colour where no tile is (§6.2); MV_BACKGROUND_FILE covers it.
            Ycbcr10 const bg = toYcbcr10(parseHexColor(layout ? layout->background : std::string("#101010"), {16, 16, 16, 255}));
            auto const overlayFrame = overlayOf(head);
            bool const withOverlay = overlayFrame != nullptr && overlayFrame->width == format.width && overlayFrame->height == format.height;
            packedOut.resize(static_cast<std::size_t>(v210RowBytes(format.width)) * static_cast<std::size_t>(format.height));
            // Compose straight into the open MXL grain; packedOut only when none is open.
            mxlGrainInfo outGrain{};
            std::uint8_t* outPayload = nullptr;
            bool const grainOpen = writing && videoWriter != nullptr && mxlFlowWriterOpenGrain(videoWriter, index, &outGrain, &outPayload) == MXL_STATUS_OK &&
                                   outPayload != nullptr;
            std::uint8_t* const out = grainOpen ? outPayload : packedOut.data();
            bool cudaFrame = false;
            if (useCuda.load())
            {
                std::vector<CudaTileView> views;
                views.reserve(sources.size());
                for (auto const& source : sources)
                {
                    bool const letterbox = (source.frame != nullptr || source.gpu != nullptr) &&
                                           (source.place.dst.x != source.rect.x || source.place.dst.y != source.rect.y || source.place.dst.w != source.rect.w ||
                                               source.place.dst.h != source.rect.h);
                    if (letterbox)
                    {
                        CudaTileView bars;
                        bars.dstX = source.rect.x;
                        bars.dstY = source.rect.y;
                        bars.dstW = source.rect.w;
                        bars.dstH = source.rect.h;
                        bars.solid = true;
                        views.push_back(bars);
                    }
                    CudaTileView viewTile;
                    viewTile.dstX = source.place.dst.x;
                    viewTile.dstY = source.place.dst.y;
                    viewTile.dstW = source.place.dst.w;
                    viewTile.dstH = source.place.dst.h;
                    viewTile.srcX = source.place.srcX;
                    viewTile.srcY = source.place.srcY;
                    viewTile.srcW = source.place.srcW;
                    viewTile.srcH = source.place.srcH;
                    viewTile.bobField = static_cast<int>(source.bob);
                    if (source.frame == nullptr && source.gpu == nullptr)
                    {
                        viewTile.solid = true;
                    }
                    else
                    {
                        viewTile.srcWidth = source.width;
                        viewTile.srcHeight = source.height;
                        viewTile.frame = source.gpu.get();
                        if (source.frame != nullptr)
                        {
                            viewTile.y = source.frame->y.data();
                            viewTile.cb = source.frame->cb.data();
                            viewTile.cr = source.frame->cr.data();
                            if (source.frame->hasAlpha && !source.frame->a.empty())
                            {
                                viewTile.a = source.frame->a.data();
                            }
                        }
                    }
                    views.push_back(viewTile);
                }
                CudaComposeDesc desc;
                desc.width = format.width;
                desc.height = format.height;
                desc.bgY = bg.y;
                desc.bgCb = bg.cb;
                desc.bgCr = bg.cr;
                if (coveredBackground.width == format.width && coveredBackground.height == format.height)
                {
                    desc.backgroundY = coveredBackground.y.data();
                    desc.backgroundCb = coveredBackground.cb.data();
                    desc.backgroundCr = coveredBackground.cr.data();
                    desc.backgroundWidth = coveredBackground.width;
                    desc.backgroundHeight = coveredBackground.height;
                    desc.backgroundVersion = backgroundVersion;
                }
                desc.tiles = views.data();
                desc.tileCount = static_cast<int>(views.size());
                desc.rgba = withOverlay ? overlayFrame->rgba.data() : nullptr;
                desc.rgbaStride = format.width * 4;
                desc.rgbaVersion = withOverlay ? overlayFrame->version : 0;
                desc.overlay = withOverlay ? overlayFrame->device.get() : nullptr;
                desc.v210Out = out;
                desc.v210RowBytes = static_cast<int>(v210RowBytes(format.width));
                desc.v210OutIsGrain = grainOpen;
                // MV_GPU_FLOWS: every committed grain also goes to its slot of the head's GPU copy.
                if (writing && gpuFlows && !gpuOut.isOpen() && gpuOutRetryAt != 0 && mxlGetTime() >= gpuOutRetryAt)
                {
                    // Taking over from another process: no wait for it to let go.
                    openGpuCopy(gpuOutTakeOver ? 0 : 200'000'000ull, gpuOutTakeOver ? kGpuCopyTakeOverRetryNs : kGpuCopyRetryNs);
                    // At most 5 s of quick tries, then every 30 s as after any failure.
                    gpuOutTakeOver = gpuOutTakeOver && !gpuOut.isOpen() && ++gpuOutTakeOverTries < 50;
                }
                std::uint8_t* gpuSlot = nullptr;
                if (gpuOut.isOpen() && grainOpen && outGrain.grainSize == gpuOut.grainSize())
                {
                    gpuSlot = gpuOut.begin(index);
                }
                desc.deviceOut = gpuSlot;
                CudaComposeTiming timing;
                desc.timing = &timing;
                cudaFrame = cudaComposeFrame(desc) == CudaComposeStatus::Ok;
                if (cudaFrame)
                {
                    cudaFailures = 0;
                    // Compose has completed on the GPU (it synchronises): the slot is written.
                    if (gpuSlot != nullptr && gpuOut.commit(index))
                    {
                        ++view.gpuCopyGrains;
                        metrics.inc("output_gpu_copy_grains_total", {{"head", std::to_string(head)}});
                        metrics.observe("compose_gpu_seconds", {{"head", std::to_string(head)}, {"stage", "publish"}}, timing.publish / 1000.0);
                    }
                    std::pair<char const*, float> const stages[] = {{"background", timing.background}, {"tiles", timing.tiles}, {"overlay", timing.overlay},
                        {"pack", timing.pack}, {"download", timing.download}};
                    for (auto const& [stage, ms] : stages)
                    {
                        metrics.observe("compose_gpu_seconds", {{"head", std::to_string(head)}, {"stage", stage}}, ms / 1000.0);
                    }
                }
                else
                {
                    static std::atomic<int> logged{0};
                    if (logged.fetch_add(1) == 0)
                    {
                        logError("cuda_compose_fallback", {{"head", std::to_string(head)}});
                    }
                    // Inputs on the GPU have no CPU copy, so the CPU fallback shows them
                    // black. If CUDA keeps failing (about half a second), the inputs go
                    // back to unpacking on the CPU.
                    if (++cudaFailures >= 25 && useCuda.exchange(false))
                    {
                        logError("cuda_disabled", {{"head", std::to_string(head)}});
                    }
                }
            }
            if (!cudaFrame)
            {
                // §5.4–5.5 on the CPU: the frame as layers in z order, drawn row by row straight
                // into the output grain (src/media/compose.cpp): only what is visible, the source
                // lines each row reads, the overlay's spans. An unpacked frame (a keyed v210a
                // source, or a CUDA fallback) is scaled into its own image first, on the pool.
                auto const drawStart = std::chrono::steady_clock::now();
                ComposeFrame frame;
                frame.width = format.width;
                frame.height = format.height;
                frame.bgY = bg.y;
                frame.bgCb = bg.cb;
                frame.bgCr = bg.cr;
                if (coveredBackground.width == format.width && coveredBackground.height == format.height)
                {
                    frame.background = &coveredBackground;
                }
                if (tileImages.size() < sources.size())
                {
                    tileImages.resize(sources.size());
                }
                std::vector<std::function<void()>> jobs;
                for (std::size_t i = 0; i < sources.size(); ++i)
                {
                    auto const& source = sources[i];
                    if (source.place.dst.x != source.rect.x || source.place.dst.y != source.rect.y || source.place.dst.w != source.rect.w ||
                        source.place.dst.h != source.rect.h)
                    {
                        ComposeLayer bars;
                        bars.kind = ComposeLayer::Kind::Fill;
                        bars.dst = source.rect;
                        frame.layers.push_back(bars);
                    }
                    ComposeLayer layer;
                    if (source.packed != nullptr)
                    {
                        layer.kind = ComposeLayer::Kind::Packed;
                        layer.place = source.place;
                        layer.src = V210View{source.packed, source.rowBytes, source.width, source.height};
                        layer.bob = source.bob;
                    }
                    else if (source.frame != nullptr)
                    {
                        jobs.emplace_back([&source, &image = tileImages[i]] {
                            int const w = std::max(2, source.place.dst.w);
                            int const h = std::max(1, source.place.dst.h);
                            // A keyed source (v210a) becomes a layer with its key, laid over what is below.
                            bool const keyed = source.frame->hasAlpha && !source.frame->a.empty();
                            if (image.width != w || image.height != h || image.hasAlpha != keyed)
                            {
                                image.allocate(w, h, keyed);
                            }
                            Placement local = source.place;
                            local.dst = {0, 0, w, h};
                            scaleInto(image, local, *source.frame, source.bob);
                        });
                        layer.kind = ComposeLayer::Kind::Image;
                        layer.dst = source.place.dst;
                        layer.image = &tileImages[i];
                    }
                    else
                    {
                        layer.kind = ComposeLayer::Kind::Fill;
                        layer.dst = {source.place.dst.x, source.place.dst.y, std::max(2, source.place.dst.w), std::max(1, source.place.dst.h)};
                    }
                    frame.layers.push_back(layer);
                }
                if (!jobs.empty())
                {
                    tilePool.run(jobs);
                }
                if (withOverlay)
                {
                    // Converted by the overlay thread (or here once per version when that thread
                    // ran for CUDA); the blend is integer and skips clear pixels.
                    if (overlayFrame->prepared != nullptr)
                    {
                        frame.overlay = overlayFrame->prepared.get();
                    }
                    else
                    {
                        if (overlayFrame->version != preparedVersion)
                        {
                            prepared = prepareOverlay(overlayFrame->rgba.data(), overlayFrame->width, overlayFrame->height, overlayFrame->width * 4);
                            preparedVersion = overlayFrame->version;
                        }
                        frame.overlay = &prepared;
                    }
                }
                int const outRowBytes = static_cast<int>(v210RowBytes(format.width));
                if (rowCompositor.plan(frame))
                {
                    // One thread while a frame takes less than 70 % of the interval; strips on the
                    // tile workers only to keep up, and back to fewer once one thread would do.
                    int const height = format.height;
                    if (strips <= 1)
                    {
                        rowCompositor.draw(out, outRowBytes, 0, height, scratch[0]);
                    }
                    else
                    {
                        std::vector<std::function<void()>> bands;
                        int const step = (height + strips - 1) / strips;
                        for (int s = 0; s < strips; ++s)
                        {
                            bands.emplace_back([&, s] { rowCompositor.draw(out, outRowBytes, s * step, std::min(height, (s + 1) * step), scratch[static_cast<std::size_t>(s)]); });
                        }
                        tilePool.run(bands);
                    }
                }
                else
                {
                    composeReference(frame, out, outRowBytes);
                }
                double const drawMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - drawStart).count();
                double const intervalMs = 1000.0 * format.rateDen / std::max(1, format.rateNum);
                slowFrames = drawMs > 0.7 * intervalMs ? slowFrames + 1 : 0;
                // Strips cost CPU (wake-ups, cache): drop one when the frame would fit on one strip
                // fewer within 60 % of the interval (the time on one strip is at most wall × strips).
                quickFrames = strips > 1 && drawMs * strips < 0.6 * intervalMs * (strips - 1) ? quickFrames + 1 : 0;
                if (slowFrames >= 3 && strips < maxStrips)
                {
                    ++strips;
                    slowFrames = 0;
                    quickFrames = 0;
                }
                else if (quickFrames >= 100 && strips > 1)
                {
                    --strips;
                    quickFrames = 0;
                }
                metrics.set("compose_strips", {{"head", std::to_string(head)}}, strips);
            }
            if (warm)
            {
                // Drawn into nothing (a warm standby): the feed still describes the grain, the same
                // one the other process writes.
                feedPush(FeedTick{head, index, outputTime, layout, layoutToken, format, withOverlay});
                headState(head).warmFrames.fetch_add(1, std::memory_order_relaxed);
            }
            if (writing && videoWriter != nullptr)
            {
                if (grainOpen)
                {
                    outGrain.validSlices = outGrain.totalSlices;
                    outGrain.flags = 0;
                    mxlFlowWriterCommitGrain(videoWriter, &outGrain);
                    feedPush(FeedTick{head, index, outputTime, layout, layoutToken, format, withOverlay});
                    ++view.frames;
                    metrics.inc("output_frames_total", {{"head", std::to_string(head)}});
                }
                else
                {
                    ++view.missed;
                    metrics.inc("output_frames_missed_total", {{"head", std::to_string(head)}});
                }
            }
            int const channels = runtime.headAudioChannels(head);
            int const follow = runtime.headAudioFollow(head);
            if (writing && audioWriter != nullptr && follow >= 1 && follow <= config.maxInputs && (channels == 2 || channels == 16))
            {
                auto const& ring = *rings[static_cast<std::size_t>(follow - 1)];
                std::uint64_t const samples = std::max<std::uint64_t>(1, (48000ull * static_cast<std::uint64_t>(format.rateDen)) / static_cast<std::uint64_t>(std::max(1, format.rateNum)));
                mxlRational audioRate{48000, 1};
                std::uint64_t const end = mxlTimestampToIndex(&audioRate, target == 0 ? outputTime : target) + samples;
                std::size_t maxWrite = samples;
                mxlFlowWriterGetMaxWriteLengthSamples(audioWriter, &maxWrite);
                std::size_t const count = std::min<std::size_t>(samples, maxWrite == 0 ? samples : maxWrite);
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
                            std::fill(dst, dst + take, 0.f);
                            ring.copy(ch, (end - count) + filled, take, dst);
                            filled += take;
                        }
                    }
                    mxlFlowWriterCommitSamples(audioWriter);
                }
            }
            if (gpuOut.isOpen() && !useCuda.load())
            {
                // CUDA was turned off (25 failed frames): readers of the copy fall back to the host flow.
                gpuOut.close();
                gpuOutRetryAt = 0;
            }
            view.gpuCopy = gpuOut.isOpen() ? "publishing" : (gpuFlows && !gpuOutError.empty() ? "failed" : "off");
            auto const elapsed = std::chrono::steady_clock::now() - started;
            view.backend = cudaFrame ? "cuda" : "cpu";
            view.composeMs = std::chrono::duration<double, std::milli>(elapsed).count();
            metrics.observe("compose_seconds", {{"head", std::to_string(head)}, {"backend", view.backend}}, std::chrono::duration<double>(elapsed).count());
            if (writing)
            {
                // The grain's time runs up to the next one's: in the handover's index, that is.
                headWrote(head, handoverIndexOf(rate, index + 1) - 1);
            }
            auto const after = mxlGetTime();
            if (writing && after > mxlIndexToTimestamp(&rate, index + 1))
            {
                ++view.late;
                metrics.inc("output_frames_late_total", {{"head", std::to_string(head)}});
            }
            runtime.setOutput(view);
            runtime.touch();
            if (writing && config.previewFps > 0 && ++previewDiv >= std::max(1, format.rateNum / std::max(1, format.rateDen) / std::max(1, config.previewFps)))
            {
                previewDiv = 0;
                auto const previewStart = std::chrono::steady_clock::now();
                if (mosaic != nullptr)
                {
                    // WebRTC (§8.4): the head scaled into its place of the mosaic, on the GPU when it
                    // composed there; the publisher thread encodes the mosaic. No JPEG.
                    auto const region = mosaicRegion(head, config.outputs, format);
                    previewTile.resize(static_cast<std::size_t>(region.w) * static_cast<std::size_t>(region.h) * 3 / 2);
                    bool tile = !cudaFrame;
                    if (cudaFrame)
                    {
                        float gpuMs = 0;
                        tile = cudaPreviewTile(region.w, region.h, previewTile.data(), &gpuMs);
                        if (tile)
                        {
                            metrics.observe("compose_gpu_seconds", {{"head", std::to_string(head)}, {"stage", "preview"}}, gpuMs / 1000.0);
                        }
                    }
                    else
                    {
                        // From the packed output; in bands on the tile workers (one thread took about
                        // 30 ms for a 1080p head from the planar canvas of 1.4.6).
                        V210View const picture{out, static_cast<int>(v210RowBytes(format.width)), format.width, format.height};
                        std::vector<std::function<void()>> bands;
                        int const rows = region.h / 2;
                        int const step = std::max(1, (rows + 7) / 8);
                        for (int row = 0; row < rows; row += step)
                        {
                            bands.emplace_back([&picture, &previewTile, region, row, step] {
                                scaleV210ToNv12(picture, region.w, region.h, previewTile.data(), row, row + step);
                            });
                        }
                        tilePool.run(bands);
                    }
                    if (tile)
                    {
                        mosaic->put(head, format, previewTile.data());
                    }
                }
                else
                {
                    // Both backends sample the written grain at preview size (the same samples as the
                    // planar canvas of 1.4.6); a full unpack of the output made frames late.
                    runtime.setPreview(head, encodePreviewJpeg(out, static_cast<int>(v210RowBytes(format.width)), format.width, format.height, config.previewWidth, 60));
                }
                metrics.observe("preview_seconds", {{"head", std::to_string(head)}},
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - previewStart).count());
            }
            ++index;
        }
        if (videoWriter != nullptr)
        {
            cudaReleaseHostMemory();
            mxlReleaseFlowWriter(instance, videoWriter);
        }
        if (audioWriter != nullptr)
        {
            mxlReleaseFlowWriter(instance, audioWriter);
        }
        mxlDestroyInstance(instance);
    }

    void openTsl()
    {
        if (!config.tslEnable)
        {
            return;
        }
        tslUdp = ::socket(AF_INET, SOCK_DGRAM, 0);
        tslListen = ::socket(AF_INET, SOCK_STREAM, 0);
        if (tslUdp < 0 || tslListen < 0)
        {
            throw std::runtime_error("TSL socket failed");
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<std::uint16_t>(config.tslUdpPort));
        if (::bind(tslUdp, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
        {
            throw std::runtime_error("TSL UDP bind failed on port " + std::to_string(config.tslUdpPort));
        }
        int one = 1;
        ::setsockopt(tslListen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        addr.sin_port = htons(static_cast<std::uint16_t>(config.tslTcpPort));
        if (::bind(tslListen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
        {
            throw std::runtime_error("TSL TCP bind failed on port " + std::to_string(config.tslTcpPort));
        }
        if (::listen(tslListen, 8) != 0)
        {
            throw std::runtime_error("TSL TCP listen failed on port " + std::to_string(config.tslTcpPort));
        }
    }

    void persistRoutes()
    {
        // A standby and a function that handed over: routes.json is the other one's.
        if (loadingRoutes || config.stateDir.empty() || (handover != nullptr && !handover->owns_state()))
        {
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(config.stateDir, ec);
        std::ostringstream out;
        out << "{\"routes\":[";
        bool first = true;
        auto write = [&](int input, bool video, Route const& route) {
            if (!route.enable && route.domainId.empty() && route.flowId.empty() && route.senderId.empty())
            {
                return;
            }
            if (!first)
            {
                out << ',';
            }
            first = false;
            out << "{\"input\":" << input << ",\"video\":" << (video ? "true" : "false") << ",\"enable\":" << (route.enable ? "true" : "false")
                << ",\"domain_id\":\"" << jsonEscape(route.domainId) << "\",\"flow_id\":\"" << jsonEscape(route.flowId) << "\",\"sender_id\":\""
                << jsonEscape(route.senderId) << "\"}";
        };
        for (int input = 1; input <= config.maxInputs; ++input)
        {
            write(input, true, videoRoutes[static_cast<std::size_t>(input - 1)]);
            write(input, false, audioRoutes[static_cast<std::size_t>(input - 1)]);
        }
        out << "]}";
        auto const path = std::filesystem::path(config.stateDir) / "routes.json";
        auto const tmp = path.string() + ".tmp";
        std::ofstream file(tmp, std::ios::trunc);
        if (!file)
        {
            return;
        }
        file << out.str();
        file.close();
        std::filesystem::rename(tmp, path, ec);
    }

    void loadRoutes()
    {
        auto const path = std::filesystem::path(config.stateDir) / "routes.json";
        std::ifstream in(path);
        if (!in)
        {
            return;
        }
        std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::string error;
        auto const root = json::parse(body, error);
        if (!error.empty() || !root.is<picojson::object>())
        {
            return;
        }
        auto const routes = root.get<picojson::object>().find("routes");
        if (routes == root.get<picojson::object>().end() || !routes->second.is<picojson::array>())
        {
            return;
        }
        loadingRoutes = true;
        for (auto const& item : routes->second.get<picojson::array>())
        {
            if (!item.is<picojson::object>())
            {
                continue;
            }
            auto const& obj = item.get<picojson::object>();
            auto num = [&](char const* key) {
                auto const it = obj.find(key);
                return it != obj.end() && it->second.is<double>() ? static_cast<int>(it->second.get<double>()) : 0;
            };
            auto flag = [&](char const* key) {
                auto const it = obj.find(key);
                return it != obj.end() && it->second.is<bool>() && it->second.get<bool>();
            };
            auto str = [&](char const* key) {
                auto const it = obj.find(key);
                return it != obj.end() && it->second.is<std::string>() ? it->second.get<std::string>() : std::string{};
            };
            int const input = num("input");
            if (input < 1 || input > config.maxInputs)
            {
                continue;
            }
            auto& route = flag("video") ? videoRoutes[static_cast<std::size_t>(input - 1)] : audioRoutes[static_cast<std::size_t>(input - 1)];
            route.enable = flag("enable");
            route.domainId = str("domain_id");
            route.flowId = str("flow_id");
            route.senderId = str("sender_id");
        }
        loadingRoutes = false;
    }

    void tslMain()
    {
        auto apply = [&](TslMessage const& message, char const* transport) {
            if (!message.error.empty())
            {
                return;
            }
            metrics.inc("tsl_messages_total", {{"transport", transport}});
            for (auto const& display : message.displays)
            {
                if (config.tslScreen >= 0 && display.screen != config.tslScreen)
                {
                    continue;
                }
                int const input = inputForDisplay(config.tslMap, display.index);
                if (input >= 1 && input <= config.maxInputs)
                {
                    runtime.setTally(input, display);
                }
            }
        };
        struct TslClient
        {
            int fd = -1;
            std::vector<std::uint8_t> buffer;
        };
        std::vector<TslClient> clients;
        while (run.load())
        {
            fd_set fds;
            FD_ZERO(&fds);
            int maxFd = -1;
            if (tslUdp >= 0)
            {
                FD_SET(tslUdp, &fds);
                maxFd = std::max(maxFd, tslUdp);
            }
            if (tslListen >= 0)
            {
                FD_SET(tslListen, &fds);
                maxFd = std::max(maxFd, tslListen);
            }
            std::vector<int> watched;
            watched.reserve(clients.size());
            for (auto const& client : clients)
            {
                FD_SET(client.fd, &fds);
                watched.push_back(client.fd);
                maxFd = std::max(maxFd, client.fd);
            }
            if (maxFd < 0)
            {
                break;
            }
            timeval tv{};
            tv.tv_usec = 200000;
            if (::select(maxFd + 1, &fds, nullptr, nullptr, &tv) <= 0)
            {
                continue;
            }
            if (tslUdp >= 0 && FD_ISSET(tslUdp, &fds))
            {
                std::uint8_t buffer[2048];
                auto const n = ::recv(tslUdp, buffer, sizeof(buffer), 0);
                if (n > 0)
                {
                    bool ok = true;
                    auto const body = unwrapDle(buffer, static_cast<std::size_t>(n), ok);
                    if (ok && body.size() >= 6 && (body.size() < 18 || body[0] != 0 || config.tslV31 == false || body.size() != 18))
                    {
                        apply(parseTsl5(body.data(), body.size()), "udp");
                    }
                    if (config.tslV31 && n >= 18)
                    {
                        apply(parseTsl31(buffer, static_cast<std::size_t>(n)), "udp");
                    }
                }
            }
            if (tslListen >= 0 && FD_ISSET(tslListen, &fds))
            {
                int const client = ::accept(tslListen, nullptr, nullptr);
                if (client >= 0)
                {
                    if (static_cast<int>(clients.size()) >= 8)
                    {
                        ::close(client);
                    }
                    else
                    {
                        clients.push_back(TslClient{client, {}});
                    }
                }
            }
            for (std::size_t i = 0; i < clients.size();)
            {
                if (std::find(watched.begin(), watched.end(), clients[i].fd) == watched.end() || !FD_ISSET(clients[i].fd, &fds))
                {
                    ++i;
                    continue;
                }
                std::uint8_t chunk[2048];
                auto const n = ::recv(clients[i].fd, chunk, sizeof(chunk), 0);
                if (n <= 0)
                {
                    ::close(clients[i].fd);
                    clients.erase(clients.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                auto& buffer = clients[i].buffer;
                buffer.insert(buffer.end(), chunk, chunk + n);
                if (buffer.size() > 1024 * 1024)
                {
                    buffer.clear();
                }
                for (auto const& body : pullTslFrames(buffer))
                {
                    apply(parseTsl5(body.data(), body.size()), "tcp");
                }
                ++i;
            }
        }
        for (auto const& client : clients)
        {
            ::close(client.fd);
        }
        if (tslUdp >= 0)
        {
            ::close(tslUdp);
        }
        if (tslListen >= 0)
        {
            ::close(tslListen);
        }
    }
};

Engine::Engine(Config config, RuntimeModel& runtime, LayoutBookStore& layouts, Metrics& metrics, ImageStore& images)
    : impl_(new Impl(std::move(config), runtime, layouts, metrics, images))
{
}

Engine::~Engine()
{
    stop();
    delete impl_;
}

void Engine::start()
{
    impl_->ensureDomain();
    impl_->openTsl();
    impl_->loadRoutes();
    if (!impl_->config.backgroundFile.empty())
    {
        loadImageFile(impl_->config.backgroundFile, impl_->background);
    }
    if (impl_->config.backend != "cpu")
    {
        impl_->useCuda = cudaRuntimeAvailable();
    }
    if (impl_->config.backend == "cuda" && !impl_->useCuda)
    {
        throw std::runtime_error("MV_BACKEND=cuda but no CUDA device is visible");
    }
    impl_->runtime.setGpu(cudaSupportCompiled(), cudaDeviceCount());
    // Livemotion 1.5.1-lm.3: GPU copies of flows only on the CUDA backend with libmxl-gpu built in.
    impl_->gpuFlows = impl_->config.gpuFlows == "auto" && impl_->useCuda.load() && gpuFlowsCompiled();
    impl_->runtime.setGpuFlows(impl_->gpuFlows);
    logInfo("gpu_flows", {{"mode", impl_->config.gpuFlows}, {"active", impl_->gpuFlows ? "true" : "false"},
                             {"reason", impl_->gpuFlows                    ? "cuda backend, libmxl-gpu"
                                        : impl_->config.gpuFlows == "off" ? "MV_GPU_FLOWS=off"
                                        : !impl_->useCuda.load()          ? "cpu backend"
                                                                          : "built without libmxl-gpu"}});
    impl_->metrics.set("info", {{"version", MV_VERSION}, {"mxl_revision", MV_MXL_REVISION}, {"backend", impl_->useCuda ? "cuda" : "cpu"}}, 1);
    impl_->metrics.set("gpu_memory_bytes", {}, 0);
    sampleGpuMemory();
    {
        auto const format = impl_->runtime.headFormat(1);
        impl_->setHandoverRate(format.rateNum, format.rateDen);
    }
    impl_->run.store(true);
    impl_->runtime.touch();
    for (int input = 1; input <= impl_->config.maxInputs; ++input)
    {
        impl_->threads.emplace_back([this, input] {
            nameThread("mv-in" + std::to_string(input));
            impl_->readerMain(input);
        });
        impl_->threads.emplace_back([this, input] {
            nameThread("mv-aud" + std::to_string(input));
            impl_->audioMain(input);
        });
    }
    if (impl_->config.nmosEnable && !impl_->config.nmosQueryAddress.empty())
    {
        impl_->threads.emplace_back([this] { impl_->labelMain(); });
    }
    impl_->overlays.assign(static_cast<std::size_t>(impl_->config.outputs), nullptr);
    for (int head = 1; head <= impl_->config.outputs; ++head)
    {
        impl_->threads.emplace_back([this, head] {
            nameThread("mv-ovl" + std::to_string(head));
            impl_->overlayMain(head);
        });
        logInfo("head_overlay", {{"head", std::to_string(head)}, {"overlay", impl_->runtime.headOverlayBurned(head) ? "burned" : "none"}});
        impl_->threads.emplace_back([this, head] {
            nameThread("mv-head" + std::to_string(head));
            impl_->headMain(head);
        });
    }
    if (impl_->config.tslEnable)
    {
        impl_->threads.emplace_back([this] { impl_->tslMain(); });
    }
    impl_->threads.emplace_back([this] { impl_->feedMain(); });
}

void Engine::setFeedSink(std::function<void(int head, std::string const& data, bool binary)> sink)
{
    impl_->feedSink = std::move(sink);
}

std::string Engine::feedWelcome(int head) const
{
    std::vector<std::string> messages{feedHelloJson(head, impl_->runtime.headFormat(head))};
    std::lock_guard lock{impl_->feedWelcomeMu};
    for (auto const* stored : {&impl_->feedLayoutMsg, &impl_->feedStateMsg})
    {
        if (auto const it = stored->find(head); it != stored->end())
        {
            messages.push_back(it->second);
        }
    }
    return feedWelcomeJson(messages);
}

void Engine::stop()
{
    if (impl_ == nullptr || !impl_->run.exchange(false))
    {
        if (impl_ != nullptr)
        {
            for (auto& thread : impl_->threads)
            {
                if (thread.joinable())
                {
                    thread.join();
                }
            }
            impl_->threads.clear();
        }
        return;
    }
    for (auto& thread : impl_->threads)
    {
        if (thread.joinable())
        {
            thread.join();
        }
    }
    impl_->threads.clear();
}

void Engine::setRoute(int input, bool video, bool enable, std::string domainId, std::string flowId, std::string senderId)
{
    if (input < 1 || input > impl_->config.maxInputs)
    {
        return;
    }
    std::lock_guard lock{impl_->routeMu};
    auto& route = video ? impl_->videoRoutes[static_cast<std::size_t>(input - 1)] : impl_->audioRoutes[static_cast<std::size_t>(input - 1)];
    route.enable = enable;
    route.domainId = std::move(domainId);
    route.flowId = std::move(flowId);
    route.senderId = std::move(senderId);
    impl_->metrics.inc("nmos_activations_total", {{"input", std::to_string(input)}, {"kind", video ? "video" : "audio"}});
    impl_->persistRoutes();
}

std::vector<RouteState> Engine::routes() const
{
    std::vector<RouteState> out;
    std::lock_guard lock{impl_->routeMu};
    for (int i = 1; i <= impl_->config.maxInputs; ++i)
    {
        for (bool video : {true, false})
        {
            auto const& route = video ? impl_->videoRoutes[static_cast<std::size_t>(i - 1)] : impl_->audioRoutes[static_cast<std::size_t>(i - 1)];
            if (route.enable || !route.flowId.empty())
            {
                out.push_back(RouteState{i, video, route.enable, route.domainId, route.flowId, route.senderId});
            }
        }
    }
    return out;
}

void Engine::setHandover(mxl_handover::Handover* handover)
{
    impl_->handover = handover;
}

std::uint64_t Engine::handoverIndex() const
{
    // Head 1's grain in its own rate (its format may run at another rate than the handover's).
    if (auto const composing = impl_->headState(1).composing.load(); composing != 0)
    {
        return impl_->handoverIndexOf(Impl::unpackRate(impl_->headState(1).composingRate.load()), composing);
    }
    auto const rate = impl_->handoverRate();
    return mxlGetCurrentIndex(&rate);
}

std::pair<std::uint32_t, std::uint32_t> Engine::handoverRate() const
{
    auto const rate = impl_->handoverRate();
    return {static_cast<std::uint32_t>(rate.numerator), static_cast<std::uint32_t>(rate.denominator)};
}

void Engine::setHandoverRate(std::uint32_t numerator, std::uint32_t denominator)
{
    impl_->setHandoverRate(numerator, denominator);
}

void Engine::handoverWarmUp()
{
    for (int head = 1; head <= impl_->config.outputs; ++head)
    {
        impl_->headState(head).warmFrames.store(0);
    }
    impl_->warmUpSinceMs.store(Impl::steadyMs());
    impl_->warmUp.fetch_add(1);
}

std::vector<SenderLabelState> Engine::senderLabels() const
{
    std::vector<SenderLabelState> out;
    std::lock_guard lock{impl_->labelMu};
    for (std::size_t i = 0; i < impl_->senderLabels.size(); ++i)
    {
        auto const& entry = impl_->senderLabels[i];
        if (!entry.key.empty())
        {
            out.push_back(SenderLabelState{static_cast<int>(i) + 1, entry.key, entry.label});
        }
    }
    return out;
}

void Engine::setSenderLabels(std::vector<SenderLabelState> const& labels)
{
    std::lock_guard lock{impl_->labelMu};
    for (auto const& entry : labels)
    {
        if (entry.input >= 1 && entry.input <= impl_->config.maxInputs && !entry.key.empty())
        {
            impl_->senderLabels[static_cast<std::size_t>(entry.input - 1)] = {entry.key, entry.label};
        }
    }
}

void Engine::saveRoutes()
{
    std::lock_guard lock{impl_->routeMu};
    impl_->persistRoutes();
}

void Engine::removeOwnDomain()
{
    if (impl_ == nullptr || impl_->config.outputDomainDir.empty() || isMirrorDomain(impl_->config.outputDomainDir))
    {
        return;
    }
    std::error_code ec;
    auto const output = std::filesystem::weakly_canonical(impl_->config.outputDomainDir, ec);
    auto const scan = std::filesystem::weakly_canonical(impl_->config.scanPath, ec);
    if (!output.empty() && output == scan)
    {
        logError("domain_cleanup_refused", {{"path", impl_->config.outputDomainDir}});
        return;
    }
    std::filesystem::remove_all(impl_->config.outputDomainDir, ec);
    if (ec)
    {
        logError("domain_cleanup_failed", {{"path", impl_->config.outputDomainDir}, {"error", ec.message()}});
    }
}

std::string Engine::domainId() const
{
    return impl_->domainId;
}

void Engine::setFlowCallback(std::function<void(int, std::string const&, std::string const&, VideoFormat const&)> callback)
{
    impl_->onFlow = std::move(callback);
}

void Engine::setPreviewMosaic(PreviewMosaic* mosaic)
{
    impl_->mosaic = mosaic;
}

bool Engine::usesCuda() const
{
    return impl_->useCuda.load();
}

void Engine::sampleGpuMemory()
{
    if (!impl_->useCuda.load())
    {
        return;
    }
    // cudaMemGetInfo is an RM control (NV2080_CTRL_CMD_FB_GET_INFO_V2) that takes the driver's
    // API and GPU locks; behind a stuck GSP RPC it blocks for seconds. Never on a head thread.
    std::uint64_t freeBytes = 0;
    std::uint64_t totalBytes = 0;
    cudaDeviceMemory(&freeBytes, &totalBytes);
    impl_->metrics.set("gpu_memory_bytes", {}, totalBytes >= freeBytes ? static_cast<double>(totalBytes - freeBytes) : 0);
}
} // namespace mv

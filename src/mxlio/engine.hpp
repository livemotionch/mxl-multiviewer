#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "app/runtime.hpp"
#include "config/config.hpp"
#include "layout/book.hpp"
#include "media/imagestore.hpp"
#include "media/preview.hpp"
#include "ops/metrics.hpp"

namespace mv
{
// One input route as restored from routes.json or set over IS-05.
struct RouteState
{
    int input = 0;
    bool video = true;
    bool enable = false;
    std::string domainId;
    std::string flowId;
    std::string senderId;
};

// The registry label of an input's routed sender (the caption of its tiles) and the key it
// belongs to: the sender id, or "flow:<id>" (labelMain).
struct SenderLabelState
{
    int input = 1;
    std::string key;
    std::string label;

    bool operator==(SenderLabelState const&) const = default;
};
}

namespace mxl_handover
{
class Handover;
}

namespace mv
{
class Engine
{
public:
    Engine(Config config, RuntimeModel& runtime, LayoutBookStore& layouts, Metrics& metrics, ImageStore& images);
    ~Engine();

    void start();
    void stop();
    // Deletes this process's output domain directory. Refuses the scan root and mirror domains.
    void removeOwnDomain();
    void setRoute(int input, bool video, bool enable, std::string domainId, std::string flowId, std::string senderId);
    [[nodiscard]] std::string domainId() const;
    // Routes that are enabled or name a flow (a copy, taken under the route lock).
    [[nodiscard]] std::vector<RouteState> routes() const;
    void setFlowCallback(std::function<void(int head, std::string const& videoFlow, std::string const& audioFlow, VideoFormat const& format)> callback);
    // MV_PREVIEW_MODE=webrtc (§8.4): the heads put their picture into `mosaic` instead of encoding a JPEG.
    // Set before start(); the mosaic outlives the engine.
    void setPreviewMosaic(PreviewMosaic* mosaic);
    // True after start() when the heads compose on the GPU.
    [[nodiscard]] bool usesCuda() const;
    // Updates gpu_memory_bytes (cudaMemGetInfo). The caller rate-limits it (main loop: every 30 s);
    // start() samples once. No-op on the CPU backend.
    void sampleGpuMemory();
    // Head feed (§6.5): every message of a watched head goes to sink (set before start());
    // feedWelcome(h) is the hello and the newest layout and state of head h for a new client.
    void setFeedSink(std::function<void(int head, std::string const& data, bool binary)> sink);
    [[nodiscard]] std::string feedWelcome(int head) const;

    // Livemotion, updates without interruption (src/app/handover.hpp). Set before start(): each
    // head writes the grains `handover` says (in head 1's grain index), draws the others while it
    // warms (into nothing: no grain, no GPU copy, no preview) and tells it when it is ready. A
    // standby and a function that handed over don't save routes.json. Null: always writes.
    void setHandover(mxl_handover::Handover* handover);
    // The grain head 1 is at, in the handover's index (its rate: handoverRate()).
    [[nodiscard]] std::uint64_t handoverIndex() const;
    // The handover's grain rate: head 1's configured rate (what head 1 started with), not the
    // format it runs now; a standby takes the old process's with the snapshot (setHandoverRate,
    // before it writes), so both count the same grains whatever formats the heads run at.
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> handoverRate() const;
    void setHandoverRate(std::uint32_t numerator, std::uint32_t denominator);
    // The state is in: ready once every head drew warm frames and its overlay since now.
    void handoverWarmUp();
    // Sender labels of the routed inputs, and the same set again (a standby taking over).
    [[nodiscard]] std::vector<SenderLabelState> senderLabels() const;
    void setSenderLabels(std::vector<SenderLabelState> const& labels);
    // Writes routes.json now (a standby that took over).
    void saveRoutes();

private:
    struct Impl;
    Impl* impl_;
};
} // namespace mv

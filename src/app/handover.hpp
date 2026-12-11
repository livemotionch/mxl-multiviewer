#pragma once

// Updates without interruption (Livemotion; lm-mxl-stack docs/function-handover.md): the
// multiviewer's side of mxl-handover (third_party/mxl_handover). The state machine, the routes
// under /api/v1/handover and the control guard are the header's; what is the multiviewer's is
// here: the snapshot a frozen multiviewer hands over (its layout book, what each head shows and
// how, the tally, the sender labels, its IS-05 connections) and loading that into a standby.
// The engine asks Handover::writes per grain and draws the frames it doesn't write while
// Handover::warms (src/mxlio/engine.cpp).

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <mxl_handover/mxl_handover.hpp>

#include "app/runtime.hpp"
#include "config/config.hpp"
#include "layout/book.hpp"
#include "mxlio/engine.hpp"

namespace mv
{
// What a head shows and how (PUT /api/v1/outputs/{h}).
struct HandoverHead
{
    int head = 1;
    std::string layout;
    std::string overlay = "burned";
    int audioFollow = 1;
    int audioChannels = 2;
    std::string format;

    bool operator==(HandoverHead const&) const = default;
};

// The registry label of an input's routed sender (the caption of its tiles).
using HandoverLabel = SenderLabelState;

struct HandoverInputTally
{
    int input = 1;
    TallyHold tally;

    bool operator==(HandoverInputTally const&) const = default;
};

// What a frozen multiviewer hands to the standby: everything that shapes the heads' pixels
// beyond the inputs' grains (which the standby reads itself).
struct MultiviewerSnapshot
{
    std::string version;
    // The handover's grain rate there (the rate of its `index`, head 1's configured rate);
    // 0/0 from a version before 1.5.1-lm.5 (then this process's own, from the same settings).
    std::uint32_t rateNum = 0;
    std::uint32_t rateDen = 0;
    // The layout book (layouts.json), JSON text.
    std::string layouts;
    std::vector<HandoverHead> heads;
    std::vector<HandoverInputTally> tally;
    std::vector<HandoverLabel> labels;
    // The video and audio routes (IS-05 connections of the MXL receivers).
    std::vector<RouteState> routes;
    // The IS-05 connections of the IS-07 tally receivers (NmosNode::tallyConnections), JSON text.
    std::string tallyConnections = "[]";
};

std::string snapshotJson(MultiviewerSnapshot const& snapshot);
// The error, or nullopt when `json` is a snapshot.
std::optional<std::string> parseSnapshot(std::string const& json, MultiviewerSnapshot& out);

// The parts of the process the snapshot is taken from and loaded into (main.cpp wires the
// engine and the NMOS node in; tests fake them).
struct HandoverHooks
{
    // The grain head 1 is at (the handover's grain index) and the rate that index counts in.
    std::function<std::uint64_t()> grainIndex;
    std::function<std::pair<std::uint32_t, std::uint32_t>()> grainRate;
    // Takes the old process's handover rate (a standby, before it writes).
    std::function<void(std::uint32_t numerator, std::uint32_t denominator)> setGrainRate;
    std::function<std::vector<RouteState>()> routes;
    // Sets a route (engine and the receiver's IS-05 documents), without saving it.
    std::function<void(RouteState const&)> applyRoute;
    std::function<std::vector<HandoverLabel>()> labels;
    std::function<void(std::vector<HandoverLabel> const&)> setLabels;
    std::function<std::string()> tallyConnections;
    // Activates the tally receivers as `json` has them; the warnings.
    std::function<std::vector<std::string>(std::string const& json)> restoreTallyConnections;
    // The state is in: draw every frame from now (the engine counts its warm frames from here).
    std::function<void()> warmUp;
    std::function<void()> registerNmos;
};

// The multiviewer as an mxl-handover function.
class MultiviewerFunction final : public mxl_handover::Function
{
public:
    // `control`: the lock every control request takes (main.cpp's HTTP handler).
    MultiviewerFunction(Config const& config, RuntimeModel& runtime, LayoutBookStore& layouts, std::mutex& control, HandoverHooks hooks);

    [[nodiscard]] std::string version() const override;
    [[nodiscard]] std::uint64_t grain_index() const override;
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> grain_rate() const override;
    // Nothing of a multiviewer moves the way a transition does: a layout or tally change is
    // applied at one grain. Animated GIFs and clocks run on the grain's time on both sides.
    [[nodiscard]] bool busy() const override { return false; }
    std::optional<std::string> snapshot(std::function<void()> const& freeze, mxl_handover::Busy& busy) override;
    mxl_handover::Loaded load(std::string const& snapshot) override;
    void register_nmos() override;

    // The state as it is now (what snapshot() answers, without the freeze).
    [[nodiscard]] MultiviewerSnapshot capture() const;

private:
    Config const& config_;
    RuntimeModel& runtime_;
    LayoutBookStore& layouts_;
    std::mutex& control_;
    HandoverHooks hooks_;
};
} // namespace mv

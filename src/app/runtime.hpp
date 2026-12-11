#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "config/config.hpp"
#include "control/tsl.hpp"

namespace mv
{
struct LegView
{
    bool enable = false;
    std::string domainId;
    std::string flowId;
    std::string senderId;
    std::string state = "not_routed";
    std::string reason;
    std::string format;
    std::string label;
    int width = 0;
    int height = 0;
    int rateNum = 0;
    int rateDen = 1;
    int channels = 0;
    bool interlaced = false;
    std::uint64_t grains = 0;
    std::uint64_t late = 0;
    std::uint64_t resyncs = 0;
    double latencyMs = 0;
    // Livemotion 1.5.1-lm.3 (MV_GPU_FLOWS, video only): the flow's GPU copy, "off" (not asked
    // for), "reading" (the last grain came from it) or "waiting" (asked for, the last grain came
    // from the host); device frames taken from it
    // and uploaded from the host grain instead (CUDA backend).
    std::string gpuCopy = "off";
    std::uint64_t gpuCopyFrames = 0;
    std::uint64_t hostFrames = 0;
};

// Index into InputView::alarmSinceMs, in the order of the alarm names (§6.3).
enum AlarmIndex : std::size_t
{
    kAlarmNoSignal = 0,
    kAlarmBlack,
    kAlarmFreeze,
    kAlarmSilence,
    kAlarmClip,
    kAlarmFormat,
    kAlarmCount
};

struct InputView
{
    int index = 1;
    LegView video;
    LegView audio;
    std::array<double, 16> ppmDbfs{};
    std::array<double, 16> holdDbfs{};
    std::array<double, 16> rmsDbfs{};
    std::array<bool, 16> clip{};
    bool alarmNoSignal = false;
    bool alarmBlack = false;
    bool alarmFreeze = false;
    bool alarmSilence = false;
    bool alarmClip = false;
    bool alarmFormat = false;
    // Wall-clock milliseconds since the Unix epoch when each alarm became active, 0 when it is not.
    std::array<std::int64_t, kAlarmCount> alarmSinceMs{};
    // TSL (§7): the label text, the border colour (text, else RH, else LH), and the three
    // tally fields as received. 0 off, 1 red, 2 green, 3 amber.
    std::string tslText;
    int tally = 0;
    int tslLh = 0;
    int tslRh = 0;
    int tslTextTally = 0;
    // Livemotion: the tally the lamps show, by where it comes from (§7): IS-07 receivers
    // while either is activated (TSL and PUT /api/v1/tally are then ignored for the input),
    // else TSL or PUT. `tallyLink` is the IS-07 link: "ok", "lost" (lamps off, TALLY LOST)
    // or "none" (not activated). `tallyPath`: "is07", "tsl", "api" or "none".
    bool tallyProgram = false;
    bool tallyPreview = false;
    std::string tallyLink = "none";
    std::string tallyPath = "none";
    // Per IS-07 receiver (0 Program, 1 Preview): activated, value, link lost.
    std::array<bool, 2> is07Active{};
    std::array<bool, 2> is07Value{};
    std::array<bool, 2> is07Lost{};
};

// `"tally_state": {...}` of an input (§8.2).
std::string tallyStateJson(InputView const& view);

// Livemotion (handover): what an input's tally is, by where it came from: the TSL label text,
// the colours TSL or PUT /api/v1/tally set (`path` "tsl", "api" or "none"), and per IS-07
// receiver (0 Program, 1 Preview) activated, value and link lost.
struct TallyHold
{
    std::string text;
    int lh = 0;
    int rh = 0;
    int textTally = 0;
    std::string path = "none";
    std::array<bool, 2> is07Active{};
    std::array<bool, 2> is07Value{};
    std::array<bool, 2> is07Lost{};

    bool operator==(TallyHold const&) const = default;
};

struct OutputView
{
    int index = 1;
    std::string format;
    std::string layout;
    std::string backend = "cpu";
    std::string videoFlowId;
    std::string audioFlowId;
    std::string domainId;
    std::uint64_t frames = 0;
    std::uint64_t late = 0;
    std::uint64_t missed = 0;
    double composeMs = 0;
    int audioFollow = 1;
    int audioChannels = 2;
    // §6.5: "burned" draws the overlay into the head's picture; "none" composes the tiles only
    // and a browser draws the overlay from the head's feed.
    std::string overlay = "burned";
    // Feed clients of this head (/api/v1/outputs/{h}/feed).
    int feedClients = 0;
    // Livemotion 1.5.1-lm.3 (MV_GPU_FLOWS): the head's video as a GPU copy, "off", "publishing" or
    // "failed" (could not become its writer; retried), and the grains published there.
    std::string gpuCopy = "off";
    std::uint64_t gpuCopyGrains = 0;
};

class RuntimeModel
{
public:
    explicit RuntimeModel(Config const& config);

    // The video reader owns `video` and the no-signal, black, freeze, and format alarms;
    // the audio reader owns `audio`, the meters, and the silence and clip alarms.
    void setInputVideo(InputView const& view);
    void setInputAudio(InputView const& view);
    // TSL: the label text always; the colours unless IS-07 drives the input.
    void setTally(int input, TallyUpdate const& update);
    // One IS-07 tally receiver of an input changed (value or link; `active` false: it was
    // deactivated). Program is the right lamp red, Preview the left lamp green; lost or
    // deactivated is off.
    void setIs07Tally(int input, bool program, bool active, bool value, bool lost);
    void addLate(int input);
    void setOutput(OutputView view);
    void setPreview(int head, std::string jpeg);
    void setNmosUp(bool up);
    void setGpu(bool compiled, int devices);
    // MV_GPU_FLOWS: whether GPU copies of flows are used (auto, CUDA backend, libmxl-gpu built in).
    void setGpuFlows(bool active);
    void touch();

    [[nodiscard]] std::vector<InputView> inputs() const;
    [[nodiscard]] std::vector<OutputView> outputs() const;
    [[nodiscard]] OutputView output(int index) const;
    [[nodiscard]] std::string preview(int head) const;
    [[nodiscard]] bool nmosUp() const;
    [[nodiscard]] bool cudaCompiled() const;
    [[nodiscard]] int cudaDevices() const;
    [[nodiscard]] bool gpuFlowsActive() const;
    [[nodiscard]] std::uint64_t heartbeatNs() const;
    void setHeadLayout(int index, std::string layout);
    void setHeadFormat(int index, VideoFormat format);
    void setHeadAudio(int index, int follow, int channels);
    void setHeadOverlay(int index, std::string overlay);
    void setFeedClients(int index, int clients);
    // Only the colours of the TSL state (§7, PUT /api/v1/tally): the label text stays.
    // False (nothing changes) while IS-07 drives the input.
    bool setTallyColours(int input, int lh, int rh, int text);
    // Livemotion (handover): an input's tally as it is, and the same set again on another
    // process (the lamps, border and caption as the running one draws them).
    [[nodiscard]] TallyHold tallyHold(int input) const;
    void restoreTally(int input, TallyHold const& hold);
    [[nodiscard]] std::string headLayout(int index) const;
    [[nodiscard]] VideoFormat headFormat(int index) const;
    [[nodiscard]] int headAudioFollow(int index) const;
    [[nodiscard]] int headAudioChannels(int index) const;
    [[nodiscard]] bool headOverlayBurned(int index) const;
    [[nodiscard]] int feedClients(int index) const;

private:
    mutable std::mutex mutex_;
    std::vector<InputView> inputs_;
    std::vector<OutputView> outputs_;
    std::vector<VideoFormat> formats_;
    std::vector<std::string> previews_;
    bool nmosUp_ = false;
    bool cudaCompiled_ = false;
    int cudaDevices_ = 0;
    bool gpuFlowsActive_ = false;
    std::uint64_t heartbeatNs_ = 0;
};
} // namespace mv

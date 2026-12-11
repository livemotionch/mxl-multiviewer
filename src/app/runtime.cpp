#include "app/runtime.hpp"

#include "media/timebase.hpp"

namespace mv
{
RuntimeModel::RuntimeModel(Config const& config)
{
    inputs_.resize(static_cast<std::size_t>(config.maxInputs));
    outputs_.resize(static_cast<std::size_t>(config.outputs));
    formats_.resize(static_cast<std::size_t>(config.outputs));
    previews_.resize(static_cast<std::size_t>(config.outputs));
    for (int i = 0; i < config.maxInputs; ++i)
    {
        inputs_[static_cast<std::size_t>(i)].index = i + 1;
        inputs_[static_cast<std::size_t>(i)].ppmDbfs.fill(-120);
        inputs_[static_cast<std::size_t>(i)].holdDbfs.fill(-120);
        inputs_[static_cast<std::size_t>(i)].rmsDbfs.fill(-120);
    }
    for (int i = 0; i < config.outputs; ++i)
    {
        outputs_[static_cast<std::size_t>(i)].index = i + 1;
        outputs_[static_cast<std::size_t>(i)].format = config.heads[static_cast<std::size_t>(i)].format.token();
        outputs_[static_cast<std::size_t>(i)].layout = config.heads[static_cast<std::size_t>(i)].layout;
        outputs_[static_cast<std::size_t>(i)].audioFollow = config.heads[static_cast<std::size_t>(i)].audioFollow;
        outputs_[static_cast<std::size_t>(i)].audioChannels = config.heads[static_cast<std::size_t>(i)].audioChannels;
        outputs_[static_cast<std::size_t>(i)].overlay = config.heads[static_cast<std::size_t>(i)].overlay;
        outputs_[static_cast<std::size_t>(i)].backend = config.backend == "cuda" ? "cuda" : "cpu";
        formats_[static_cast<std::size_t>(i)] = config.heads[static_cast<std::size_t>(i)].format;
    }
}

void RuntimeModel::setInputVideo(InputView const& view)
{
    std::lock_guard lock{mutex_};
    if (view.index >= 1 && view.index <= static_cast<int>(inputs_.size()))
    {
        auto& slot = inputs_[static_cast<std::size_t>(view.index - 1)];
        // `late` is counted by the composer (addLate).
        auto const late = slot.video.late;
        slot.video = view.video;
        slot.video.late = late;
        slot.alarmNoSignal = view.alarmNoSignal;
        slot.alarmBlack = view.alarmBlack;
        slot.alarmFreeze = view.alarmFreeze;
        slot.alarmFormat = view.alarmFormat;
        for (auto const index : {kAlarmNoSignal, kAlarmBlack, kAlarmFreeze, kAlarmFormat})
        {
            slot.alarmSinceMs[index] = view.alarmSinceMs[index];
        }
    }
}

void RuntimeModel::setInputAudio(InputView const& view)
{
    std::lock_guard lock{mutex_};
    if (view.index >= 1 && view.index <= static_cast<int>(inputs_.size()))
    {
        auto& slot = inputs_[static_cast<std::size_t>(view.index - 1)];
        slot.audio = view.audio;
        slot.ppmDbfs = view.ppmDbfs;
        slot.holdDbfs = view.holdDbfs;
        slot.rmsDbfs = view.rmsDbfs;
        slot.clip = view.clip;
        slot.alarmSilence = view.alarmSilence;
        slot.alarmClip = view.alarmClip;
        for (auto const index : {kAlarmSilence, kAlarmClip})
        {
            slot.alarmSinceMs[index] = view.alarmSinceMs[index];
        }
    }
}

namespace
{
bool hasRed(int colour)
{
    return colour == 1 || colour == 3;
}

bool hasGreen(int colour)
{
    return colour == 2 || colour == 3;
}

bool is07Drives(InputView const& slot)
{
    return slot.is07Active[0] || slot.is07Active[1];
}

void applyColours(InputView& slot, int lh, int rh, int text, char const* path)
{
    TallyUpdate update;
    update.lh = lh;
    update.rh = rh;
    update.text = text;
    slot.tally = effectiveTally(update);
    slot.tslLh = lh;
    slot.tslRh = rh;
    slot.tslTextTally = text;
    slot.tallyProgram = hasRed(rh);
    slot.tallyPreview = hasGreen(lh);
    slot.tallyLink = "none";
    slot.tallyPath = path;
}
} // namespace

std::string tallyStateJson(InputView const& view)
{
    return std::string("{\"program\":") + (view.tallyProgram ? "true" : "false") + ",\"preview\":" + (view.tallyPreview ? "true" : "false") +
           ",\"link\":\"" + view.tallyLink + "\",\"path\":\"" + view.tallyPath + "\"}";
}

void RuntimeModel::setTally(int input, TallyUpdate const& update)
{
    std::lock_guard lock{mutex_};
    if (input >= 1 && input <= static_cast<int>(inputs_.size()))
    {
        auto& slot = inputs_[static_cast<std::size_t>(input - 1)];
        slot.tslText = update.textValue;
        if (is07Drives(slot))
        {
            return;
        }
        applyColours(slot, update.lh, update.rh, update.text, "tsl");
    }
}

bool RuntimeModel::setTallyColours(int input, int lh, int rh, int text)
{
    std::lock_guard lock{mutex_};
    if (input < 1 || input > static_cast<int>(inputs_.size()))
    {
        return false;
    }
    auto& slot = inputs_[static_cast<std::size_t>(input - 1)];
    if (is07Drives(slot))
    {
        return false;
    }
    applyColours(slot, lh, rh, text, "api");
    return true;
}

void RuntimeModel::setIs07Tally(int input, bool program, bool active, bool value, bool lost)
{
    std::lock_guard lock{mutex_};
    if (input < 1 || input > static_cast<int>(inputs_.size()))
    {
        return;
    }
    auto& slot = inputs_[static_cast<std::size_t>(input - 1)];
    std::size_t const k = program ? 0 : 1;
    slot.is07Active[k] = active;
    slot.is07Value[k] = active && !lost && value;
    slot.is07Lost[k] = active && lost;
    if (!is07Drives(slot))
    {
        // Both deactivated: off until TSL or PUT sets the input again.
        applyColours(slot, 0, 0, 0, "none");
        return;
    }
    bool const anyLost = slot.is07Lost[0] || slot.is07Lost[1];
    // Program → right lamp red, Preview → left lamp green (as the stack's PUT /api/v1/tally).
    // A lost link is unknown: lamps off and TALLY LOST on the tile.
    bool const red = !anyLost && slot.is07Value[0];
    bool const green = !anyLost && slot.is07Value[1];
    applyColours(slot, green ? 2 : 0, red ? 1 : 0, 0, "is07");
    slot.tallyLink = anyLost ? "lost" : "ok";
}

TallyHold RuntimeModel::tallyHold(int input) const
{
    std::lock_guard lock{mutex_};
    TallyHold hold;
    if (input < 1 || input > static_cast<int>(inputs_.size()))
    {
        return hold;
    }
    auto const& slot = inputs_[static_cast<std::size_t>(input - 1)];
    hold.text = slot.tslText;
    hold.lh = slot.tslLh;
    hold.rh = slot.tslRh;
    hold.textTally = slot.tslTextTally;
    hold.path = slot.tallyPath;
    hold.is07Active = slot.is07Active;
    hold.is07Value = slot.is07Value;
    hold.is07Lost = slot.is07Lost;
    return hold;
}

void RuntimeModel::restoreTally(int input, TallyHold const& hold)
{
    {
        std::lock_guard lock{mutex_};
        if (input < 1 || input > static_cast<int>(inputs_.size()))
        {
            return;
        }
        auto& slot = inputs_[static_cast<std::size_t>(input - 1)];
        slot.tslText = hold.text;
        if (!(hold.is07Active[0] || hold.is07Active[1]))
        {
            slot.is07Active = {};
            slot.is07Value = {};
            slot.is07Lost = {};
            char const* path = hold.path == "tsl" ? "tsl" : hold.path == "api" ? "api" : "none";
            applyColours(slot, hold.lh, hold.rh, hold.textTally, path);
            return;
        }
    }
    // IS-07 drives the input: the lamps from its receivers, as setIs07Tally draws them.
    for (std::size_t k = 0; k < 2; ++k)
    {
        if (hold.is07Active[k])
        {
            setIs07Tally(input, k == 0, true, hold.is07Value[k], hold.is07Lost[k]);
        }
    }
    for (std::size_t k = 0; k < 2; ++k)
    {
        if (!hold.is07Active[k])
        {
            setIs07Tally(input, k == 0, false, false, false);
        }
    }
}

void RuntimeModel::addLate(int input)
{
    std::lock_guard lock{mutex_};
    if (input >= 1 && input <= static_cast<int>(inputs_.size()))
    {
        ++inputs_[static_cast<std::size_t>(input - 1)].video.late;
    }
}

void RuntimeModel::setOutput(OutputView view)
{
    std::lock_guard lock{mutex_};
    if (view.index >= 1 && view.index <= static_cast<int>(outputs_.size()))
    {
        // Layout and audio-follow belong to the API (setHeadLayout, setHeadAudio). The
        // composer's copy may be a frame old; writing it back lost an activation that
        // arrived during that frame.
        auto& slot = outputs_[static_cast<std::size_t>(view.index - 1)];
        view.layout = slot.layout;
        view.audioFollow = slot.audioFollow;
        view.audioChannels = slot.audioChannels;
        view.overlay = slot.overlay;
        view.feedClients = slot.feedClients;
        slot = std::move(view);
    }
}

void RuntimeModel::setPreview(int head, std::string jpeg)
{
    std::lock_guard lock{mutex_};
    if (head >= 1 && head <= static_cast<int>(previews_.size()))
    {
        previews_[static_cast<std::size_t>(head - 1)] = std::move(jpeg);
    }
}

void RuntimeModel::setNmosUp(bool up)
{
    std::lock_guard lock{mutex_};
    nmosUp_ = up;
}

void RuntimeModel::setGpu(bool compiled, int devices)
{
    std::lock_guard lock{mutex_};
    cudaCompiled_ = compiled;
    cudaDevices_ = devices;
}

void RuntimeModel::setGpuFlows(bool active)
{
    std::lock_guard lock{mutex_};
    gpuFlowsActive_ = active;
}

bool RuntimeModel::gpuFlowsActive() const
{
    std::lock_guard lock{mutex_};
    return gpuFlowsActive_;
}

void RuntimeModel::touch()
{
    std::lock_guard lock{mutex_};
    heartbeatNs_ = taiNowNs();
}

std::vector<InputView> RuntimeModel::inputs() const
{
    std::lock_guard lock{mutex_};
    return inputs_;
}

std::vector<OutputView> RuntimeModel::outputs() const
{
    std::lock_guard lock{mutex_};
    return outputs_;
}

OutputView RuntimeModel::output(int index) const
{
    std::lock_guard lock{mutex_};
    if (index >= 1 && index <= static_cast<int>(outputs_.size()))
    {
        return outputs_[static_cast<std::size_t>(index - 1)];
    }
    return {};
}

std::string RuntimeModel::preview(int head) const
{
    std::lock_guard lock{mutex_};
    if (head >= 1 && head <= static_cast<int>(previews_.size()))
    {
        return previews_[static_cast<std::size_t>(head - 1)];
    }
    return {};
}

bool RuntimeModel::nmosUp() const
{
    std::lock_guard lock{mutex_};
    return nmosUp_;
}

bool RuntimeModel::cudaCompiled() const
{
    std::lock_guard lock{mutex_};
    return cudaCompiled_;
}

int RuntimeModel::cudaDevices() const
{
    std::lock_guard lock{mutex_};
    return cudaDevices_;
}

std::uint64_t RuntimeModel::heartbeatNs() const
{
    std::lock_guard lock{mutex_};
    return heartbeatNs_;
}

void RuntimeModel::setHeadLayout(int index, std::string layout)
{
    std::lock_guard lock{mutex_};
    if (index >= 1 && index <= static_cast<int>(outputs_.size()))
    {
        outputs_[static_cast<std::size_t>(index - 1)].layout = std::move(layout);
    }
}

void RuntimeModel::setHeadFormat(int index, VideoFormat format)
{
    std::lock_guard lock{mutex_};
    if (index >= 1 && index <= static_cast<int>(outputs_.size()))
    {
        formats_[static_cast<std::size_t>(index - 1)] = format;
        outputs_[static_cast<std::size_t>(index - 1)].format = format.token();
    }
}

void RuntimeModel::setHeadAudio(int index, int follow, int channels)
{
    std::lock_guard lock{mutex_};
    if (index >= 1 && index <= static_cast<int>(outputs_.size()))
    {
        outputs_[static_cast<std::size_t>(index - 1)].audioFollow = follow;
        outputs_[static_cast<std::size_t>(index - 1)].audioChannels = channels;
    }
}

void RuntimeModel::setHeadOverlay(int index, std::string overlay)
{
    std::lock_guard lock{mutex_};
    if (index >= 1 && index <= static_cast<int>(outputs_.size()))
    {
        outputs_[static_cast<std::size_t>(index - 1)].overlay = std::move(overlay);
    }
}

void RuntimeModel::setFeedClients(int index, int clients)
{
    std::lock_guard lock{mutex_};
    if (index >= 1 && index <= static_cast<int>(outputs_.size()))
    {
        outputs_[static_cast<std::size_t>(index - 1)].feedClients = clients;
    }
}

bool RuntimeModel::headOverlayBurned(int index) const
{
    std::lock_guard lock{mutex_};
    if (index >= 1 && index <= static_cast<int>(outputs_.size()))
    {
        return outputs_[static_cast<std::size_t>(index - 1)].overlay != "none";
    }
    return true;
}

int RuntimeModel::feedClients(int index) const
{
    return output(index).feedClients;
}

std::string RuntimeModel::headLayout(int index) const
{
    std::lock_guard lock{mutex_};
    if (index >= 1 && index <= static_cast<int>(outputs_.size()))
    {
        return outputs_[static_cast<std::size_t>(index - 1)].layout;
    }
    return "2x2";
}

VideoFormat RuntimeModel::headFormat(int index) const
{
    std::lock_guard lock{mutex_};
    if (index >= 1 && index <= static_cast<int>(formats_.size()))
    {
        return formats_[static_cast<std::size_t>(index - 1)];
    }
    return {};
}

int RuntimeModel::headAudioFollow(int index) const
{
    return output(index).audioFollow;
}

int RuntimeModel::headAudioChannels(int index) const
{
    return output(index).audioChannels;
}
} // namespace mv

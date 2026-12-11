#include "app/handover.hpp"

#include "util/jsonutil.hpp"
#include "util/logging.hpp"
#include "version.hpp"

#include <array>
#include <tuple>

namespace mv
{
namespace
{
picojson::value number(double value)
{
    return picojson::value(value);
}

picojson::value text(std::string const& value)
{
    return picojson::value(value);
}

picojson::value flag(bool value)
{
    return picojson::value(value);
}

picojson::value flags(std::array<bool, 2> const& values)
{
    return picojson::value(picojson::array{flag(values[0]), flag(values[1])});
}

int intOf(picojson::object const& obj, char const* key, int fallback = 0)
{
    auto const it = obj.find(key);
    return it != obj.end() && it->second.is<double>() ? static_cast<int>(it->second.get<double>()) : fallback;
}

std::string stringOf(picojson::object const& obj, char const* key, std::string const& fallback = {})
{
    auto const it = obj.find(key);
    return it != obj.end() && it->second.is<std::string>() ? it->second.get<std::string>() : fallback;
}

bool boolOf(picojson::object const& obj, char const* key)
{
    auto const it = obj.find(key);
    return it != obj.end() && it->second.is<bool>() && it->second.get<bool>();
}

std::array<bool, 2> flagsOf(picojson::object const& obj, char const* key)
{
    std::array<bool, 2> out{};
    auto const it = obj.find(key);
    if (it != obj.end() && it->second.is<picojson::array>())
    {
        auto const& items = it->second.get<picojson::array>();
        for (std::size_t i = 0; i < 2 && i < items.size(); ++i)
        {
            out[i] = items[i].is<bool>() && items[i].get<bool>();
        }
    }
    return out;
}

picojson::array const* arrayOf(picojson::object const& obj, char const* key)
{
    auto const it = obj.find(key);
    return it != obj.end() && it->second.is<picojson::array>() ? &it->second.get<picojson::array>() : nullptr;
}

bool sameLeg(RouteState const& a, RouteState const& b)
{
    return a.input == b.input && a.video == b.video;
}

bool sameRoute(RouteState const& a, RouteState const& b)
{
    return sameLeg(a, b) && a.enable == b.enable && a.domainId == b.domainId && a.flowId == b.flowId && a.senderId == b.senderId;
}
} // namespace

std::string snapshotJson(MultiviewerSnapshot const& snapshot)
{
    picojson::object root;
    root["version"] = text(snapshot.version);
    if (snapshot.rateNum > 0 && snapshot.rateDen > 0)
    {
        picojson::object rate;
        rate["numerator"] = number(snapshot.rateNum);
        rate["denominator"] = number(snapshot.rateDen);
        root["grain_rate"] = picojson::value(std::move(rate));
    }
    std::string error;
    auto book = json::parse(snapshot.layouts, error);
    root["layouts"] = error.empty() ? book : picojson::value();
    picojson::array heads;
    for (auto const& head : snapshot.heads)
    {
        picojson::object item;
        item["head"] = number(head.head);
        item["layout"] = text(head.layout);
        item["overlay"] = text(head.overlay);
        item["audio_follow"] = number(head.audioFollow);
        item["audio_channels"] = number(head.audioChannels);
        item["format"] = text(head.format);
        heads.emplace_back(std::move(item));
    }
    root["heads"] = picojson::value(std::move(heads));
    picojson::array tally;
    for (auto const& entry : snapshot.tally)
    {
        picojson::object item;
        item["input"] = number(entry.input);
        item["lh"] = number(entry.tally.lh);
        item["rh"] = number(entry.tally.rh);
        item["text_tally"] = number(entry.tally.textTally);
        item["path"] = text(entry.tally.path);
        item["is07_active"] = flags(entry.tally.is07Active);
        item["is07_value"] = flags(entry.tally.is07Value);
        item["is07_lost"] = flags(entry.tally.is07Lost);
        tally.emplace_back(std::move(item));
    }
    root["tally"] = picojson::value(std::move(tally));
    picojson::array labels;
    for (auto const& entry : snapshot.labels)
    {
        picojson::object item;
        item["input"] = number(entry.input);
        item["key"] = text(entry.key);
        item["label"] = text(entry.label);
        labels.emplace_back(std::move(item));
    }
    root["labels"] = picojson::value(std::move(labels));
    picojson::array routes;
    for (auto const& route : snapshot.routes)
    {
        picojson::object item;
        item["input"] = number(route.input);
        item["video"] = flag(route.video);
        item["enable"] = flag(route.enable);
        item["domain_id"] = text(route.domainId);
        item["flow_id"] = text(route.flowId);
        item["sender_id"] = text(route.senderId);
        routes.emplace_back(std::move(item));
    }
    root["routes"] = picojson::value(std::move(routes));
    auto connections = json::parse(snapshot.tallyConnections, error);
    root["tally_connections"] = error.empty() && connections.is<picojson::array>() ? connections : picojson::value(picojson::array{});
    return picojson::value(std::move(root)).serialize();
}

std::optional<std::string> parseSnapshot(std::string const& body, MultiviewerSnapshot& out)
{
    std::string error;
    auto const root = json::parse(body, error);
    if (!error.empty())
    {
        return "the snapshot is not JSON: " + error;
    }
    if (!root.is<picojson::object>())
    {
        return std::string("the snapshot is not an object");
    }
    auto const& obj = root.get<picojson::object>();
    MultiviewerSnapshot snapshot;
    snapshot.version = stringOf(obj, "version");
    if (auto const it = obj.find("grain_rate"); it != obj.end() && it->second.is<picojson::object>())
    {
        auto const& rate = it->second.get<picojson::object>();
        int const num = intOf(rate, "numerator");
        int const den = intOf(rate, "denominator");
        if (num > 0 && den > 0)
        {
            snapshot.rateNum = static_cast<std::uint32_t>(num);
            snapshot.rateDen = static_cast<std::uint32_t>(den);
        }
    }
    if (auto const it = obj.find("layouts"); it != obj.end() && it->second.is<picojson::object>())
    {
        snapshot.layouts = it->second.serialize();
    }
    else
    {
        return std::string("the snapshot has no layout book");
    }
    if (auto const* heads = arrayOf(obj, "heads"))
    {
        for (auto const& value : *heads)
        {
            if (!value.is<picojson::object>())
            {
                continue;
            }
            auto const& item = value.get<picojson::object>();
            HandoverHead head;
            head.head = intOf(item, "head", 0);
            head.layout = stringOf(item, "layout");
            head.overlay = stringOf(item, "overlay", "burned") == "none" ? "none" : "burned";
            head.audioFollow = intOf(item, "audio_follow", 0);
            head.audioChannels = intOf(item, "audio_channels", 0);
            head.format = stringOf(item, "format");
            snapshot.heads.push_back(std::move(head));
        }
    }
    if (auto const* tally = arrayOf(obj, "tally"))
    {
        for (auto const& value : *tally)
        {
            if (!value.is<picojson::object>())
            {
                continue;
            }
            auto const& item = value.get<picojson::object>();
            HandoverInputTally entry;
            entry.input = intOf(item, "input", 0);
            // 1.5.1-lm.5 also sends the TSL label (`text`) and TSL colours (`path` "tsl"):
            // ignored (RuntimeModel::restoreTally).
            entry.tally.lh = intOf(item, "lh");
            entry.tally.rh = intOf(item, "rh");
            entry.tally.textTally = intOf(item, "text_tally");
            entry.tally.path = stringOf(item, "path", "none");
            entry.tally.is07Active = flagsOf(item, "is07_active");
            entry.tally.is07Value = flagsOf(item, "is07_value");
            entry.tally.is07Lost = flagsOf(item, "is07_lost");
            snapshot.tally.push_back(std::move(entry));
        }
    }
    if (auto const* labels = arrayOf(obj, "labels"))
    {
        for (auto const& value : *labels)
        {
            if (value.is<picojson::object>())
            {
                auto const& item = value.get<picojson::object>();
                snapshot.labels.push_back(HandoverLabel{intOf(item, "input", 0), stringOf(item, "key"), stringOf(item, "label")});
            }
        }
    }
    if (auto const* routes = arrayOf(obj, "routes"))
    {
        for (auto const& value : *routes)
        {
            if (value.is<picojson::object>())
            {
                auto const& item = value.get<picojson::object>();
                snapshot.routes.push_back(RouteState{intOf(item, "input", 0), boolOf(item, "video"), boolOf(item, "enable"), stringOf(item, "domain_id"),
                    stringOf(item, "flow_id"), stringOf(item, "sender_id")});
            }
        }
    }
    if (auto const it = obj.find("tally_connections"); it != obj.end() && it->second.is<picojson::array>())
    {
        snapshot.tallyConnections = it->second.serialize();
    }
    out = std::move(snapshot);
    return std::nullopt;
}

MultiviewerFunction::MultiviewerFunction(Config const& config, RuntimeModel& runtime, LayoutBookStore& layouts, std::mutex& control, HandoverHooks hooks)
    : config_(config)
    , runtime_(runtime)
    , layouts_(layouts)
    , control_(control)
    , hooks_(std::move(hooks))
{
}

std::string MultiviewerFunction::version() const
{
    return MV_VERSION;
}

std::uint64_t MultiviewerFunction::grain_index() const
{
    return hooks_.grainIndex ? hooks_.grainIndex() : 0;
}

std::pair<std::uint32_t, std::uint32_t> MultiviewerFunction::grain_rate() const
{
    if (hooks_.grainRate)
    {
        return hooks_.grainRate();
    }
    auto const format = runtime_.headFormat(1);
    return {static_cast<std::uint32_t>(format.rateNum), static_cast<std::uint32_t>(format.rateDen)};
}

MultiviewerSnapshot MultiviewerFunction::capture() const
{
    MultiviewerSnapshot snapshot;
    snapshot.version = MV_VERSION;
    std::tie(snapshot.rateNum, snapshot.rateDen) = grain_rate();
    snapshot.layouts = layouts_.json();
    for (int head = 1; head <= config_.outputs; ++head)
    {
        HandoverHead item;
        item.head = head;
        item.layout = runtime_.headLayout(head);
        item.overlay = runtime_.headOverlayBurned(head) ? "burned" : "none";
        item.audioFollow = runtime_.headAudioFollow(head);
        item.audioChannels = runtime_.headAudioChannels(head);
        item.format = runtime_.headFormat(head).token();
        snapshot.heads.push_back(std::move(item));
    }
    for (int input = 1; input <= config_.maxInputs; ++input)
    {
        auto const hold = runtime_.tallyHold(input);
        if (hold != TallyHold{})
        {
            snapshot.tally.push_back(HandoverInputTally{input, hold});
        }
    }
    if (hooks_.labels)
    {
        snapshot.labels = hooks_.labels();
    }
    if (hooks_.routes)
    {
        snapshot.routes = hooks_.routes();
    }
    if (hooks_.tallyConnections)
    {
        snapshot.tallyConnections = hooks_.tallyConnections();
    }
    return snapshot;
}

std::optional<std::string> MultiviewerFunction::snapshot(std::function<void()> const& freeze, mxl_handover::Busy& busy)
{
    MultiviewerSnapshot taken;
    {
        // Frozen while the control lock is held: no control request gets between the state
        // taken and the freeze.
        std::lock_guard lock{control_};
        if (this->busy())
        {
            busy.what = "something moves";
            return std::nullopt;
        }
        freeze();
        taken = capture();
    }
    return snapshotJson(taken);
}

mxl_handover::Loaded MultiviewerFunction::load(std::string const& body)
{
    mxl_handover::Loaded loaded;
    MultiviewerSnapshot snapshot;
    if (auto const error = parseSnapshot(body, snapshot))
    {
        loaded.error = *error;
        return loaded;
    }
    auto& warnings = loaded.warnings;
    std::lock_guard lock{control_};
    // The grains are split by the old process's index: its rate, whatever this one's heads run.
    if (snapshot.rateNum > 0 && snapshot.rateDen > 0 && hooks_.setGrainRate)
    {
        auto const mine = grain_rate();
        if (mine.first != snapshot.rateNum || mine.second != snapshot.rateDen)
        {
            logInfo("handover_rate", {{"there", std::to_string(snapshot.rateNum) + "/" + std::to_string(snapshot.rateDen)},
                                         {"here", std::to_string(mine.first) + "/" + std::to_string(mine.second)}});
        }
        hooks_.setGrainRate(snapshot.rateNum, snapshot.rateDen);
    }
    // The layout book (presets of this version apply to it, as at a start).
    if (auto const problem = layouts_.replaceJson(snapshot.layouts))
    {
        warnings.push_back("layouts: " + *problem + " (this version's book stays)");
    }
    for (auto const& head : snapshot.heads)
    {
        if (head.head < 1 || head.head > config_.outputs)
        {
            warnings.push_back("head " + std::to_string(head.head) + ": not on this multiviewer");
            continue;
        }
        if (!head.format.empty() && head.format != runtime_.headFormat(head.head).token())
        {
            try
            {
                // The old one runs this head in another format than this one's configuration
                // (changed at run time): the same format, so the same flows (a flow's id comes
                // with its format). The head opens them before the standby is ready.
                runtime_.setHeadFormat(head.head, parseVideoFormat(head.format));
                logInfo("handover_head_format", {{"head", std::to_string(head.head)}, {"format", head.format}});
            }
            catch (ConfigError const& ex)
            {
                warnings.push_back("head " + std::to_string(head.head) + ": format " + head.format + ": " + ex.what());
            }
        }
        if (layouts_.has(head.layout))
        {
            runtime_.setHeadLayout(head.head, head.layout);
        }
        else
        {
            warnings.push_back("head " + std::to_string(head.head) + ": layout " + head.layout + " is not in the book");
        }
        runtime_.setHeadOverlay(head.head, head.overlay);
        int const channels = runtime_.headAudioChannels(head.head);
        if (head.audioChannels != channels)
        {
            warnings.push_back("head " + std::to_string(head.head) + ": " + std::to_string(head.audioChannels) + " audio channels there, " +
                               std::to_string(channels) + " here");
        }
        runtime_.setHeadAudio(head.head, head.audioFollow >= 0 && head.audioFollow <= config_.maxInputs ? head.audioFollow : 0, channels);
    }
    // The routes: those of the snapshot, and the ones this process has that it hasn't cleared.
    if (hooks_.applyRoute)
    {
        auto const mine = hooks_.routes ? hooks_.routes() : std::vector<RouteState>{};
        for (auto const& route : snapshot.routes)
        {
            if (route.input < 1 || route.input > config_.maxInputs)
            {
                warnings.push_back("route of input " + std::to_string(route.input) + ": not on this multiviewer");
                continue;
            }
            bool same = false;
            for (auto const& have : mine)
            {
                same = same || sameRoute(have, route);
            }
            if (!same)
            {
                hooks_.applyRoute(route);
            }
        }
        for (auto const& have : mine)
        {
            bool kept = false;
            for (auto const& route : snapshot.routes)
            {
                kept = kept || sameLeg(have, route);
            }
            if (!kept)
            {
                hooks_.applyRoute(RouteState{have.input, have.video, false, {}, {}, {}});
            }
        }
    }
    if (hooks_.setLabels)
    {
        hooks_.setLabels(snapshot.labels);
    }
    if (hooks_.restoreTallyConnections)
    {
        for (auto const& warning : hooks_.restoreTallyConnections(snapshot.tallyConnections))
        {
            warnings.push_back(warning);
        }
    }
    // After the tally receivers: what they showed there (their sources send the state again).
    // Inputs without tally there keep what this process has.
    for (auto const& entry : snapshot.tally)
    {
        if (entry.input >= 1 && entry.input <= config_.maxInputs)
        {
            runtime_.restoreTally(entry.input, entry.tally);
        }
    }
    if (hooks_.warmUp)
    {
        hooks_.warmUp();
    }
    logInfo("handover_loaded", {{"from", snapshot.version.empty() ? std::string("unknown") : snapshot.version}, {"warnings", std::to_string(warnings.size())}});
    return loaded;
}

void MultiviewerFunction::register_nmos()
{
    if (hooks_.registerNmos)
    {
        hooks_.registerNmos();
    }
}
} // namespace mv

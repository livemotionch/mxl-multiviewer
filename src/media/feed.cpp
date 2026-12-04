#include "media/feed.hpp"

#include <algorithm>
#include <cmath>

#include "layout/geometry.hpp"
#include "util/jsonutil.hpp"
#include "version.hpp"

namespace mv
{
namespace
{
std::string str(std::string const& text)
{
    return picojson::value(text).serialize();
}

std::string rectJson(PixelRect const& r)
{
    return "[" + std::to_string(r.x) + "," + std::to_string(r.y) + "," + std::to_string(r.w) + "," + std::to_string(r.h) + "]";
}

std::int16_t centi(double dbfs)
{
    double const v = std::isfinite(dbfs) ? std::clamp(dbfs, -300.0, 30.0) : -300.0;
    return static_cast<std::int16_t>(std::lround(v * 100.0));
}

void put(std::string& out, std::uint64_t value, int bytes)
{
    for (int b = 0; b < bytes; ++b)
    {
        out.push_back(static_cast<char>((value >> (8 * b)) & 0xff));
    }
}

std::uint64_t get(std::string const& in, std::size_t& at, int bytes)
{
    std::uint64_t value = 0;
    for (int b = 0; b < bytes; ++b)
    {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[at + static_cast<std::size_t>(b)])) << (8 * b);
    }
    at += static_cast<std::size_t>(bytes);
    return value;
}
} // namespace

std::string feedHelloJson(int head, VideoFormat const& format)
{
    return "{\"t\":\"hello\",\"head\":" + std::to_string(head) + ",\"proto\":" + std::to_string(kFeedProto) + ",\"version\":" + str(MV_VERSION) + ",\"rate\":[" +
           std::to_string(format.rateNum) + "," + std::to_string(format.rateDen) + "]}";
}

std::string feedLayoutJson(FeedLayoutInfo const& info)
{
    std::string out = "{\"t\":\"layout\",\"head\":" + std::to_string(info.head) + ",\"v\":" + std::to_string(info.version) + ",\"i\":" + std::to_string(info.index) +
                      ",\"tai\":" + std::to_string(info.taiNs) + ",\"name\":" + str(info.name) + ",\"width\":" + std::to_string(info.format.width) +
                      ",\"height\":" + std::to_string(info.format.height) + ",\"rate\":[" + std::to_string(info.format.rateNum) + "," +
                      std::to_string(info.format.rateDen) + "],\"offset_grains\":" + std::to_string(info.offsetGrains) + ",\"overlay\":" +
                      (info.burned ? "\"burned\"" : "\"none\"") + ",\"tai_minus_utc_ns\":" + std::to_string(info.taiMinusUtcNs) + ",\"timezone\":" +
                      str(info.timezone) + ",\"utc_offset_s\":" + std::to_string(info.utcOffsetS) + ",\"tiles\":[";
    bool first = true;
    if (info.layout != nullptr)
    {
        for (auto const& tile : info.layout->tiles)
        {
            auto const px = rectToPixels(tile.rect, info.format.width, info.format.height);
            int const font = umdFontPx(tile.umdFont, info.format.height);
            out += std::string(first ? "" : ",") + "{\"id\":" + str(tile.id) + ",\"rect\":" + rectJson(px) + ",\"pic\":" +
                   rectJson(pictureRect(px, tile, info.format.height)) + ",\"font\":" + std::to_string(font) + ",\"band\":" +
                   std::to_string(umdBandHeight(font, px.h)) + "}";
            first = false;
        }
    }
    out += "],\"layout\":" + (info.layout != nullptr ? layoutToJson(*info.layout) : std::string("null")) + "}";
    return out;
}

std::string feedInputsJson(std::vector<FeedInput> const& inputs)
{
    std::string out = "[";
    for (std::size_t k = 0; k < inputs.size(); ++k)
    {
        auto const& in = inputs[k];
        std::string alarms;
        for (auto const& alarm : in.alarms)
        {
            alarms += (alarms.empty() ? "" : ",") + str(alarm);
        }
        out += std::string(k ? "," : "") + "{\"n\":" + std::to_string(in.input) + ",\"text\":" + str(in.text) + ",\"tally\":" + std::to_string(in.tally) +
               ",\"lh\":" + std::to_string(in.lh) + ",\"rh\":" + std::to_string(in.rh) + ",\"tt\":" + std::to_string(in.textTally) + ",\"tl\":" + str(in.tallyLink) + ",\"slate\":" + str(in.slate) +
               ",\"fmt\":" + str(in.format) + ",\"audio\":" + str(in.audio) + ",\"ch\":" + std::to_string(in.channels) + ",\"alarms\":[" + alarms + "]}";
    }
    return out + "]";
}

std::string feedStateJson(int head, std::uint64_t version, std::uint64_t index, std::uint64_t taiNs, bool changed, std::string const& inputsJson)
{
    return "{\"t\":\"state\",\"head\":" + std::to_string(head) + ",\"v\":" + std::to_string(version) + ",\"i\":" + std::to_string(index) + ",\"tai\":" +
           std::to_string(taiNs) + ",\"changed\":" + (changed ? "true" : "false") + ",\"inputs\":" + inputsJson + "}";
}

std::string feedMetersBinary(FeedMeters const& meters)
{
    std::string out;
    out.reserve(29 + meters.rows.size() * 51);
    out.push_back('M');
    put(out, static_cast<std::uint64_t>(meters.head), 1);
    put(out, meters.version & 0xffff, 2);
    put(out, meters.index, 8);
    put(out, meters.taiNs, 8);
    put(out, meters.audioNs, 8);
    auto const count = std::min<std::size_t>(meters.rows.size(), 255);
    put(out, count, 1);
    for (std::size_t k = 0; k < count; ++k)
    {
        auto const& row = meters.rows[k];
        auto const channels = std::min<std::size_t>(row.channels.size(), 16);
        put(out, static_cast<std::uint64_t>(row.input), 1);
        put(out, static_cast<std::uint64_t>(row.first), 1);
        put(out, channels, 1);
        for (std::size_t c = 0; c < channels; ++c)
        {
            for (double value : row.channels[c])
            {
                put(out, static_cast<std::uint16_t>(centi(value)), 2);
            }
        }
    }
    return out;
}

std::optional<FeedMeters> parseFeedMeters(std::string const& data)
{
    if (data.size() < 29 || data[0] != 'M')
    {
        return std::nullopt;
    }
    FeedMeters meters;
    std::size_t at = 1;
    meters.head = static_cast<int>(get(data, at, 1));
    meters.version = get(data, at, 2);
    meters.index = get(data, at, 8);
    meters.taiNs = get(data, at, 8);
    meters.audioNs = get(data, at, 8);
    auto const count = get(data, at, 1);
    for (std::uint64_t k = 0; k < count; ++k)
    {
        if (at + 3 > data.size())
        {
            return std::nullopt;
        }
        FeedMeterRow row;
        row.input = static_cast<int>(get(data, at, 1));
        row.first = static_cast<int>(get(data, at, 1));
        auto const channels = get(data, at, 1);
        if (at + channels * 6 > data.size())
        {
            return std::nullopt;
        }
        for (std::uint64_t c = 0; c < channels; ++c)
        {
            std::array<double, 3> values{};
            for (auto& value : values)
            {
                value = static_cast<std::int16_t>(get(data, at, 2)) / 100.0;
            }
            row.channels.push_back(values);
        }
        meters.rows.push_back(std::move(row));
    }
    return meters;
}

std::string feedWelcomeJson(std::vector<std::string> const& messages)
{
    std::string out = "{\"t\":\"welcome\",\"msgs\":[";
    bool first = true;
    for (auto const& message : messages)
    {
        if (message.empty())
        {
            continue;
        }
        out += (first ? "" : ",") + message;
        first = false;
    }
    return out + "]}";
}

int feedHead(std::string const& path, int outputs)
{
    std::string const prefix = "/api/v1/outputs/";
    std::string const suffix = "/feed";
    if (path.size() <= prefix.size() + suffix.size() || path.compare(0, prefix.size(), prefix) != 0 ||
        path.compare(path.size() - suffix.size(), suffix.size(), suffix) != 0)
    {
        return 0;
    }
    auto const digits = path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
    if (digits.empty() || digits.size() > 2 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
    {
        return 0;
    }
    int const head = std::stoi(digits);
    return head >= 1 && head <= outputs ? head : -1;
}

std::optional<std::string> parseTallyBody(std::string const& body, int maxInputs, std::vector<TallyColours>& out)
{
    std::string error;
    auto const root = json::parse(body, error);
    if (!error.empty() || !root.is<picojson::object>())
    {
        return std::string("invalid json");
    }
    auto const& obj = root.get<picojson::object>();
    auto const it = obj.find("inputs");
    if (it == obj.end() || !it->second.is<picojson::array>())
    {
        return std::string("inputs must be an array");
    }
    std::vector<TallyColours> parsed;
    for (auto const& item : it->second.get<picojson::array>())
    {
        if (!item.is<picojson::object>())
        {
            return std::string("each input must be an object");
        }
        auto const& entry = item.get<picojson::object>();
        auto number = [&](char const* key, int lo, int hi, int fallback, std::optional<std::string>& problem) {
            auto const found = entry.find(key);
            if (found == entry.end())
            {
                return fallback;
            }
            if (!found->second.is<double>() || found->second.get<double>() != std::floor(found->second.get<double>()) || found->second.get<double>() < lo ||
                found->second.get<double>() > hi)
            {
                problem = std::string(key) + " must be an integer " + std::to_string(lo) + ".." + std::to_string(hi);
                return fallback;
            }
            return static_cast<int>(found->second.get<double>());
        };
        std::optional<std::string> problem;
        if (entry.find("input") == entry.end())
        {
            return std::string("input is required");
        }
        TallyColours colours;
        colours.input = number("input", 1, maxInputs, 1, problem);
        colours.lh = number("lh", 0, 3, 0, problem);
        colours.rh = number("rh", 0, 3, 0, problem);
        colours.text = number("text", 0, 3, 0, problem);
        if (problem)
        {
            return problem;
        }
        parsed.push_back(colours);
    }
    out = std::move(parsed);
    return std::nullopt;
}
} // namespace mv

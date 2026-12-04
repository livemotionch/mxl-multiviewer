#pragma once

// Head feed (SPECIFICATION §6.5): what a browser needs to draw a head's overlay itself, stamped
// with the output grain index it applies to. The engine fills these structs; serialising them
// is here so it can be tested without MXL.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "config/config.hpp"
#include "layout/model.hpp"

namespace mv
{
// Protocol version of the feed (the "proto" of the hello message).
constexpr int kFeedProto = 1;

struct FeedLayoutInfo
{
    int head = 1;
    std::uint64_t version = 0;
    // The first output grain composed with this layout, format and overlay mode, and its TAI time.
    std::uint64_t index = 0;
    std::uint64_t taiNs = 0;
    std::string name;
    VideoFormat format;
    int offsetGrains = 2;
    // True while the head draws the overlay into its picture (a browser then draws nothing).
    bool burned = true;
    std::int64_t taiMinusUtcNs = 0;
    std::string timezone;
    long utcOffsetS = 0;
    Layout const* layout = nullptr;
};

struct FeedInput
{
    int input = 1;
    std::string text;
    // 0 off, 1 red, 2 green, 3 amber (§7): the border colour, the left and right lamps, the text tally.
    int tally = 0;
    int lh = 0;
    int rh = 0;
    int textTally = 0;
    // The IS-07 tally link (Livemotion): "ok", "lost" (lamps off, TALLY LOST) or "none".
    std::string tallyLink = "none";
    // "NO SIGNAL", "WAITING", "UNSUPPORTED", "NOT ROUTED" or empty (§6.4).
    std::string slate;
    // The format caption ("1080p50"), empty while a slate shows.
    std::string format;
    std::string audio;
    int channels = 0;
    // Active alarms, most severe first: no_signal, black, freeze, clip, silence, format (§6.3).
    std::vector<std::string> alarms;
};

struct FeedMeterRow
{
    int input = 1;
    // 0-based first channel and per channel {ppm, hold, rms} in dBFS.
    int first = 0;
    std::vector<std::array<double, 3>> channels;
};

struct FeedMeters
{
    int head = 1;
    std::uint64_t version = 0;
    std::uint64_t index = 0;
    std::uint64_t taiNs = 0;
    // TAI time of the newest metered audio sample (0: none).
    std::uint64_t audioNs = 0;
    std::vector<FeedMeterRow> rows;
};

std::string feedHelloJson(int head, VideoFormat const& format);
std::string feedLayoutJson(FeedLayoutInfo const& info);
std::string feedInputsJson(std::vector<FeedInput> const& inputs);
std::string feedStateJson(int head, std::uint64_t version, std::uint64_t index, std::uint64_t taiNs, bool changed, std::string const& inputsJson);
// Binary, little endian: 'M', head u8, layout version u16, index u64, tai u64, audio tai u64,
// count u8, then per row: input u8, first u8, channels u8, then per channel ppm, hold, rms as
// i16 in 1/100 dBFS (clamped to −300..30; −300 is silence).
std::string feedMetersBinary(FeedMeters const& meters);
std::optional<FeedMeters> parseFeedMeters(std::string const& data);
// The welcome sent to a new client: {"t":"welcome","msgs":[hello, layout?, state?]}.
std::string feedWelcomeJson(std::vector<std::string> const& messages);

// The head of a feed path /api/v1/outputs/{h}/feed: 0 when the path is not a feed, −1 when h is
// not a head 1..outputs.
int feedHead(std::string const& path, int outputs);

// PUT /api/v1/tally (§7): {"inputs": [{"input": n, "lh": 0-3, "rh": 0-3, "text": 0-3}]}.
struct TallyColours
{
    int input = 1;
    int lh = 0;
    int rh = 0;
    int text = 0;
};
// The problem, or nothing when every entry is valid (then `out` holds them).
std::optional<std::string> parseTallyBody(std::string const& body, int maxInputs, std::vector<TallyColours>& out);
} // namespace mv

#pragma once

// IS-07 tally receivers, the part without nmos-cpp (Livemotion, docs/tally-is07.md in
// lm-mxl-stack): parsing the Events WebSocket messages and the link state of every tally
// receiver (late join, re-activation, lost after 12 s or a failed connection, back again).
// The nmos-cpp glue (tally_receivers.hpp) feeds it; it calls back per slot and kind.
//
// Kept free of this repository's types (namespace lm::tally, std only, picojson) so the
// replay fork and this one can share it as one file later.

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lm::tally
{
enum class Kind
{
    Program,
    Preview
};

// none: the receiver is not activated (off, not lost); ok: activated and the link is up (or
// being made); lost: no message for 12 s, or the connection failed (unknown, treated as off).
enum class Link
{
    None,
    Ok,
    Lost
};

char const* kindName(Kind kind);
char const* linkName(Link link);

// TAI "seconds:nanoseconds" to nanoseconds; nullopt when malformed.
std::optional<std::int64_t> parseTaiTimestamp(std::string_view text);
std::string formatTaiTimestamp(std::int64_t ns);

// One message of an IS-07 WebSocket connection (IS-07 §5.2). `type` is message_type
// ("state", "health", "shutdown", "reboot"). For a boolean "state": `sourceId`, `value`,
// `originNs` and `creationNs` (0 when absent).
struct Message
{
    std::string type;
    std::string sourceId;
    std::string eventType;
    bool isBoolean = false;
    bool value = false;
    std::int64_t originNs = 0;
    std::int64_t creationNs = 0;
};

std::optional<Message> parseMessage(std::string_view json);

// The callback of a tally receiver: its slot (1-based input, channel or camera), kind, the
// value it shows (false while not activated or lost), its link, and for a state message its
// origin and creation timestamps (TAI ns; 0 for a link change).
using Callback = std::function<void(int slot, Kind kind, bool value, Link link, std::int64_t originNs, std::int64_t creationNs)>;

// The link state of every tally receiver. Thread safe; the callback runs outside the lock.
// Times are a monotonic clock in nanoseconds, passed in so tests control them.
class LinkTable
{
public:
    static constexpr std::int64_t kLostAfterNs = 12'000'000'000;
    static constexpr std::int64_t kRetryFirstNs = 1'000'000'000;
    static constexpr std::int64_t kRetryMaxNs = 10'000'000'000;

    explicit LinkTable(Callback callback);

    // An IS-05 activation of a tally receiver. `enable` false (or an empty URI or source)
    // deactivates it: off, link none. A new source starts off until its state arrives.
    void activate(int slot, Kind kind, bool enable, std::string const& uri, std::string const& sourceId, std::int64_t nowNs);

    // A message on the connection to `uri`: every receiver on it is alive; a boolean state
    // sets the receivers subscribed to its source.
    void message(std::string const& uri, Message const& message, std::int64_t nowNs);

    // The connection to `uri` closed or could not be made: its receivers are lost.
    void connectionLost(std::string const& uri, std::int64_t nowNs);

    // Receivers without a message for 12 s become lost. Returns the URIs whose lost
    // receivers are due to be subscribed again (backoff 1 s doubling to 10 s); the caller
    // re-makes those connections and calls resubscribed().
    std::vector<std::string> tick(std::int64_t nowNs);
    void resubscribed(std::string const& uri, std::int64_t nowNs);

    struct Subscription
    {
        int slot = 0;
        Kind kind = Kind::Program;
        std::string uri;
        std::string sourceId;
    };
    // The activated receivers on a URI (to subscribe them again).
    [[nodiscard]] std::vector<Subscription> subscriptions(std::string const& uri) const;

    struct State
    {
        bool active = false;
        bool value = false;
        Link link = Link::None;
    };
    [[nodiscard]] State state(int slot, Kind kind) const;

private:
    struct Receiver
    {
        bool active = false;
        std::string uri;
        std::string sourceId;
        bool value = false;
        bool lost = false;
        std::int64_t lastNs = 0;
        std::int64_t retryAtNs = 0;
        std::int64_t retryStepNs = kRetryFirstNs;
    };
    struct Event
    {
        int slot;
        Kind kind;
        bool value;
        Link link;
        std::int64_t originNs;
        std::int64_t creationNs;
    };
    static Link linkOf(Receiver const& receiver);
    void emit(std::vector<Event> const& events) const;
    void markLost(int slot, Kind kind, Receiver& receiver, std::int64_t nowNs, std::vector<Event>& events);

    Callback callback_;
    mutable std::mutex mutex_;
    std::map<std::pair<int, Kind>, Receiver> receivers_;
};
} // namespace lm::tally

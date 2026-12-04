#include "nmos/tally_link.hpp"

#include <picojson/picojson.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <utility>

namespace lm::tally
{
char const* kindName(Kind kind)
{
    return kind == Kind::Program ? "program" : "preview";
}

char const* linkName(Link link)
{
    switch (link)
    {
    case Link::Ok:
        return "ok";
    case Link::Lost:
        return "lost";
    default:
        return "none";
    }
}

std::optional<std::int64_t> parseTaiTimestamp(std::string_view text)
{
    auto const colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= text.size())
    {
        return std::nullopt;
    }
    std::int64_t seconds = 0;
    std::int64_t nanos = 0;
    auto const s = text.substr(0, colon);
    auto const n = text.substr(colon + 1);
    auto r1 = std::from_chars(s.data(), s.data() + s.size(), seconds);
    auto r2 = std::from_chars(n.data(), n.data() + n.size(), nanos);
    if (r1.ec != std::errc{} || r1.ptr != s.data() + s.size() || r2.ec != std::errc{} || r2.ptr != n.data() + n.size() || seconds < 0 || nanos < 0 ||
        nanos > 999999999)
    {
        return std::nullopt;
    }
    return seconds * 1000000000 + nanos;
}

std::string formatTaiTimestamp(std::int64_t ns)
{
    char buffer[48];
    std::snprintf(buffer, sizeof buffer, "%lld:%lld", static_cast<long long>(ns / 1000000000), static_cast<long long>(ns % 1000000000));
    return buffer;
}

std::optional<Message> parseMessage(std::string_view json)
{
    picojson::value root;
    std::string error;
    picojson::parse(root, json.begin(), json.end(), &error);
    if (!error.empty() || !root.is<picojson::object>())
    {
        return std::nullopt;
    }
    auto const& obj = root.get<picojson::object>();
    auto const field = [](picojson::object const& o, char const* key) -> picojson::value const* {
        auto const it = o.find(key);
        return it == o.end() ? nullptr : &it->second;
    };
    auto const* type = field(obj, "message_type");
    if (type == nullptr || !type->is<std::string>())
    {
        return std::nullopt;
    }
    Message message;
    message.type = type->get<std::string>();
    if (message.type != "state")
    {
        return message;
    }
    if (auto const* identity = field(obj, "identity"); identity != nullptr && identity->is<picojson::object>())
    {
        if (auto const* source = field(identity->get<picojson::object>(), "source_id"); source != nullptr && source->is<std::string>())
        {
            message.sourceId = source->get<std::string>();
        }
    }
    if (auto const* eventType = field(obj, "event_type"); eventType != nullptr && eventType->is<std::string>())
    {
        message.eventType = eventType->get<std::string>();
    }
    if (auto const* payload = field(obj, "payload"); payload != nullptr && payload->is<picojson::object>())
    {
        if (auto const* value = field(payload->get<picojson::object>(), "value"); value != nullptr && value->is<bool>())
        {
            message.value = value->get<bool>();
            // "boolean" or a boolean event type with a path ("boolean/...").
            message.isBoolean = message.eventType.empty() || message.eventType == "boolean" || message.eventType.rfind("boolean/", 0) == 0;
        }
    }
    if (auto const* timing = field(obj, "timing"); timing != nullptr && timing->is<picojson::object>())
    {
        auto const& t = timing->get<picojson::object>();
        auto const stamp = [&](char const* key) -> std::int64_t {
            auto const* value = field(t, key);
            if (value == nullptr || !value->is<std::string>())
            {
                return 0;
            }
            return parseTaiTimestamp(value->get<std::string>()).value_or(0);
        };
        message.originNs = stamp("origin_timestamp");
        message.creationNs = stamp("creation_timestamp");
    }
    if (message.sourceId.empty())
    {
        return std::nullopt;
    }
    return message;
}

LinkTable::LinkTable(Callback callback)
    : callback_(std::move(callback))
{
}

Link LinkTable::linkOf(Receiver const& receiver)
{
    return !receiver.active ? Link::None : receiver.lost ? Link::Lost : Link::Ok;
}

void LinkTable::emit(std::vector<Event> const& events) const
{
    if (!callback_)
    {
        return;
    }
    for (auto const& e : events)
    {
        callback_(e.slot, e.kind, e.value, e.link, e.originNs, e.creationNs);
    }
}

void LinkTable::markLost(int slot, Kind kind, Receiver& receiver, std::int64_t nowNs, std::vector<Event>& events)
{
    if (!receiver.active)
    {
        return;
    }
    // The first retry is due at once; later ones back off (resubscribed()).
    if (!receiver.lost)
    {
        receiver.retryAtNs = nowNs;
    }
    bool const changed = !receiver.lost || receiver.value;
    receiver.lost = true;
    receiver.value = false;
    if (changed)
    {
        events.push_back({slot, kind, false, Link::Lost, 0, 0});
    }
}

void LinkTable::activate(int slot, Kind kind, bool enable, std::string const& uri, std::string const& sourceId, std::int64_t nowNs)
{
    std::vector<Event> events;
    {
        std::lock_guard lock{mutex_};
        auto& receiver = receivers_[{slot, kind}];
        bool const active = enable && !uri.empty() && !sourceId.empty();
        if (!active)
        {
            receiver = Receiver{};
        }
        else
        {
            bool const same = receiver.active && receiver.uri == uri && receiver.sourceId == sourceId;
            if (!same)
            {
                // A new source: no stale value; off until its state arrives (late join).
                receiver = Receiver{};
                receiver.active = true;
                receiver.uri = uri;
                receiver.sourceId = sourceId;
                receiver.lastNs = nowNs;
            }
        }
        events.push_back({slot, kind, receiver.value, linkOf(receiver), 0, 0});
    }
    emit(events);
}

void LinkTable::message(std::string const& uri, Message const& message, std::int64_t nowNs)
{
    std::vector<Event> events;
    {
        std::lock_guard lock{mutex_};
        for (auto& [key, receiver] : receivers_)
        {
            if (!receiver.active || receiver.uri != uri)
            {
                continue;
            }
            receiver.lastNs = nowNs;
            bool const wasLost = receiver.lost;
            bool const state = message.type == "state" && message.isBoolean && message.sourceId == receiver.sourceId;
            if (message.type == "shutdown" || message.type == "reboot")
            {
                // The source node goes away: lost until it is back (a reconnect follows).
                markLost(key.first, key.second, receiver, nowNs, events);
                continue;
            }
            receiver.lost = false;
            receiver.retryStepNs = kRetryFirstNs;
            if (state)
            {
                receiver.value = message.value;
                events.push_back({key.first, key.second, receiver.value, Link::Ok, message.originNs, message.creationNs});
            }
            else if (wasLost)
            {
                events.push_back({key.first, key.second, receiver.value, Link::Ok, 0, 0});
            }
        }
    }
    emit(events);
}

void LinkTable::connectionLost(std::string const& uri, std::int64_t nowNs)
{
    std::vector<Event> events;
    {
        std::lock_guard lock{mutex_};
        for (auto& [key, receiver] : receivers_)
        {
            if (receiver.active && receiver.uri == uri)
            {
                markLost(key.first, key.second, receiver, nowNs, events);
            }
        }
    }
    emit(events);
}

std::vector<std::string> LinkTable::tick(std::int64_t nowNs)
{
    std::vector<Event> events;
    std::vector<std::string> due;
    {
        std::lock_guard lock{mutex_};
        for (auto& [key, receiver] : receivers_)
        {
            if (!receiver.active)
            {
                continue;
            }
            if (!receiver.lost && nowNs - receiver.lastNs >= kLostAfterNs)
            {
                markLost(key.first, key.second, receiver, nowNs, events);
            }
            if (receiver.lost && nowNs >= receiver.retryAtNs)
            {
                bool seen = false;
                for (auto const& uri : due)
                {
                    seen = seen || uri == receiver.uri;
                }
                if (!seen)
                {
                    due.push_back(receiver.uri);
                }
            }
        }
    }
    emit(events);
    return due;
}

void LinkTable::resubscribed(std::string const& uri, std::int64_t nowNs)
{
    std::lock_guard lock{mutex_};
    for (auto& [key, receiver] : receivers_)
    {
        if (receiver.active && receiver.uri == uri && receiver.lost)
        {
            receiver.retryAtNs = nowNs + receiver.retryStepNs;
            receiver.retryStepNs = std::min(receiver.retryStepNs * 2, kRetryMaxNs);
            // A new connection gets its full 12 s before it counts as silent again.
            receiver.lastNs = nowNs;
        }
    }
}

std::vector<LinkTable::Subscription> LinkTable::subscriptions(std::string const& uri) const
{
    std::lock_guard lock{mutex_};
    std::vector<Subscription> out;
    for (auto const& [key, receiver] : receivers_)
    {
        if (receiver.active && receiver.uri == uri)
        {
            out.push_back({key.first, key.second, receiver.uri, receiver.sourceId});
        }
    }
    return out;
}

LinkTable::State LinkTable::state(int slot, Kind kind) const
{
    std::lock_guard lock{mutex_};
    auto const it = receivers_.find({slot, kind});
    if (it == receivers_.end())
    {
        return {};
    }
    return {it->second.active, it->second.value, linkOf(it->second)};
}
} // namespace lm::tally

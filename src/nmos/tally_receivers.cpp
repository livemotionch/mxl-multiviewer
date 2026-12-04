#include "nmos/tally_receivers.hpp"

#include <chrono>
#include <utility>

#include "cpprest/json.h"
#include "nmos/client_utils.h"
#include "nmos/connection_resources.h"
#include "nmos/event_type.h"
#include "nmos/events_ws_client.h"
#include "nmos/format.h"
#include "nmos/json_fields.h"
#include "nmos/media_type.h"
#include "nmos/node_resources.h"
#include "nmos/transport.h"
#include "pplx/pplx_utils.h"

namespace lm::tally
{
namespace
{
std::int64_t monotonicNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

utility::string_t us(std::string const& text)
{
    return utility::conversions::to_string_t(text);
}

std::string su(utility::string_t const& text)
{
    return utility::conversions::to_utf8string(text);
}

std::string stringField(web::json::value const& object, utility::string_t const& key)
{
    if (!object.is_object() || !object.has_field(key) || !object.at(key).is_string())
    {
        return {};
    }
    return su(object.at(key).as_string());
}
} // namespace

nmos::resource makeReceiver(nmos::id const& id, nmos::id const& deviceId, std::string const& label, std::string const& description, nmos::settings const& settings)
{
    using web::json::value;
    auto receiver = nmos::make_data_receiver(id, deviceId, nmos::transports::websocket, {}, nmos::media_types::application_json, {nmos::event_types::boolean}, settings);
    receiver.data[U("label")] = value::string(us(label));
    receiver.data[U("description")] = value::string(us(description));
    receiver.data[U("interface_bindings")] = value::array();
    receiver.data[U("tags")] = value::object();
    return receiver;
}

nmos::resource makeConnectionReceiver(nmos::id const& id, nmos::settings const& settings)
{
    using web::json::value;
    auto connection = nmos::make_connection_events_websocket_receiver(id, settings);
    // §4.2.1: one leg, the four parameters, none constrained (nmos-cpp limits
    // connection_authorization to false; the contract leaves it open, and it stays false).
    value leg = value::object();
    for (auto const* key : {U("connection_uri"), U("connection_authorization"), U("ext_is_07_source_id"), U("ext_is_07_rest_api_url")})
    {
        leg[key] = value::object();
    }
    connection.data[U("constraints")] = value::array({leg});
    return connection;
}

Receivers::Receivers(Callback callback, nmos::settings const& settings, slog::base_gate& gate)
    : table_(std::make_shared<LinkTable>(std::move(callback)))
    , gate_(gate)
    , chain_(pplx::task_from_result())
    , alive_(std::make_shared<std::atomic<bool>>(true))
{
    client_ = std::make_shared<nmos::events_ws_client>(nmos::make_websocket_client_config(settings, nmos::load_ca_certificates_handler{}, gate),
        nmos::fields::events_heartbeat_interval(settings), gate);
    std::weak_ptr<LinkTable> weak = table_;
    // Every message keeps its connection's receivers alive; boolean states set them. The
    // handlers run on the client's threads under its lock: they only touch the table.
    client_->set_message_handler([weak](web::uri const& uri, web::json::value const& json) {
        auto table = weak.lock();
        if (!table)
        {
            return;
        }
        if (auto const message = parseMessage(su(json.serialize())))
        {
            table->message(su(uri.to_string()), *message, monotonicNs());
        }
    });
    client_->set_close_handler([weak](web::uri const& uri, web::websockets::client::websocket_close_status, utility::string_t const&) {
        if (auto table = weak.lock())
        {
            table->connectionLost(su(uri.to_string()), monotonicNs());
        }
    });
}

Receivers::~Receivers()
{
    stop();
}

void Receivers::add(nmos::id const& receiverId, int slot, Kind kind)
{
    entries_.push_back(Entry{receiverId, slot, kind});
}

bool Receivers::owns(nmos::id const& receiverId) const
{
    return find(receiverId) != nullptr;
}

Receivers::Entry const* Receivers::find(nmos::id const& receiverId) const
{
    for (auto const& entry : entries_)
    {
        if (entry.receiverId == receiverId)
        {
            return &entry;
        }
    }
    return nullptr;
}

Receivers::Entry const* Receivers::find(int slot, Kind kind) const
{
    for (auto const& entry : entries_)
    {
        if (entry.slot == slot && entry.kind == kind)
        {
            return &entry;
        }
    }
    return nullptr;
}

bool Receivers::activated(nmos::resource const& resource, nmos::resource const& connection)
{
    auto const* entry = find(resource.id);
    if (entry == nullptr)
    {
        return false;
    }
    bool enable = false;
    std::string uri;
    std::string source;
    if (connection.data.has_field(U("active")))
    {
        auto const& active = connection.data.at(U("active"));
        enable = active.has_field(U("master_enable")) && active.at(U("master_enable")).is_boolean() && active.at(U("master_enable")).as_bool();
        if (active.has_field(U("transport_params")) && active.at(U("transport_params")).is_array() && active.at(U("transport_params")).size() > 0)
        {
            auto const& leg = active.at(U("transport_params")).at(0);
            uri = stringField(leg, U("connection_uri"));
            source = stringField(leg, U("ext_is_07_source_id"));
        }
    }
    // The table first: a connection the client closes for this change then has no
    // receiver left on it that its close could mark lost.
    table_->activate(entry->slot, entry->kind, enable, uri, source, monotonicNs());
    bool const active = enable && !uri.empty() && !source.empty();
    subscribe(*entry, active ? uri : std::string{}, active ? source : std::string{});
    return true;
}

void Receivers::subscribe(Entry const& entry, std::string const& uri, std::string const& sourceId)
{
    std::weak_ptr<LinkTable> weak = table_;
    auto client = client_;
    auto alive = alive_;
    auto const receiverId = entry.receiverId;
    std::lock_guard lock{chainMu_};
    // Each step waits for the one before (its connection open and its command sent). A
    // failed subscription (no connection) makes the receivers on that URI lost; the
    // watchdog makes the connection again.
    chain_ = chain_.then([client, alive, weak, receiverId, uri, sourceId](pplx::task<void> previous) {
        try
        {
            previous.get();
        }
        catch (...)
        {
        }
        if (!alive->load())
        {
            return pplx::task_from_result();
        }
        if (uri.empty())
        {
            return client->unsubscribe(receiverId).then([](pplx::task<void> done) {
                try
                {
                    done.get();
                }
                catch (...)
                {
                }
            });
        }
        return client->subscribe(receiverId, web::uri(us(uri)), us(sourceId)).then([weak, uri](pplx::task<void> done) {
            try
            {
                done.get();
            }
            catch (...)
            {
                if (auto table = weak.lock())
                {
                    table->connectionLost(uri, monotonicNs());
                }
            }
        });
    });
}

void Receivers::resubscribe(std::string const& uri)
{
    auto const subscriptions = table_->subscriptions(uri);
    table_->resubscribed(uri, monotonicNs());
    // Dropping every subscription on the URI closes that (dead) connection; subscribing
    // them again opens a new one and sends the full list.
    for (auto const& sub : subscriptions)
    {
        if (auto const* entry = find(sub.slot, sub.kind))
        {
            subscribe(*entry, {}, {});
        }
    }
    {
        // nmos-cpp's client finds a connection by its URI, also in the close handler of the
        // old one: let that close finish before the new connection to the same URI is made.
        auto alive = alive_;
        std::lock_guard lock{chainMu_};
        chain_ = chain_.then([alive](pplx::task<void> previous) {
            try
            {
                previous.get();
            }
            catch (...)
            {
            }
            return alive->load() ? pplx::complete_after(std::chrono::milliseconds(300)) : pplx::task_from_result();
        });
    }
    for (auto const& sub : subscriptions)
    {
        if (auto const* entry = find(sub.slot, sub.kind))
        {
            subscribe(*entry, sub.uri, sub.sourceId);
        }
    }
}

void Receivers::start()
{
    if (running_.exchange(true))
    {
        return;
    }
    thread_ = std::thread([this] { loop(); });
}

void Receivers::loop()
{
    while (running_.load())
    {
        for (auto const& uri : table_->tick(monotonicNs()))
        {
            resubscribe(uri);
        }
        for (int i = 0; i < 5 && running_.load(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

void Receivers::stop()
{
    running_.store(false);
    if (thread_.joinable())
    {
        thread_.join();
    }
    if (!alive_->exchange(false))
    {
        return;
    }
    // Steps still on the chain see `alive_` false and do nothing; they hold the client.
    try
    {
        client_->close().wait();
    }
    catch (...)
    {
    }
}
} // namespace lm::tally

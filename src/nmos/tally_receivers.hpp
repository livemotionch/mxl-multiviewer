#pragma once

// IS-07 tally receivers on nmos-cpp (Livemotion, lm-mxl-stack docs/tally-is07.md §4.2.1):
// two boolean receivers per slot ("<prefix> {n} Tally Program" / "... Preview"),
// transport urn:x-nmos:transport:websocket, activated over IS-05, one nmos-cpp
// events_ws_client for every WebSocket. The link logic is LinkTable (tally_link.hpp).
//
// Only node.cpp includes this (nmos-cpp, C++17). No type of this repository is used, so the
// replay fork's copy can become the same file.

#include "nmos/tally_link.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <pplx/pplxtasks.h>

#include "nmos/model.h"
#include "nmos/resource.h"
#include "nmos/settings.h"

namespace slog
{
class base_gate;
}

namespace nmos
{
class events_ws_client;
}

namespace lm::tally
{
// The IS-04 receiver of §4.2.1 (format data, transport websocket, caps application/json and
// boolean events, no interface bindings, no tags) and its IS-05 connection resource (one leg,
// constraints connection_uri, connection_authorization, ext_is_07_source_id and
// ext_is_07_rest_api_url, all unconstrained). Inserted into the model by the caller.
nmos::resource makeReceiver(nmos::id const& id, nmos::id const& deviceId, std::string const& label, std::string const& description, nmos::settings const& settings);
nmos::resource makeConnectionReceiver(nmos::id const& id, nmos::settings const& settings);

class Receivers
{
public:
    // `settings` and `gate` must outlive this object (the node's).
    Receivers(Callback callback, nmos::settings const& settings, slog::base_gate& gate);
    ~Receivers();
    Receivers(Receivers const&) = delete;
    Receivers& operator=(Receivers const&) = delete;

    // Declares which receiver id is which slot and kind.
    void add(nmos::id const& receiverId, int slot, Kind kind);
    [[nodiscard]] bool owns(nmos::id const& receiverId) const;

    // The node's connection activation callback: true when `resource` is one of these
    // receivers (then it was handled). Runs under the model's lock; it does not take it.
    bool activated(nmos::resource const& resource, nmos::resource const& connection);

    // The watchdog: 12 s silence → lost, reconnects with backoff. stop() closes every
    // connection.
    void start();
    void stop();

    [[nodiscard]] LinkTable const& table() const { return *table_; }

private:
    struct Entry
    {
        nmos::id receiverId;
        int slot;
        Kind kind;
    };
    Entry const* find(nmos::id const& receiverId) const;
    Entry const* find(int slot, Kind kind) const;
    void subscribe(Entry const& entry, std::string const& uri, std::string const& sourceId);
    void resubscribe(std::string const& uri);
    void loop();

    std::shared_ptr<LinkTable> table_;
    slog::base_gate& gate_;
    std::shared_ptr<nmos::events_ws_client> client_;
    std::vector<Entry> entries_;
    // Client operations run one after another on this chain: nmos-cpp's client sends a
    // second subscription on a connection that is still opening, which fails.
    std::mutex chainMu_;
    pplx::task<void> chain_;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::atomic<bool> running_{false};
    std::thread thread_;
};
} // namespace lm::tally

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "config/config.hpp"
#include "nmos/tally_link.hpp"

namespace mv
{
class NmosNode
{
public:
    using RouteFn = std::function<void(int input, bool video, bool enable, std::string domainId, std::string flowId, std::string senderId)>;

    NmosNode(Config config, RouteFn route);
    ~NmosNode();

    // IS-07 tally receivers (Livemotion): called per input and kind on every change of its
    // value or link. Set before start().
    void setTallyCallback(lm::tally::Callback callback);

    void start();
    void stop();
    [[nodiscard]] bool registered() const;
    [[nodiscard]] std::string summary() const;
    void updateOutputFlow(int head, std::string const& videoFlowId, std::string const& audioFlowId, VideoFormat const& format);
    // Shows a route restored at startup in the receiver's IS-05 active and staged
    // documents and its IS-04 subscription. Does not call the route callback.
    void restoreRoute(int input, bool video, bool enable, std::string const& domainId, std::string const& flowId, std::string const& senderId);

    // Livemotion, updates without interruption (src/app/handover.hpp). Before start(): the node
    // runs its Node and Connection APIs but does not register (a standby: its ids are the running
    // one's) until startRegistration(); then it registers within about a second. A node that never
    // registered does not wait for the registry at stop().
    void deferRegistration();
    void startRegistration();
    // Before start(): an IS-05 PATCH is refused (500, the reason) while `refuses` answers one
    // (a standby, frozen or handed over).
    void setControlGuard(std::function<char const*()> refuses);
    // The IS-05 `active` documents of the activated IS-07 tally receivers, as a JSON array
    // [{"receiver_id", "active"}]; "[]" without NMOS.
    [[nodiscard]] std::string tallyConnections() const;
    // Activates the tally receivers as tallyConnections() of another process had them (and
    // deactivates the others); the warnings.
    std::vector<std::string> restoreTallyConnections(std::string const& json);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace mv

#include <doctest/doctest.h>

#include "app/runtime.hpp"
#include "nmos/tally_link.hpp"

#include <string>
#include <vector>

using namespace lm::tally;

namespace
{
struct Seen
{
    int slot;
    Kind kind;
    bool value;
    Link link;
    std::int64_t origin;
    std::int64_t creation;
};

constexpr std::int64_t kS = 1'000'000'000;

std::string const kUri = "ws://10.0.0.1:7105/x-nmos/events/ws";
std::string const kSrcA = "aaaaaaaa-0000-0000-0000-000000000001";
std::string const kSrcB = "bbbbbbbb-0000-0000-0000-000000000002";

Message state(std::string const& source, bool value, std::int64_t origin = 0, std::int64_t creation = 0)
{
    Message m;
    m.type = "state";
    m.sourceId = source;
    m.eventType = "boolean";
    m.isBoolean = true;
    m.value = value;
    m.originNs = origin;
    m.creationNs = creation;
    return m;
}

Message health()
{
    Message m;
    m.type = "health";
    return m;
}
} // namespace

TEST_CASE("IS-07 TAI timestamps")
{
    CHECK(parseTaiTimestamp("1700000037:500").value() == 1700000037LL * kS + 500);
    CHECK(parseTaiTimestamp("0:0").value() == 0);
    CHECK_FALSE(parseTaiTimestamp("12").has_value());
    CHECK_FALSE(parseTaiTimestamp("12:").has_value());
    CHECK_FALSE(parseTaiTimestamp("a:1").has_value());
    CHECK_FALSE(parseTaiTimestamp("1:1000000000").has_value());
    CHECK(formatTaiTimestamp(1700000037LL * kS + 42) == "1700000037:42");
}

TEST_CASE("IS-07 messages: boolean state, health, others")
{
    auto const m = parseMessage(R"({"identity":{"source_id":"s1","flow_id":"f1"},"event_type":"boolean",)"
                                R"("timing":{"creation_timestamp":"100:5","origin_timestamp":"99:7"},"payload":{"value":true},"message_type":"state"})");
    REQUIRE(m.has_value());
    CHECK(m->type == "state");
    CHECK(m->sourceId == "s1");
    CHECK(m->isBoolean);
    CHECK(m->value);
    CHECK(m->originNs == 99 * kS + 7);
    CHECK(m->creationNs == 100 * kS + 5);

    auto const h = parseMessage(R"({"message_type":"health","timing":{"origin_timestamp":"1:0","creation_timestamp":"1:1"}})");
    REQUIRE(h.has_value());
    CHECK(h->type == "health");

    auto const n = parseMessage(R"({"identity":{"source_id":"s1"},"event_type":"number","payload":{"value":3,"scale":1},"message_type":"state"})");
    REQUIRE(n.has_value());
    CHECK_FALSE(n->isBoolean);

    CHECK_FALSE(parseMessage("not json").has_value());
    CHECK_FALSE(parseMessage(R"({"payload":{"value":true}})").has_value());
    CHECK_FALSE(parseMessage(R"({"message_type":"state","payload":{"value":true}})").has_value());
}

TEST_CASE("tally link: late join, state, other sources, re-activation without a stale value, deactivation")
{
    std::vector<Seen> seen;
    LinkTable table([&](int slot, Kind kind, bool value, Link link, std::int64_t o, std::int64_t c) { seen.push_back({slot, kind, value, link, o, c}); });

    // Activated: link ok, off until the state arrives (late join).
    table.activate(3, Kind::Program, true, kUri, kSrcA, 0);
    REQUIRE(seen.size() == 1);
    CHECK(seen.back().slot == 3);
    CHECK(seen.back().kind == Kind::Program);
    CHECK_FALSE(seen.back().value);
    CHECK(seen.back().link == Link::Ok);

    table.message(kUri, state(kSrcA, true, 10, 11), 1 * kS);
    REQUIRE(seen.size() == 2);
    CHECK(seen.back().value);
    CHECK(seen.back().origin == 10);
    CHECK(seen.back().creation == 11);
    CHECK(table.state(3, Kind::Program).value);

    // Another source on the same connection does not touch it; a message on another URI neither.
    table.message(kUri, state(kSrcB, false), 2 * kS);
    table.message("ws://other/x-nmos/events/ws", state(kSrcA, false), 2 * kS);
    CHECK(seen.size() == 2);
    CHECK(table.state(3, Kind::Program).value);

    // Re-activated to another source: off at once (no stale value), then the new source's state.
    table.activate(3, Kind::Program, true, kUri, kSrcB, 3 * kS);
    CHECK_FALSE(seen.back().value);
    CHECK(seen.back().link == Link::Ok);
    table.message(kUri, state(kSrcA, true), 3 * kS);
    CHECK_FALSE(table.state(3, Kind::Program).value);
    table.message(kUri, state(kSrcB, true), 3 * kS);
    CHECK(table.state(3, Kind::Program).value);

    // The same activation again keeps the value.
    table.activate(3, Kind::Program, true, kUri, kSrcB, 4 * kS);
    CHECK(seen.back().value);

    // Deactivated: off, link none.
    table.activate(3, Kind::Program, false, kUri, kSrcB, 5 * kS);
    CHECK_FALSE(seen.back().value);
    CHECK(seen.back().link == Link::None);
    CHECK(table.subscriptions(kUri).empty());
}

TEST_CASE("tally link: lost after 12 s of silence or a failed connection, retried with backoff, back on a message")
{
    std::vector<Seen> seen;
    LinkTable table([&](int slot, Kind kind, bool value, Link link, std::int64_t o, std::int64_t c) { seen.push_back({slot, kind, value, link, o, c}); });
    table.activate(1, Kind::Program, true, kUri, kSrcA, 0);
    table.activate(1, Kind::Preview, true, kUri, kSrcB, 0);
    table.message(kUri, state(kSrcA, true), 1 * kS);

    // Health answers keep the link up.
    for (int t = 5; t <= 30; t += 5)
    {
        table.message(kUri, health(), t * kS);
        CHECK(table.tick(t * kS).empty());
    }
    CHECK(table.state(1, Kind::Program).link == Link::Ok);

    // 12 s without a message: both lost, off; the URI is due for a new connection at once.
    CHECK(table.tick(41 * kS).empty());
    auto const due = table.tick(42 * kS);
    REQUIRE(due.size() == 1);
    CHECK(due[0] == kUri);
    CHECK(table.state(1, Kind::Program).link == Link::Lost);
    CHECK_FALSE(table.state(1, Kind::Program).value);
    CHECK(table.state(1, Kind::Preview).link == Link::Lost);
    CHECK(table.subscriptions(kUri).size() == 2);

    // Backoff: 1 s, then 2 s.
    table.resubscribed(kUri, 42 * kS);
    CHECK(table.tick(42 * kS + kS / 2).empty());
    CHECK(table.tick(43 * kS).size() == 1);
    table.resubscribed(kUri, 43 * kS);
    CHECK(table.tick(44 * kS).empty());
    CHECK(table.tick(45 * kS).size() == 1);

    // The state comes with the new subscription: back, with the value.
    seen.clear();
    table.message(kUri, state(kSrcA, true), 46 * kS);
    CHECK(table.state(1, Kind::Program).link == Link::Ok);
    CHECK(table.state(1, Kind::Program).value);
    CHECK(table.state(1, Kind::Preview).link == Link::Ok);
    CHECK_FALSE(table.state(1, Kind::Preview).value);
    CHECK(seen.size() == 2);

    // A closed connection: lost at once.
    table.connectionLost(kUri, 50 * kS);
    CHECK(table.state(1, Kind::Program).link == Link::Lost);
    CHECK_FALSE(table.state(1, Kind::Program).value);
    CHECK(table.tick(50 * kS).size() == 1);

    // A connection that closes for a receiver no longer on it changes nothing.
    table.activate(1, Kind::Program, false, {}, {}, 51 * kS);
    table.activate(1, Kind::Preview, false, {}, {}, 51 * kS);
    seen.clear();
    table.connectionLost(kUri, 52 * kS);
    CHECK(seen.empty());
    CHECK(table.tick(70 * kS).empty());
}

TEST_CASE("tally link: the source node shutting down is lost")
{
    LinkTable table(nullptr);
    table.activate(2, Kind::Program, true, kUri, kSrcA, 0);
    table.message(kUri, state(kSrcA, true), 1 * kS);
    Message bye;
    bye.type = "shutdown";
    table.message(kUri, bye, 2 * kS);
    CHECK(table.state(2, Kind::Program).link == Link::Lost);
    CHECK_FALSE(table.state(2, Kind::Program).value);
}

TEST_CASE("IS-07 tally drives the lamps: Program right red, Preview left green; TSL and PUT ignored meanwhile")
{
    mv::Config config;
    config.maxInputs = 4;
    config.outputs = 1;
    config.heads.resize(1);
    mv::RuntimeModel runtime(config);
    auto view = [&](int n) { return runtime.inputs()[static_cast<std::size_t>(n - 1)]; };

    CHECK(mv::tallyStateJson(view(1)) == R"({"program":false,"preview":false,"link":"none","path":"none"})");

    // PUT /api/v1/tally before IS-07: path api.
    CHECK(runtime.setTallyColours(1, 2, 1, 0));
    CHECK(view(1).tallyPath == "api");
    CHECK(view(1).tallyProgram);
    CHECK(view(1).tallyPreview);

    // IS-07 activated (off until the state comes), then Program on.
    runtime.setIs07Tally(1, true, true, false, false);
    CHECK(view(1).tslRh == 0);
    CHECK(view(1).tslLh == 0);
    CHECK(view(1).tallyPath == "is07");
    CHECK(view(1).tallyLink == "ok");
    runtime.setIs07Tally(1, true, true, true, false);
    CHECK(view(1).tslRh == 1);
    CHECK(view(1).tslLh == 0);
    CHECK(view(1).tally == 1);
    CHECK(view(1).tslTextTally == 0);
    CHECK(mv::tallyStateJson(view(1)) == R"({"program":true,"preview":false,"link":"ok","path":"is07"})");

    // Preview on as well: left lamp green, border still red (RH).
    runtime.setIs07Tally(1, false, true, true, false);
    CHECK(view(1).tslLh == 2);
    CHECK(view(1).tslRh == 1);
    CHECK(view(1).tally == 1);

    // TSL and PUT for this input are ignored; the TSL label text still applies.
    mv::TallyUpdate tsl;
    tsl.lh = 0;
    tsl.rh = 0;
    tsl.text = 3;
    tsl.textValue = "CAM 1";
    runtime.setTally(1, tsl);
    CHECK(view(1).tslRh == 1);
    CHECK(view(1).tslTextTally == 0);
    CHECK(view(1).tslText == "CAM 1");
    CHECK_FALSE(runtime.setTallyColours(1, 0, 0, 0));
    CHECK(view(1).tslRh == 1);
    CHECK(view(1).tallyPath == "is07");
    // Other inputs still take TSL.
    tsl.rh = 1;
    runtime.setTally(2, tsl);
    CHECK(view(2).tslRh == 1);
    CHECK(view(2).tallyPath == "tsl");

    // Lost: lamps and border off, link lost (TALLY LOST), path stays is07, TSL still ignored.
    runtime.setIs07Tally(1, true, true, false, true);
    CHECK(view(1).tslRh == 0);
    CHECK(view(1).tslLh == 0);
    CHECK(view(1).tally == 0);
    CHECK(mv::tallyStateJson(view(1)) == R"({"program":false,"preview":false,"link":"lost","path":"is07"})");
    CHECK_FALSE(runtime.setTallyColours(1, 2, 1, 0));

    // Back: the state again.
    runtime.setIs07Tally(1, true, true, true, false);
    CHECK(view(1).tslRh == 1);
    CHECK(view(1).tslLh == 2);
    CHECK(view(1).tallyLink == "ok");

    // Both deactivated: off, link none; PUT applies again.
    runtime.setIs07Tally(1, true, false, false, false);
    CHECK(view(1).tallyPath == "is07");
    runtime.setIs07Tally(1, false, false, false, false);
    CHECK(mv::tallyStateJson(view(1)) == R"({"program":false,"preview":false,"link":"none","path":"none"})");
    CHECK(view(1).tslLh == 0);
    CHECK(runtime.setTallyColours(1, 0, 1, 0));
    CHECK(view(1).tslRh == 1);
}

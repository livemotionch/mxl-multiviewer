#include <doctest/doctest.h>

#include "app/handover.hpp"
#include "app/runtime.hpp"
#include "config/store.hpp"
#include "layout/book.hpp"
#include "layout/model.hpp"
#include "util/jsonutil.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

using namespace mv;

namespace
{
picojson::value parsed(std::string const& text)
{
    std::string error;
    auto value = json::parse(text, error);
    REQUIRE(error.empty());
    return value;
}

Config configOf(std::map<std::string, std::string> extra = {})
{
    extra.emplace("NMOS_ENABLE", "false");
    extra.emplace("MV_BACKEND", "cpu");
    extra.emplace("MV_OUTPUTS", "2");
    extra.emplace("MV_MAX_INPUTS", "4");
    ConfigStore store(extra, std::nullopt);
    return store.effectiveConfig();
}

// One multiviewer process as the handover sees it: its runtime, layout book and fake engine
// and NMOS node (routes, labels, tally connections).
struct Process
{
    Config cfg;
    RuntimeModel runtime;
    mxl_handover::Handover handover;
    LayoutBookStore layouts;
    std::mutex control;
    std::vector<RouteState> routes;
    std::vector<SenderLabelState> labels;
    std::string tally = "[]";
    std::string restoredTally;
    int warmUps = 0;
    int registered = 0;
    std::uint64_t index = 1000;
    std::pair<std::uint32_t, std::uint32_t> rate{50, 1};
    MultiviewerFunction function;

    explicit Process(mxl_handover::Start start, std::string const& layoutsPath = "")
        : cfg(configOf())
        , runtime(cfg)
        , handover(start)
        , layouts(cfg.maxInputs, cfg.activeLayout, layoutsPath, [this] { return handover.owns_state(); })
        , function(cfg, runtime, layouts, control, hooks())
    {
    }

    HandoverHooks hooks()
    {
        HandoverHooks h;
        h.grainIndex = [this] { return index; };
        h.grainRate = [this] { return rate; };
        h.setGrainRate = [this](std::uint32_t n, std::uint32_t d) { rate = {n, d}; };
        h.routes = [this] { return routes; };
        h.applyRoute = [this](RouteState const& route) {
            for (auto& have : routes)
            {
                if (have.input == route.input && have.video == route.video)
                {
                    have = route;
                    return;
                }
            }
            routes.push_back(route);
        };
        h.labels = [this] { return labels; };
        h.setLabels = [this](std::vector<SenderLabelState> const& set) { labels = set; };
        h.tallyConnections = [this] { return tally; };
        h.restoreTallyConnections = [this](std::string const& json) {
            restoredTally = json;
            return std::vector<std::string>{};
        };
        h.warmUp = [this] { ++warmUps; };
        h.registerNmos = [this] { ++registered; };
        return h;
    }

    mxl_handover::Response post(std::string const& path, std::string const& body = "{}")
    {
        return mxl_handover::handle(handover, function, "POST", "/api/v1/handover" + path, body);
    }
    picojson::value status()
    {
        auto const r = mxl_handover::handle(handover, function, "GET", "/api/v1/handover", "");
        REQUIRE(r.status == 200);
        return parsed(r.body);
    }
};

std::string layoutDoc(std::string const& name, int input)
{
    return R"({"version":1,"name":")" + name + R"(","background":"#203040","tiles":[{"id":"a","input":)" + std::to_string(input) +
           R"(,"rect":{"x":0,"y":0,"w":0.5,"h":0.5},"umd_source":"manual","umd_text":"Cam )" + std::to_string(input) +
           R"("},{"id":"c","content":"clock","rect":{"x":0.5,"y":0,"w":0.5,"h":0.5}}]})";
}

std::string tempDir(char const* name)
{
    auto const dir = std::filesystem::temp_directory_path() / (std::string("mv-handover-") + name + "-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir.string();
}
} // namespace

TEST_CASE("handover snapshot: JSON round trip")
{
    MultiviewerSnapshot a;
    a.version = "1.5.1-lm.5";
    a.rateNum = 60000;
    a.rateDen = 1001;
    a.layouts = R"({"active":"2x2","layouts":[]})";
    a.heads = {HandoverHead{1, "quad", "none", 3, 2, "1920x1080p50"}, HandoverHead{2, "2x2", "burned", 0, 16, "1280x720p50"}};
    TallyHold tally;
    tally.lh = 2;
    tally.rh = 1;
    tally.textTally = 3;
    tally.path = "api";
    TallyHold is07;
    is07.is07Active = {true, true};
    is07.is07Value = {true, false};
    is07.is07Lost = {false, true};
    a.tally = {HandoverInputTally{1, tally}, HandoverInputTally{3, is07}};
    a.labels = {SenderLabelState{2, "5e000001-0000-4000-8000-000000000001", "CAM 2"}};
    a.routes = {RouteState{1, true, true, "d", "f", "s"}, RouteState{1, false, false, "", "f2", ""}};
    a.tallyConnections = R"([{"receiver_id":"x","active":{"master_enable":true}}])";
    MultiviewerSnapshot b;
    REQUIRE_FALSE(parseSnapshot(snapshotJson(a), b));
    CHECK(b.version == a.version);
    CHECK(b.rateNum == 60000);
    CHECK(b.rateDen == 1001);
    CHECK(parsed(b.layouts) == parsed(a.layouts));
    CHECK(b.heads == a.heads);
    CHECK(b.tally == a.tally);
    CHECK(b.labels == a.labels);
    REQUIRE(b.routes.size() == 2);
    CHECK(b.routes[0].input == 1);
    CHECK(b.routes[0].enable);
    CHECK(b.routes[0].senderId == "s");
    CHECK_FALSE(b.routes[1].video);
    CHECK(b.routes[1].flowId == "f2");
    CHECK(parsed(b.tallyConnections) == parsed(a.tallyConnections));

    // 1.5.1-lm.4 sent no grain_rate: none (the standby keeps its own).
    MultiviewerSnapshot old;
    REQUIRE_FALSE(parseSnapshot(R"({"version":"1.5.1-lm.4","layouts":{"active":"2x2","layouts":[]},"heads":[]})", old));
    CHECK(old.rateNum == 0);
    CHECK(old.rateDen == 0);

    MultiviewerSnapshot c;
    CHECK(parseSnapshot("not json", c).has_value());
    CHECK(parseSnapshot("[]", c).has_value());
    CHECK(parseSnapshot(R"({"heads":[]})", c).has_value());
}

TEST_CASE("handover: freeze, load, release, activate, register between two processes")
{
    Process a(mxl_handover::Start::active);
    Process b(mxl_handover::Start::standby);
    Layout show;
    REQUIRE_FALSE(parseLayout(layoutDoc("show", 3), show, 4));
    REQUIRE_FALSE(a.layouts.upsert(show));
    a.runtime.setHeadLayout(1, "show");
    a.runtime.setHeadOverlay(2, "none");
    a.runtime.setHeadAudio(1, 3, a.runtime.headAudioChannels(1));
    CHECK(a.runtime.setTallyColours(1, 2, 1, 1));
    a.runtime.setIs07Tally(2, true, true, true, false);
    a.routes = {RouteState{1, true, true, "dom", "flow-1", "sender-1"}, RouteState{2, true, true, "dom", "flow-2", ""}};
    a.labels = {SenderLabelState{1, "sender-1", "CAM 1"}};
    a.tally = R"([{"receiver_id":"t1","active":{"master_enable":true}}])";
    // The standby has an old route of input 2 and one input 1 no longer has.
    b.routes = {RouteState{2, true, true, "dom", "flow-old", ""}, RouteState{4, true, true, "dom", "flow-4", ""}};

    CHECK(std::string(b.status().get("phase").get<std::string>()) == "standby");
    CHECK(std::string(a.status().get("phase").get<std::string>()) == "active");
    CHECK(a.status().get("busy").get<bool>() == false);
    // A standby refuses control and doesn't save its book.
    auto const refused = mxl_handover::guard(b.handover, "PUT", "/api/v1/layouts/x");
    CHECK(refused.handled);
    CHECK(refused.status == 503);
    CHECK(refused.retry_after);
    CHECK_FALSE(mxl_handover::guard(b.handover, "GET", "/api/v1/layouts").handled);
    CHECK_FALSE(b.handover.owns_state());

    // freeze: control refused on A from here, its state answered.
    auto const frozen = a.post("/freeze", R"({"timeout_ms":20000})");
    REQUIRE(frozen.status == 200);
    CHECK(mxl_handover::guard(a.handover, "POST", "/api/v1/layouts/show/activate").status == 503);
    auto const body = parsed(frozen.body);
    CHECK(body.get("index").get<double>() == 1000);
    auto const snapshot = body.get("snapshot").serialize();

    auto const loaded = b.post("/load", snapshot);
    REQUIRE(loaded.status == 200);
    CHECK(parsed(loaded.body).get("warnings").get<picojson::array>().empty());
    CHECK(b.warmUps == 1);
    // What shapes the heads' pixels is A's now.
    CHECK(parsed(b.layouts.json()) == parsed(a.layouts.json()));
    CHECK(b.runtime.headLayout(1) == "show");
    CHECK(b.layouts.layout("show")->background == "#203040");
    CHECK_FALSE(b.runtime.headOverlayBurned(2));
    CHECK(b.runtime.headOverlayBurned(1));
    CHECK(b.runtime.headAudioFollow(1) == 3);
    for (int input = 1; input <= 4; ++input)
    {
        CHECK(b.runtime.tallyHold(input) == a.runtime.tallyHold(input));
    }
    auto const inputs = b.runtime.inputs();
    CHECK(inputs[0].tallyPath == "api");
    CHECK(inputs[0].tally == a.runtime.inputs()[0].tally);
    CHECK(inputs[1].tallyPath == "is07");
    CHECK(inputs[1].tallyProgram);
    CHECK(inputs[1].rhTally == 1);
    CHECK(b.labels == a.labels);
    CHECK(parsed(b.restoredTally) == parsed(a.tally));
    // Routes: A's, and B's route of input 4 cleared.
    REQUIRE(b.routes.size() == 3);
    for (auto const& route : b.routes)
    {
        if (route.input == 2)
        {
            CHECK(route.flowId == "flow-2");
        }
        if (route.input == 4)
        {
            CHECK_FALSE(route.enable);
            CHECK(route.flowId.empty());
        }
    }

    // Grain `at`: A writes below it, B from it.
    b.handover.set_ready(true);
    CHECK(b.status().get("ready").get<bool>());
    CHECK(a.post("/release", R"({"at":1001})").status == 409);
    REQUIRE(a.post("/release", R"({"at":1050})").status == 200);
    REQUIRE(b.post("/activate", R"({"at":1050})").status == 200);
    CHECK(a.handover.writes(1049));
    CHECK_FALSE(a.handover.writes(1050));
    CHECK_FALSE(b.handover.writes(1049));
    CHECK(b.handover.writes(1050));
    CHECK(b.handover.warms());
    CHECK_FALSE(a.handover.warms());
    a.handover.wrote(1049);
    b.handover.wrote(1050);
    CHECK(std::string(a.status().get("phase").get<std::string>()) == "released");
    CHECK(std::string(b.status().get("phase").get<std::string>()) == "active");
    CHECK_FALSE(a.handover.owns_state());
    CHECK(b.handover.owns_state());
    CHECK(a.registered == 0);
    REQUIRE(b.post("/register").status == 200);
    CHECK(b.registered == 1);
    REQUIRE(b.post("/register").status == 200);
    CHECK(b.registered == 1);
    CHECK_FALSE(mxl_handover::guard(b.handover, "PUT", "/api/v1/layouts/x").handled);
}

TEST_CASE("handover: a snapshot that doesn't fit loads with warnings; a broken one fails")
{
    Process a(mxl_handover::Start::active);
    Process b(mxl_handover::Start::standby);
    auto taken = a.function.capture();
    taken.heads.push_back(HandoverHead{7, "2x2", "burned", 1, 2, "1920x1080p50"});
    taken.heads[0].layout = "gone";
    taken.heads[1].audioChannels = 16;
    taken.routes.push_back(RouteState{9, true, true, "d", "f", ""});
    auto const loaded = b.function.load(snapshotJson(taken));
    REQUIRE_FALSE(loaded.error);
    CHECK(loaded.warnings.size() == 4);

    auto const failed = b.post("/load", "{\"heads\":[]}");
    CHECK(failed.status == 422);
    CHECK(parsed(failed.body).get("code").get<std::string>() == "load_failed");
    CHECK_FALSE(b.handover.is_loaded());
}

TEST_CASE("handover: a standby and one that handed over don't write the layout file")
{
    auto const dir = tempDir("book");
    auto const path = dir + "/layouts.json";
    {
        Process b(mxl_handover::Start::standby, path);
        Layout layout;
        REQUIRE_FALSE(parseLayout(layoutDoc("standby", 1), layout, 4));
        REQUIRE_FALSE(b.layouts.upsert(layout));
        b.layouts.saveHead(1, "standby");
        CHECK_FALSE(std::filesystem::exists(path));
        CHECK_FALSE(b.layouts.persist());
        // Taken over: its book is the file's from now on.
        b.handover.set_ready(true);
        REQUIRE(b.post("/load", snapshotJson(b.function.capture())).status == 200);
        REQUIRE(b.post("/activate", R"({"at":1010})").status == 200);
        CHECK(b.handover.owns_state());
        CHECK(b.layouts.persist());
        REQUIRE(std::filesystem::exists(path));
    }
    {
        Process a(mxl_handover::Start::active, path);
        CHECK(a.layouts.has("standby"));
        REQUIRE(a.post("/freeze").status == 200);
        REQUIRE(a.post("/release", R"({"at":1010})").status == 200);
        std::filesystem::remove(path);
        Layout layout;
        REQUIRE_FALSE(parseLayout(layoutDoc("late", 2), layout, 4));
        REQUIRE_FALSE(a.layouts.upsert(layout));
        CHECK_FALSE(std::filesystem::exists(path));
        // abort: it writes again and owns its state.
        REQUIRE(a.post("/abort").status == 200);
        CHECK(a.handover.owns_state());
        CHECK(a.layouts.persist());
        CHECK(std::filesystem::exists(path));
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("handover: tally hold round trip on the runtime")
{
    auto const cfg = configOf();
    RuntimeModel a(cfg);
    RuntimeModel b(cfg);
    CHECK(a.setTallyColours(1, 3, 0, 2));
    CHECK(a.setTallyColours(3, 0, 1, 0));
    a.setIs07Tally(2, false, true, true, false);
    a.setIs07Tally(4, true, true, false, true);
    for (int input = 1; input <= 4; ++input)
    {
        b.restoreTally(input, a.tallyHold(input));
    }
    auto const ia = a.inputs();
    auto const ib = b.inputs();
    for (std::size_t i = 0; i < 4; ++i)
    {
        CHECK(ib[i].tally == ia[i].tally);
        CHECK(ib[i].lhTally == ia[i].lhTally);
        CHECK(ib[i].rhTally == ia[i].rhTally);
        CHECK(ib[i].textTally == ia[i].textTally);
        CHECK(ib[i].tallyLink == ia[i].tallyLink);
        CHECK(ib[i].tallyPath == ia[i].tallyPath);
        CHECK(b.tallyHold(static_cast<int>(i) + 1) == a.tallyHold(static_cast<int>(i) + 1));
    }
    CHECK(ib[3].tallyLink == "lost");
    CHECK(ib[1].lhTally == 2);
    CHECK(ib[0].tally == 2);
}

TEST_CASE("handover: a 1.5.1-lm.5 snapshot with TSL tally and a TSL caption loads; the TSL part is ignored")
{
    // As 1.5.1-lm.5 freezes: per input the TSL label (`text`) and TSL colours (`path` "tsl"),
    // a tile whose caption came from TSL.
    Process b(mxl_handover::Start::standby);
    std::string const snapshot = R"({"version":"1.5.1-lm.5","grain_rate":{"numerator":50,"denominator":1},
      "layouts":{"version":1,"active":"tsl-wall","preset_revision":2,"heads":{"1":"tsl-wall"},"start_layouts":{},"layouts":[{"version":1,"name":"tsl-wall","tiles":[
        {"id":"a","input":1,"rect":{"x":0,"y":0,"w":0.5,"h":0.5},"umd_source":"tsl"},
        {"id":"b","input":2,"rect":{"x":0.5,"y":0,"w":0.5,"h":0.5},"umd_source":"tsl","umd_text":"Fallback"}]}]},
      "heads":[{"head":1,"layout":"tsl-wall","overlay":"burned","audio_follow":0,"audio_channels":2,"format":""},
               {"head":2,"layout":"tsl-wall","overlay":"burned","audio_follow":0,"audio_channels":2,"format":""}],
      "tally":[{"input":1,"text":"Kamera 1","lh":2,"rh":1,"text_tally":3,"path":"tsl","is07_active":[false,false],"is07_value":[false,false],"is07_lost":[false,false]},
               {"input":2,"text":"TSL label","lh":0,"rh":1,"text_tally":0,"path":"api","is07_active":[false,false],"is07_value":[false,false],"is07_lost":[false,false]},
               {"input":3,"text":"PTZ","lh":0,"rh":0,"text_tally":0,"path":"is07","is07_active":[true,false],"is07_value":[true,false],"is07_lost":[false,false]}],
      "labels":[],"routes":[],"tally_connections":[]})";
    // Colours the standby had of its own before: the load leaves none on input 1.
    CHECK(b.runtime.setTallyColours(1, 3, 3, 3));
    auto const loaded = b.post("/load", snapshot);
    REQUIRE(loaded.status == 200);
    CHECK(parsed(loaded.body).get("warnings").get<picojson::array>().empty());
    auto const inputs = b.runtime.inputs();
    // TSL colours: ignored, the input off.
    CHECK(inputs[0].tally == 0);
    CHECK(inputs[0].lhTally == 0);
    CHECK(inputs[0].rhTally == 0);
    CHECK(inputs[0].textTally == 0);
    CHECK(inputs[0].tallyPath == "none");
    // PUT colours carry over; the TSL label of that input is ignored.
    CHECK(inputs[1].tallyPath == "api");
    CHECK(inputs[1].rhTally == 1);
    CHECK(inputs[1].tally == 1);
    // IS-07 as before.
    CHECK(inputs[2].tallyPath == "is07");
    CHECK(inputs[2].tallyProgram);
    // The TSL caption is fixed text now: the tile's text, else MV In <n>.
    auto const wall = b.layouts.layout("tsl-wall");
    REQUIRE(wall);
    REQUIRE(wall->tiles.size() == 2);
    CHECK(wall->tiles[0].umdSource == UmdSource::Manual);
    CHECK(wall->tiles[0].umdText == "MV In 1");
    CHECK(wall->tiles[1].umdSource == UmdSource::Manual);
    CHECK(wall->tiles[1].umdText == "Fallback");
    CHECK(b.runtime.headLayout(1) == "tsl-wall");
    // The new snapshot has no TSL label.
    auto const again = snapshotJson([&] {
        MultiviewerSnapshot s;
        REQUIRE_FALSE(parseSnapshot(snapshot, s));
        return s;
    }());
    CHECK(again.find("\"text\"") == std::string::npos);
}

TEST_CASE("handover: the old one's heads run other formats than configured; the standby takes them and its rate")
{
    // The dev VM: heads changed at run time (head 1 another rate even); this one's configuration
    // still has the start formats. The standby takes the old one's formats (so its flows) and
    // splits the grains by the old one's index, without a warning.
    Process a(mxl_handover::Start::active);
    Process b(mxl_handover::Start::standby);
    auto const configured = b.runtime.headFormat(1).token();
    a.runtime.setHeadFormat(1, parseVideoFormat("1280x720p25"));
    a.runtime.setHeadFormat(2, parseVideoFormat("960x540p50"));
    a.rate = {25, 1};
    REQUIRE(configured != "1280x720p25");
    auto const frozen = a.post("/freeze");
    REQUIRE(frozen.status == 200);
    auto const snapshot = parsed(frozen.body).get("snapshot");
    CHECK(snapshot.get("grain_rate").get("numerator").get<double>() == 25);
    auto const loaded = b.post("/load", snapshot.serialize());
    REQUIRE(loaded.status == 200);
    CHECK(parsed(loaded.body).get("warnings").get<picojson::array>().empty());
    CHECK(b.runtime.headFormat(1).token() == "1280x720p25");
    CHECK(b.runtime.headFormat(2).token() == "960x540p50");
    CHECK(b.rate == std::pair<std::uint32_t, std::uint32_t>{25, 1});
    auto const st = b.status();
    CHECK(st.get("grain_rate").get("numerator").get<double>() == 25);

    // A snapshot of 1.5.1-lm.4 (no grain_rate): the standby keeps its own rate.
    Process c(mxl_handover::Start::standby);
    auto old = parsed(snapshot.serialize());
    old.get<picojson::object>().erase("grain_rate");
    REQUIRE(c.post("/load", old.serialize()).status == 200);
    CHECK(c.rate == std::pair<std::uint32_t, std::uint32_t>{50, 1});
    CHECK(c.runtime.headFormat(2).token() == "960x540p50");
}

TEST_CASE("handover: start by the presence lock, whatever flows the running one writes")
{
    auto const dir = tempDir("presence");
    auto const state = dir + "/config";
    auto const domain = dir + "/mv";
    std::filesystem::create_directories(domain);
    ::unsetenv(mxl_handover::env);
    {
        // Not asked: active, also next to another process.
        mxl_handover::Presence running;
        CHECK_FALSE(running.claim(state));
        CHECK(running.held());
        mxl_handover::Presence presence;
        CHECK(mxl_handover::Handover::start(state, domain, presence) == mxl_handover::Start::active);
        CHECK(presence.held());
    }
    ::setenv(mxl_handover::env, "standby", 1);
    {
        // Asked, nobody else: active (after a reboot, or the old one gone).
        mxl_handover::Presence presence;
        CHECK(mxl_handover::Handover::start(state, domain, presence) == mxl_handover::Start::active);
    }
    {
        // Asked, another process of the instance runs (it holds the presence lock; it writes no
        // flow the standby would look for): standby.
        mxl_handover::Presence running;
        CHECK_FALSE(running.claim(state));
        mxl_handover::Presence presence;
        CHECK(mxl_handover::Handover::start(state, domain, presence) == mxl_handover::Start::standby);
    }
    {
        // Asked, a version without the lock (1.5.1-lm.4) writes head 1 in another format than this
        // one's configuration (another flow id): its writer lock on any flow of the domain is enough.
        auto const flow = domain + "/0b4c5e8e-0000-4000-8000-000000000001.mxl-flow";
        std::filesystem::create_directories(flow);
        std::ofstream(flow + "/data") << "x";
        int const fd = ::open((flow + "/data").c_str(), O_RDONLY | O_CLOEXEC);
        REQUIRE(fd >= 0);
        REQUIRE(::flock(fd, LOCK_SH) == 0);
        {
            mxl_handover::Presence presence;
            CHECK(mxl_handover::Handover::start(state, domain, presence) == mxl_handover::Start::standby);
        }
        ::close(fd);
        mxl_handover::Presence after;
        CHECK(mxl_handover::Handover::start(state, domain, after) == mxl_handover::Start::active);
    }
    ::unsetenv(mxl_handover::env);
    std::filesystem::remove_all(dir);
}

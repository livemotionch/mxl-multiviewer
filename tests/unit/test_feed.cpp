#include <doctest/doctest.h>

#include "app/runtime.hpp"
#include "config/config.hpp"
#include "config/store.hpp"
#include "layout/book.hpp"
#include "layout/model.hpp"
#include "media/feed.hpp"
#include "ops/api.hpp"
#include "ops/metrics.hpp"
#include "util/jsonutil.hpp"

#include <map>
#include <string>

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

struct Rig
{
    std::map<std::string, std::string> env;
    ConfigStore store;
    Config cfg;
    LayoutBookStore layouts;
    RuntimeModel runtime;
    Metrics metrics;
    Api api;
    explicit Rig(std::map<std::string, std::string> extra = {})
        : env(withDefaults(std::move(extra)))
        , store(env, std::nullopt)
        , cfg(store.effectiveConfig())
        , layouts(cfg.maxInputs, cfg.activeLayout, "")
        , runtime(cfg)
        , api(cfg, store, layouts, runtime, metrics)
    {
    }
    static std::map<std::string, std::string> withDefaults(std::map<std::string, std::string> extra)
    {
        extra.emplace("NMOS_ENABLE", "false");
        extra.emplace("MV_BACKEND", "cpu");
        return extra;
    }
    HttpResponse put(std::string const& path, std::string const& body)
    {
        return api.handle(HttpRequest{"PUT", path, {}, body, {}});
    }
};
} // namespace

TEST_CASE("feed meters: binary round trip, clamped, at most 16 channels")
{
    FeedMeters meters;
    meters.head = 3;
    meters.version = 70000; // kept as u16
    meters.index = 88779874211ull;
    meters.taiNs = 1775999999123456789ull;
    meters.audioNs = 1775999999083456789ull;
    meters.rows.push_back({4, 2, {{-12.34, -6.0, -20.5}, {-1000, 99, -0.01}}});
    FeedMeterRow wide;
    wide.input = 32;
    wide.channels.assign(20, {-60, -60, -60});
    meters.rows.push_back(wide);
    auto const data = feedMetersBinary(meters);
    CHECK(data[0] == 'M');
    CHECK(data.size() == 29 + (3 + 2 * 6) + (3 + 16 * 6));
    auto const back = parseFeedMeters(data);
    REQUIRE(back.has_value());
    CHECK(back->head == 3);
    CHECK(back->version == (70000 & 0xffff));
    CHECK(back->index == meters.index);
    CHECK(back->taiNs == meters.taiNs);
    CHECK(back->audioNs == meters.audioNs);
    REQUIRE(back->rows.size() == 2);
    CHECK(back->rows[0].input == 4);
    CHECK(back->rows[0].first == 2);
    CHECK(back->rows[0].channels[0][0] == doctest::Approx(-12.34));
    CHECK(back->rows[0].channels[0][2] == doctest::Approx(-20.5));
    CHECK(back->rows[0].channels[1][0] == doctest::Approx(-300));
    CHECK(back->rows[0].channels[1][1] == doctest::Approx(30));
    CHECK(back->rows[1].channels.size() == 16);
    CHECK_FALSE(parseFeedMeters("M short").has_value());
    CHECK_FALSE(parseFeedMeters(std::string(40, 'x')).has_value());
}

TEST_CASE("feed layout: version, first grain, overlay mode, tile pixels and the document")
{
    Layout layout;
    REQUIRE_FALSE(parseLayout(
        R"({"version":1,"name":"wall","background":"#101010","tiles":[{"id":"t1","content":"input","input":2,"rect":{"x":0,"y":0,"w":0.5,"h":0.5},"umd_font":28},{"id":"c","content":"clock","clock_zone":"local","rect":{"x":0.5,"y":0.5,"w":0.5,"h":0.5}}]})",
        layout, 16));
    FeedLayoutInfo info;
    info.head = 2;
    info.version = 7;
    info.index = 123456;
    info.taiNs = 2469120000000ull;
    info.name = "wall";
    info.format = parseVideoFormat("1920x1080p50");
    info.burned = false;
    info.timezone = "Europe/Zurich";
    info.utcOffsetS = 3600;
    info.taiMinusUtcNs = 37000000000ll;
    info.layout = &layout;
    auto const v = parsed(feedLayoutJson(info));
    CHECK(v.get("t").get<std::string>() == "layout");
    CHECK(v.get("head").get<double>() == 2);
    CHECK(v.get("v").get<double>() == 7);
    CHECK(v.get("i").get<double>() == 123456);
    CHECK(v.get("overlay").get<std::string>() == "none");
    CHECK(v.get("width").get<double>() == 1920);
    CHECK(v.get("rate").get(0).get<double>() == 50);
    CHECK(v.get("timezone").get<std::string>() == "Europe/Zurich");
    CHECK(v.get("utc_offset_s").get<double>() == 3600);
    auto const& tiles = v.get("tiles").get<picojson::array>();
    REQUIRE(tiles.size() == 2);
    CHECK(tiles[0].get("rect").get(2).get<double>() == 960);
    CHECK(tiles[0].get("font").get<double>() == 28);
    CHECK(tiles[0].get("band").get<double>() > 28);
    CHECK(v.get("layout").get("tiles").get(1).get("content").get<std::string>() == "clock");
    info.burned = true;
    info.layout = nullptr;
    auto const empty = parsed(feedLayoutJson(info));
    CHECK(empty.get("overlay").get<std::string>() == "burned");
    CHECK(empty.get("layout").is<picojson::null>());
}

TEST_CASE("feed state and welcome")
{
    FeedInput in;
    in.input = 5;
    in.text = "CAM \"5\"";
    in.tally = 1;
    in.rh = 1;
    in.lh = 2;
    in.slate = "NO SIGNAL";
    in.alarms = {"no_signal", "silence"};
    auto const state = parsed(feedStateJson(1, 3, 99, 1980000000ull, true, feedInputsJson({in})));
    CHECK(state.get("t").get<std::string>() == "state");
    CHECK(state.get("changed").get<bool>());
    auto const& first = state.get("inputs").get(0);
    CHECK(first.get("n").get<double>() == 5);
    CHECK(first.get("text").get<std::string>() == "CAM \"5\"");
    CHECK(first.get("tally").get<double>() == 1);
    CHECK(first.get("lh").get<double>() == 2);
    CHECK(first.get("slate").get<std::string>() == "NO SIGNAL");
    CHECK(first.get("alarms").get(1).get<std::string>() == "silence");
    auto const hello = feedHelloJson(1, parseVideoFormat("1280x720p5994"));
    auto const welcome = parsed(feedWelcomeJson({hello, "", feedStateJson(1, 0, 1, 0, false, "[]")}));
    auto const& msgs = welcome.get("msgs").get<picojson::array>();
    REQUIRE(msgs.size() == 2);
    CHECK(msgs[0].get("t").get<std::string>() == "hello");
    CHECK(msgs[0].get("proto").get<double>() == kFeedProto);
    CHECK(msgs[0].get("rate").get(0).get<double>() == 60000);
    CHECK(msgs[0].get("rate").get(1).get<double>() == 1001);
}

TEST_CASE("feed paths")
{
    CHECK(feedHead("/api/v1/outputs/1/feed", 2) == 1);
    CHECK(feedHead("/api/v1/outputs/2/feed", 2) == 2);
    CHECK(feedHead("/api/v1/outputs/3/feed", 2) == -1);
    CHECK(feedHead("/api/v1/outputs/0/feed", 2) == -1);
    CHECK(feedHead("/api/v1/outputs/x/feed", 2) == 0);
    CHECK(feedHead("/api/v1/outputs/1", 2) == 0);
    CHECK(feedHead("/api/v1/feed", 2) == 0);
}

TEST_CASE("overlay mode: environment per head, runtime per head")
{
    CHECK(loadConfig({{"MV_BACKEND", "cpu"}}, {}).heads[0].overlay == "burned");
    auto const cfg = loadConfig({{"MV_BACKEND", "cpu"}, {"MV_OUTPUTS", "3"}, {"MV_OVERLAY", "none"}, {"MV_OUT2_OVERLAY", "burned"}}, {});
    CHECK(cfg.heads[0].overlay == "none");
    CHECK(cfg.heads[1].overlay == "burned");
    CHECK(cfg.heads[2].overlay == "none");
    CHECK_THROWS_AS(loadConfig({{"MV_BACKEND", "cpu"}, {"MV_OVERLAY", "off"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"MV_BACKEND", "cpu"}, {"MV_OUT1_OVERLAY", "1"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"MV_BACKEND", "cpu"}, {"MV_FEED_METER_HZ", "0"}}, {}), ConfigError);

    Rig rig({{"MV_OUTPUTS", "2"}, {"MV_OUT2_OVERLAY", "none"}});
    CHECK(rig.runtime.headOverlayBurned(1));
    CHECK_FALSE(rig.runtime.headOverlayBurned(2));
    CHECK(rig.put("/api/v1/outputs/1", R"({"overlay":"none"})").status == 200);
    CHECK_FALSE(rig.runtime.headOverlayBurned(1));
    CHECK(rig.put("/api/v1/outputs/2", R"({"overlay":"burned"})").status == 200);
    CHECK(rig.runtime.headOverlayBurned(2));
    CHECK(rig.put("/api/v1/outputs/2", R"({"overlay":"mosaic"})").status == 400);
    CHECK(rig.put("/api/v1/outputs/2", R"({"overlay":false})").status == 400);
    // A rejected field changes nothing else in the same call.
    CHECK(rig.put("/api/v1/outputs/2", R"({"overlay":"none","format":"bogus"})").status == 400);
    CHECK(rig.runtime.headOverlayBurned(2));
    auto const outputs = parsed(rig.api.handle(HttpRequest{"GET", "/api/v1/outputs", {}, {}, {}}).body);
    CHECK(outputs.get("outputs").get(0).get("overlay").get<std::string>() == "none");
    CHECK(outputs.get("outputs").get(1).get("overlay").get<std::string>() == "burned");
    CHECK(outputs.get("outputs").get(1).get("feed_clients").get<double>() == 0);
    // The composer's view of a head never resets the API's mode.
    OutputView view;
    view.index = 1;
    rig.runtime.setOutput(view);
    CHECK_FALSE(rig.runtime.headOverlayBurned(1));
}

TEST_CASE("a whole layout in one call: layout_doc stores it and shows it on the head")
{
    Rig rig({{"MV_OUTPUTS", "2"}});
    auto const doc = R"({"version":1,"name":"lm-dir","background":"#000000","tiles":[{"id":"t1","content":"input","input":3,"rect":{"x":0,"y":0,"w":1,"h":1}}]})";
    CHECK(rig.put("/api/v1/outputs/2", std::string(R"({"layout_doc":)") + doc + R"(,"format":"960x540p50","overlay":"none"})").status == 200);
    CHECK(rig.runtime.headLayout(2) == "lm-dir");
    CHECK(rig.layouts.layout("lm-dir")->tiles.at(0).input == 3);
    CHECK(rig.runtime.headFormat(2).width == 960);
    CHECK_FALSE(rig.runtime.headOverlayBurned(2));
    // `layout` names it; the document's name is ignored then.
    CHECK(rig.put("/api/v1/outputs/1", std::string(R"({"layout":"lm-wall","layout_doc":)") + doc + "}").status == 200);
    CHECK(rig.runtime.headLayout(1) == "lm-wall");
    CHECK(rig.layouts.has("lm-wall"));
    // Invalid documents change nothing.
    auto const bad = R"({"version":1,"name":"lm-bad","tiles":[{"id":"t1","content":"input","input":99,"rect":{"x":0,"y":0,"w":1,"h":1}}]})";
    CHECK(rig.put("/api/v1/outputs/1", std::string(R"({"layout_doc":)") + bad + "}").status == 400);
    CHECK(rig.runtime.headLayout(1) == "lm-wall");
    CHECK_FALSE(rig.layouts.has("lm-bad"));
    CHECK(rig.put("/api/v1/outputs/1", R"({"layout_doc":"lm-wall"})").status == 400);
    CHECK(rig.put("/api/v1/outputs/1", R"({"layout":"no-such"})").status == 404);
}

TEST_CASE("PUT /api/v1/tally sets the colours by input")
{
    Rig rig;
    CHECK(rig.put("/api/v1/tally", R"({"inputs":[{"input":1,"lh":2,"text":3}]})").status == 200);
    CHECK(rig.runtime.inputs()[0].tally == 3);
    CHECK(rig.runtime.inputs()[0].textTally == 3);
    CHECK(rig.put("/api/v1/tally", R"({"inputs":[{"input":1,"rh":1},{"input":2,"lh":2},{"input":3}]})").status == 200);
    auto const inputs = rig.runtime.inputs();
    CHECK(inputs[0].tallyPath == "api");
    CHECK(inputs[0].textTally == 0);
    CHECK(inputs[0].rhTally == 1);
    CHECK(inputs[0].lhTally == 0);
    CHECK(inputs[0].tally == 1);
    CHECK(inputs[1].tally == 2);
    CHECK(inputs[2].tally == 0);
    CHECK(rig.put("/api/v1/tally", R"({"inputs":[{"input":17}]})").status == 400);
    CHECK(rig.put("/api/v1/tally", R"({"inputs":[{"input":1,"rh":4}]})").status == 400);
    CHECK(rig.put("/api/v1/tally", R"({"inputs":[{"rh":1}]})").status == 400);
    CHECK(rig.put("/api/v1/tally", R"({"inputs":{}})").status == 400);
    CHECK(rig.put("/api/v1/tally", "nope").status == 400);
    // A rejected body changes no input.
    CHECK(rig.put("/api/v1/tally", R"({"inputs":[{"input":2,"lh":0},{"input":1,"rh":9}]})").status == 400);
    CHECK(rig.runtime.inputs()[1].tally == 2);
}

TEST_CASE("with IS-07 tally on an input, PUT /api/v1/tally ignores it; GET /api/v1/inputs has tally_state")
{
    Rig rig;
    rig.runtime.setIs07Tally(2, true, true, true, false);
    auto const response = rig.put("/api/v1/tally", R"({"inputs":[{"input":1,"rh":1},{"input":2,"lh":2}]})");
    CHECK(response.status == 200);
    CHECK(parsed(response.body).get("ignored").get(0).get<double>() == 2);
    auto const inputs = parsed(rig.api.handle(HttpRequest{"GET", "/api/v1/inputs", {}, {}, {}}).body).get("inputs");
    auto const one = inputs.get(0).get("tally_state");
    CHECK(one.get("program").get<bool>());
    CHECK(one.get("path").get<std::string>() == "api");
    CHECK(one.get("link").get<std::string>() == "none");
    auto const two = inputs.get(1).get("tally_state");
    CHECK(two.get("program").get<bool>());
    CHECK_FALSE(two.get("preview").get<bool>());
    CHECK(two.get("path").get<std::string>() == "is07");
    CHECK(two.get("link").get<std::string>() == "ok");
    CHECK(inputs.get(1).get("tally_colours").get("rh").get<double>() == 1);
    CHECK(inputs.get(1).get("tally_colours").get("lh").get<double>() == 0);
    // Lost: the feed's per-input state says so (tl) and the lamps are off.
    rig.runtime.setIs07Tally(2, true, true, false, true);
    auto const lost = parsed(rig.api.handle(HttpRequest{"GET", "/api/v1/inputs", {}, {}, {}}).body).get("inputs").get(1);
    CHECK(lost.get("tally_state").get("link").get<std::string>() == "lost");
    CHECK(lost.get("tally_colours").get("rh").get<double>() == 0);
}

TEST_CASE("feed state carries the IS-07 tally link per input")
{
    FeedInput in;
    in.input = 4;
    in.tallyLink = "lost";
    auto const json = feedInputsJson({in});
    CHECK(json.find("\"tl\":\"lost\"") != std::string::npos);
}

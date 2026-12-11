#include <doctest/doctest.h>

#include "app/runtime.hpp"
#include "config/config.hpp"
#include "config/store.hpp"
#include "domain/scan.hpp"
#include "layout/book.hpp"
#include "layout/migrate.hpp"
#include "media/timebase.hpp"
#include "nmos/ids.hpp"
#include "ops/api.hpp"
#include "ops/metrics.hpp"
#include "util/jsonutil.hpp"
#include "util/uuid.hpp"

#include <cstdlib>
#include <ctime>
#include <fstream>

using namespace mv;

TEST_CASE("video format tokens")
{
    auto const p50 = parseVideoFormat("1920x1080p50");
    CHECK(p50.width == 1920);
    CHECK(p50.height == 1080);
    CHECK(p50.rateNum == 50);
    CHECK(p50.rateDen == 1);
    CHECK(p50.token() == "1920x1080p50");
    auto const drop = parseVideoFormat("3840x2160p5994");
    CHECK(drop.rateNum == 60000);
    CHECK(drop.rateDen == 1001);
    CHECK(drop.token() == "3840x2160p5994");
    CHECK_THROWS_AS(parseVideoFormat("1920x1080i25"), ConfigError);
    CHECK_THROWS_AS(parseVideoFormat("1921x1080p50"), ConfigError);
}

TEST_CASE("config precedence and validation")
{
    std::map<std::string, std::string> env{{"MV_MAX_INPUTS", "8"}, {"MV_BACKEND", "cpu"}};
    std::map<std::string, std::string> file{{"MV_MAX_INPUTS", "4"}, {"WEB_PORT", "18110"}, {"MV_OUTPUT_FORMAT", "1280x720p25"}};
    auto const cfg = loadConfig(env, file);
    CHECK(cfg.maxInputs == 8);
    CHECK(cfg.backend == "cpu");
    CHECK(cfg.webPort == 18110);
    CHECK(cfg.outputFormat.height == 720);
    CHECK(cfg.nmosSeed.find("multiviewer") != std::string::npos);
    CHECK_THROWS_AS(loadConfig({}, {{"MV_NO_SUCH", "1"}}), ConfigError);
    auto const withPins = loadConfig({{"NMOS_CPP_REF", "fe30384"}, {"MXL_REF", "218ddaa"}, {"PATH", "/usr/bin"}, {"MV_BACKEND", "cpu"}}, {});
    CHECK(withPins.backend == "cpu");
    CHECK_THROWS_AS(loadConfig({{"MV_MAX_INPUTS", "100"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"WEB_PORT", "8110"}, {"NMOS_PORT", "8110"}, {"NMOS_ENABLE", "true"}}, {}), ConfigError);
    auto const aliased = loadConfig({{"MXL_OUTPUT_DOMAIN_DIR", "/tmp/mv-alias"}, {"NMOS_ENABLE", "false"}}, {});
    CHECK(aliased.outputDomainDir == "/tmp/mv-alias");
    auto const primary = loadConfig({{"MV_OUTPUT_DOMAIN_DIR", "/tmp/mv-primary"}, {"MXL_OUTPUT_DOMAIN_DIR", "/tmp/mv-alias"}, {"NMOS_ENABLE", "false"}}, {});
    CHECK(primary.outputDomainDir == "/tmp/mv-primary");
    auto const query = loadConfig({{"NMOS_REGISTRY_ADDRESS", "10.1.1.9"}, {"NMOS_REGISTRY_PORT", "4000"}, {"NMOS_HOST_ADDRESS", "10.1.1.8"}, {"NMOS_ENABLE", "true"}}, {});
    CHECK(query.nmosQueryAddress == "10.1.1.9");
    CHECK(query.nmosQueryPort == 4001);
    auto const tags = loadConfig({{"NMOS_ENABLE", "false"}, {"NMOS_TAGS", "{\"urn:x-srf:production\":[\"sport-sa\"],\"urn:x-srf:function\":[\"mv1\"]}"}}, {});
    CHECK(tags.nmosTags.at("urn:x-srf:production").at(0) == "sport-sa");
    CHECK(tags.cleanupOnExit == false);
    CHECK(tags.stateDir == "/config");
    CHECK_THROWS_AS(loadConfig({{"NMOS_HOST_ADDRESS", "127.0.0.1"}, {"NMOS_ENABLE", "true"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"NMOS_HOST_ADDRESS", "0.0.0.0"}, {"NMOS_ENABLE", "true"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"NMOS_HOST_ADDRESS", "multiviewer.local"}, {"NMOS_ENABLE", "true"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"NMOS_TAGS", "[]"}, {"NMOS_ENABLE", "false"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"NMOS_REGISTRY_PORT", "65535"}, {"NMOS_ENABLE", "false"}}, {}), ConfigError);
    auto const queryOverride = loadConfig(
        {{"NMOS_REGISTRY_ADDRESS", "10.1.1.9"},
         {"NMOS_REGISTRY_PORT", "4000"},
         {"NMOS_QUERY_ADDRESS", "10.2.2.9"},
         {"NMOS_QUERY_PORT", "4100"},
         {"NMOS_HOST_ADDRESS", "10.1.1.8"},
         {"NMOS_LABEL", "wall"},
         {"MXL_OUTPUT_DOMAIN_ID", "dddddddd-dddd-4ddd-8ddd-dddddddddddd"},
         {"MXL_CLEANUP_ON_EXIT", "true"},
         {"NMOS_ENABLE", "true"}},
        {});
    CHECK(queryOverride.nmosQueryAddress == "10.2.2.9");
    CHECK(queryOverride.nmosQueryPort == 4100);
    CHECK(queryOverride.nmosLabel == "wall");
    CHECK(queryOverride.outputDomainId == "dddddddd-dddd-4ddd-8ddd-dddddddddddd");
    CHECK(queryOverride.cleanupOnExit);
}

TEST_CASE("MV_TIMEZONE takes an IANA zone of the zone database; info reports the zone of the clocks")
{
    CHECK(knownTimeZone("Europe/Zurich"));
    CHECK(knownTimeZone("UTC"));
    CHECK(knownTimeZone("America/Argentina/Buenos_Aires"));
    CHECK_FALSE(knownTimeZone("Mars/Olympus_Mons"));
    CHECK_FALSE(knownTimeZone("../../etc/passwd"));
    CHECK_FALSE(knownTimeZone("/usr/share/zoneinfo/UTC"));
    CHECK_FALSE(knownTimeZone("Europe/Zurich "));
    CHECK_FALSE(knownTimeZone("leapseconds")); // a text file of the database, not a zone
    CHECK(loadConfig({{"NMOS_ENABLE", "false"}, {"MV_TIMEZONE", "Europe/Zurich"}}, {}).timezone == "Europe/Zurich");
    CHECK(loadConfig({{"NMOS_ENABLE", "false"}}, {}).timezone.empty());
    CHECK_THROWS_AS(loadConfig({{"NMOS_ENABLE", "false"}, {"MV_TIMEZONE", "CET-1CEST"}}, {}), ConfigError);

    // main() sets TZ from MV_TIMEZONE; local time then follows the zone database.
    char const* before = std::getenv("TZ");
    std::string const saved = before != nullptr ? before : "";
    setenv("TZ", "Europe/Zurich", 1);
    tzset();
    CHECK(localZoneName() == "Europe/Zurich");
    std::time_t const winter = 1768478400; // 2026-01-15 12:00:00 UTC
    std::time_t const summer = 1784116800; // 2026-07-15 12:00:00 UTC
    std::tm tm{};
    localtime_r(&winter, &tm);
    CHECK(tm.tm_hour == 13);
    localtime_r(&summer, &tm);
    CHECK(tm.tm_hour == 14);
    auto const offset = utcOffsetSeconds();
    CHECK((offset == 3600 || offset == 7200));
    std::map<std::string, std::string> env{{"NMOS_ENABLE", "false"}, {"MV_BACKEND", "cpu"}};
    ConfigStore store(env, std::nullopt);
    auto const cfg = store.effectiveConfig();
    LayoutBookStore layouts(cfg.maxInputs, cfg.activeLayout, "");
    RuntimeModel runtime(cfg);
    Metrics metrics;
    Api api(cfg, store, layouts, runtime, metrics);
    std::string error;
    auto const info = json::parse(api.handle(HttpRequest{"GET", "/api/v1/info", {}, {}, {}}).body, error);
    REQUIRE(error.empty());
    CHECK(info.get("timezone").get<std::string>() == "Europe/Zurich");
    CHECK(info.get("utc_offset_s").get<double>() == doctest::Approx(offset));
    setenv("TZ", ":UTC", 1);
    tzset();
    CHECK(localZoneName() == "UTC");
    CHECK(utcOffsetSeconds() == 0);
    if (before != nullptr)
    {
        setenv("TZ", saved.c_str(), 1);
    }
    else
    {
        unsetenv("TZ");
    }
    tzset();
}

TEST_CASE("config file layer")
{
    auto const dir = std::string("/tmp/mv-config-test");
    std::system(("mkdir -p " + dir).c_str());
    auto const path = dir + "/mv.json";
    {
        std::ofstream out(path);
        out << "{\"MV_BACKEND\":\"cpu\",\"WEB_PORT\":\"18111\"}";
    }
    ConfigStore store({{"MV_MAX_INPUTS", "4"}}, path);
    auto const cfg = store.effectiveConfig();
    CHECK(cfg.backend == "cpu");
    CHECK(cfg.maxInputs == 4);
    CHECK(store.sourceOf("MV_BACKEND") == SettingSource::File);
    CHECK(store.sourceOf("MV_MAX_INPUTS") == SettingSource::Env);
    auto const updated = store.update({{"MV_HOLD_MS", std::string("250")}});
    CHECK(std::holds_alternative<ConfigStore::UpdateResult>(updated));
    CHECK(store.effectiveConfig().holdMs == 250);
    auto const rejected = store.update({{"MV_MAX_INPUTS", std::string("3")}});
    CHECK(std::holds_alternative<std::string>(rejected));
    ConfigStore envAlias({{"MXL_OUTPUT_DOMAIN_DIR", "/tmp/from-env"}, {"NMOS_ENABLE", "false"}}, path);
    auto const blocked = envAlias.update({{"MV_OUTPUT_DOMAIN_DIR", std::string("/tmp/from-file")}});
    CHECK(std::holds_alternative<std::string>(blocked));
    CHECK(envAlias.effectiveConfig().outputDomainDir == "/tmp/from-env");
    CHECK(envAlias.sourceOf("MV_OUTPUT_DOMAIN_DIR") == SettingSource::Env);
}

TEST_CASE("TSL_* settings of 1.5.1-lm.5 and older are ignored")
{
    // The environment of an instance created for an older version: values that were invalid
    // or collided then (a TSL port on the web port) no longer matter.
    std::map<std::string, std::string> env{{"NMOS_ENABLE", "false"}, {"MV_BACKEND", "cpu"},     {"WEB_PORT", "18120"},
                                           {"TSL_ENABLE", "maybe"},  {"TSL_UDP_PORT", "18120"}, {"TSL_TCP_PORT", "0"},
                                           {"TSL_V31", "true"},      {"TSL_SCREEN", "-7"},      {"TSL_MAP", "garbage"}};
    CHECK_NOTHROW(loadConfig(env, {}));
    CHECK(retiredSetting("TSL_UDP_PORT"));
    CHECK_FALSE(knownSetting("TSL_UDP_PORT"));
    CHECK_FALSE(retiredSetting("WEB_PORT"));

    // A config file written by an older version loads; its TSL_* go with the next write.
    auto const dir = std::string("/tmp/mv-config-tsl-test");
    std::system(("rm -rf " + dir + " && mkdir -p " + dir).c_str());
    auto const path = dir + "/config.json";
    {
        std::ofstream out(path);
        out << R"({"MV_BACKEND":"cpu","TSL_ENABLE":"true","TSL_UDP_PORT":"8910","TSL_TCP_PORT":"8911","TSL_MAP":"0:1"})";
    }
    CHECK_NOTHROW(loadConfig({}, {{"TSL_UDP_PORT", "8910"}, {"NMOS_ENABLE", "false"}}));
    ConfigStore store({{"NMOS_ENABLE", "false"}}, path);
    CHECK(store.effectiveConfig().backend == "cpu");
    CHECK(store.sourceOf("TSL_UDP_PORT") == SettingSource::Default);
    CHECK_FALSE(store.effectiveValue("TSL_UDP_PORT").has_value());
    CHECK(store.renderEnvBlock().find("TSL_") == std::string::npos);
    // PUT /api/v1/config (and an import of an old export): TSL_* ignored, the rest applied.
    auto const updated = store.update({{"MV_HOLD_MS", std::string("250")}, {"TSL_UDP_PORT", std::string("9999")}, {"TSL_ENABLE", std::nullopt}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(updated));
    auto const& result = std::get<ConfigStore::UpdateResult>(updated);
    CHECK(result.changedKeys == std::vector<std::string>{"MV_HOLD_MS"});
    CHECK(result.restartRequired.empty());
    CHECK(store.effectiveConfig().holdMs == 250);
    std::ifstream in(path);
    std::string const written((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(written.find("TSL_") == std::string::npos);
    CHECK(written.find("MV_BACKEND") != std::string::npos);

    auto const cfg = store.effectiveConfig();
    LayoutBookStore layouts(cfg.maxInputs, cfg.activeLayout, "");
    RuntimeModel runtime(cfg);
    Metrics metrics;
    Api api(cfg, store, layouts, runtime, metrics);
    auto const listed = api.handle(HttpRequest{"GET", "/api/v1/config", {}, {}, {}});
    CHECK(listed.status == 200);
    CHECK(listed.body.find("TSL_") == std::string::npos);
    CHECK(api.handle(HttpRequest{"GET", "/api/v1/config/export", {}, {}, {}}).body.find("TSL_") == std::string::npos);
    CHECK(api.handle(HttpRequest{"PUT", "/api/v1/config", {}, R"({"TSL_V31":"true","MV_HOLD_MS":"300"})", {}}).status == 200);
    CHECK(store.effectiveConfig().holdMs == 300);
    CHECK(api.handle(HttpRequest{"GET", "/metrics", {}, {}, {}}).body.find("tsl_") == std::string::npos);
}

TEST_CASE("web disable keeps probes and blocks mutations")
{
    std::map<std::string, std::string> env{{"NMOS_ENABLE", "false"}, {"WEB_ENABLE", "false"}, {"MV_BACKEND", "cpu"}};
    ConfigStore store(env, std::nullopt);
    auto const cfg = store.effectiveConfig();
    LayoutBookStore layouts(cfg.maxInputs, cfg.activeLayout, "");
    RuntimeModel runtime(cfg);
    Metrics metrics;
    Api api(cfg, store, layouts, runtime, metrics);
    CHECK(api.handle(HttpRequest{"GET", "/api/v1/info", {}, {}, {}}).status == 200);
    CHECK(api.handle(HttpRequest{"GET", "/livez", {}, {}, {}}).status == 503);
    CHECK(api.handle(HttpRequest{"GET", "/metrics", {}, {}, {}}).status == 200);
    CHECK(api.handle(HttpRequest{"GET", "/preview.jpg", {}, {}, {}}).status == 404);
    CHECK(api.handle(HttpRequest{"POST", "/api/v1/config/import", {}, "{}", {}}).status == 404);
    CHECK(api.handle(HttpRequest{"GET", "/api/v1/config/export", {}, {}, {}}).status == 200);
}

TEST_CASE("layout routes decode percent-encoded names and keep the json valid")
{
    std::map<std::string, std::string> env{{"NMOS_ENABLE", "false"}, {"MV_BACKEND", "cpu"}};
    ConfigStore store(env, std::nullopt);
    auto const cfg = store.effectiveConfig();
    LayoutBookStore layouts(cfg.maxInputs, cfg.activeLayout, "");
    RuntimeModel runtime(cfg);
    Metrics metrics;
    Api api(cfg, store, layouts, runtime, metrics);
    // The UI encodes names: the preset "2+8" arrives as "2%2B8".
    CHECK(api.handle(HttpRequest{"POST", "/api/v1/layouts/2%2B8/activate", {}, {}, {}}).status == 200);
    CHECK(layouts.activeName() == "2+8");
    auto const body = R"({"version":1,"name":"ignored","background":"#203040","tiles":[{"id":"c","content":"clock","clock_style":"analog","rect":{"x":0,"y":0,"w":1,"h":1}}]})";
    CHECK(api.handle(HttpRequest{"PUT", "/api/v1/layouts/My%20%22wall%22", {}, body, {}}).status == 200);
    CHECK(layouts.layout("My \"wall\"")->name == "My \"wall\"");
    std::string error;
    auto const book = json::parse(api.handle(HttpRequest{"GET", "/api/v1/layouts", {}, {}, {}}).body, error);
    CHECK(error.empty());
    auto const info = json::parse(api.handle(HttpRequest{"GET", "/api/v1/info", {}, {}, {}}).body, error);
    CHECK(error.empty());
    CHECK(info.get("grid").get<double>() == doctest::Approx(24));
    CHECK(info.get("preview_fps").get<double>() == doctest::Approx(5));
    auto const inputs = json::parse(api.handle(HttpRequest{"GET", "/api/v1/inputs", {}, {}, {}}).body, error);
    CHECK(error.empty());
    CHECK(inputs.get("inputs").get(0).get("hold_dbfs").get<picojson::array>().size() == 16);
    CHECK(api.handle(HttpRequest{"GET", "/preview.jpg", "head=2", {}, {}}).status == 204);
}

TEST_CASE("inputs carry the tally colours; layouts carry tally_text")
{
    std::map<std::string, std::string> env{{"NMOS_ENABLE", "false"}, {"MV_BACKEND", "cpu"}};
    ConfigStore store(env, std::nullopt);
    auto const cfg = store.effectiveConfig();
    auto const dir = std::string("/tmp/mv-tally-test");
    std::system(("rm -rf " + dir + " && mkdir -p " + dir).c_str());
    LayoutBookStore layouts(cfg.maxInputs, cfg.activeLayout, dir + "/layouts.json");
    RuntimeModel runtime(cfg);
    Metrics metrics;
    Api api(cfg, store, layouts, runtime, metrics);
    CHECK(runtime.setTallyColours(2, 1, 2, 0));
    for (auto const* path : {"/api/v1/inputs", "/statusz"})
    {
        std::string error;
        auto const doc = json::parse(api.handle(HttpRequest{"GET", path, {}, {}, {}}).body, error);
        REQUIRE(error.empty());
        auto const& input = doc.get("inputs").get(1);
        CHECK(input.get("tally_colours").get("lh").get<double>() == 1);
        CHECK(input.get("tally_colours").get("rh").get<double>() == 2);
        CHECK(input.get("tally_colours").get("text").get<double>() == 0);
        CHECK(input.get("tally").get<double>() == 2);
        CHECK(input.get("tally_state").get("path").get<std::string>() == "api");
        // 1.5.1-lm.6: no TSL fields.
        CHECK_FALSE(input.contains("tsl_text"));
        CHECK_FALSE(input.contains("tsl_lh"));
        CHECK(doc.get("inputs").get(0).get("tally_colours").get("lh").get<double>() == 0);
    }
    CHECK(api.eventsJson().find("\"tally_colours\":{\"lh\":1,\"rh\":2,\"text\":0}") != std::string::npos);

    auto const put = [&](std::string const& body) { return api.handle(HttpRequest{"PUT", "/api/v1/layouts/wall", {}, body, {}}); };
    auto const tile = std::string(R"({"id":"a","input":1,"tally_text":false,"rect":{"x":0,"y":0,"w":1,"h":1}})");
    auto const rejected = put(R"({"version":1,"name":"wall","tally_text":"on","tiles":[]})");
    CHECK(rejected.status == 400);
    CHECK(rejected.body.find("tally_text") != std::string::npos);
    CHECK(put(R"({"version":1,"name":"wall","tally_text":true,"tiles":[{"id":"a","tally_text":"off","rect":{"x":0,"y":0,"w":1,"h":1}}]})").status == 400);
    auto const saved = put(R"({"version":1,"name":"wall","tally_text":true,"tiles":[)" + tile + "]}");
    CHECK(saved.status == 200);
    CHECK(layouts.layout("wall")->tallyText);
    CHECK(layouts.layout("wall")->tiles[0].tallyText == false);
    auto const book = api.handle(HttpRequest{"GET", "/api/v1/layouts", {}, {}, {}}).body;
    CHECK(book.find(R"("name":"wall","background":"#101010","tally_text":true)") != std::string::npos);
    // Persisted: a restart reads the same values back.
    LayoutBookStore reloaded(cfg.maxInputs, cfg.activeLayout, dir + "/layouts.json");
    CHECK(reloaded.layout("wall")->tallyText);
    CHECK(reloaded.layout("wall")->tiles[0].tallyText == false);
}

TEST_CASE("outputs, deletes, and imports keep every head on a layout that exists")
{
    std::map<std::string, std::string> env{{"NMOS_ENABLE", "false"}, {"MV_BACKEND", "cpu"}, {"MV_OUTPUTS", "2"}};
    ConfigStore store(env, std::nullopt);
    auto const cfg = store.effectiveConfig();
    LayoutBookStore layouts(cfg.maxInputs, cfg.activeLayout, "");
    RuntimeModel runtime(cfg);
    Metrics metrics;
    Api api(cfg, store, layouts, runtime, metrics);
    auto const put = [&](std::string const& body) { return api.handle(HttpRequest{"PUT", "/api/v1/outputs/2", {}, body, {}}).status; };
    CHECK(put(R"({"layout":"nope"})") == 404);
    CHECK(put(R"({"audio_follow":17})") == 400);
    CHECK(put(R"({"audio_follow":-1})") == 400);
    CHECK(put(R"({"audio_follow":1.5})") == 400);
    CHECK(put(R"({"layout":"3x3","audio_follow":99})") == 400);
    CHECK(runtime.headLayout(2) != "3x3");
    CHECK(put(R"({"layout":"3x3","audio_follow":0})") == 200);
    CHECK(runtime.headLayout(2) == "3x3");
    CHECK(runtime.headAudioFollow(2) == 0);
    // A layout on a head cannot be deleted, even when it is not the book's active one.
    CHECK(api.handle(HttpRequest{"DELETE", "/api/v1/layouts/3x3", {}, {}, {}}).status == 409);
    // An import without that layout moves the head to the imported book's active layout.
    auto const doc = R"({"layouts":{"version":1,"active":"wall","layouts":[{"version":1,"name":"wall","tiles":[]},{"version":1,"name":"2x2","tiles":[]}]}})";
    auto const result = api.handle(HttpRequest{"POST", "/api/v1/config/import", {}, doc, {}});
    CHECK(result.status == 200);
    CHECK(result.body.find("\"heads_moved\":[2]") != std::string::npos);
    CHECK(runtime.headLayout(1) == "2x2");
    CHECK(runtime.headLayout(2) == "wall");
    // A book without layouts is refused.
    CHECK(api.handle(HttpRequest{"POST", "/api/v1/config/import", {}, R"({"layouts":{"version":1,"active":"x","layouts":[]}})", {}}).status == 400);
}

TEST_CASE("an unreadable layouts file is moved aside, an older one is repaired")
{
    auto const dir = std::string("/tmp/mv-layouts-test");
    std::system(("rm -rf " + dir + " && mkdir -p " + dir).c_str());
    auto const path = dir + "/layouts.json";
    {
        std::ofstream out(path);
        out << "{\"version\":1,\"active\":\"mine\",\"layouts\":[{\"version\":1,\"name\":\"mine\",\"tiles\":[{\"id\":\"a\",\"rect\":{\"x\":0,\"y\":0,\"w\":2,\"h\":1}}]}]}";
    }
    {
        LayoutBookStore broken(16, "2x2", path);
        CHECK(broken.activeName() == "2x2");
        CHECK(std::ifstream(path + ".bad").good());
        CHECK_FALSE(std::ifstream(path).good());
    }
    {
        std::ofstream out(path);
        out << "{\"version\":1,\"active\":\"mine\",\"layouts\":[{\"version\":1,\"name\":\"mine\",\"tiles\":[{\"id\":\"a\",\"zone_green\":-3,\"zone_amber\":-30,"
               "\"rect\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1}}]}]}";
    }
    LayoutBookStore repaired(16, "2x2", path);
    CHECK(repaired.activeName() == "mine");
    CHECK(repaired.has("mine"));
    CHECK(repaired.has("4x4"));
    CHECK(repaired.layout("mine")->tiles[0].zoneGreen == doctest::Approx(-30));
}

namespace
{
std::string readFile(std::string const& path)
{
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
} // namespace

TEST_CASE("a 1.1.x layout file: presets migrate once, active and head choices survive restarts")
{
    auto const dir = std::string("/tmp/mv-migrate-test");
    std::system(("rm -rf " + dir + " && mkdir -p " + dir).c_str());
    auto const path = dir + "/layouts.json";
    // As 1.1.3 wrote it: no preset_revision, no heads, active 3x3, one edited preset.
    LayoutBook old;
    old.active = "3x3";
    old.layouts = legacyPresets(16);
    old.layouts[5].tiles[0].umdText = "EDITED"; // 2+8
    auto body = bookToJson(old);
    auto const marker = std::string("\"preset_revision\":2,\"heads\":{},\"start_layouts\":{},");
    REQUIRE(body.find(marker) != std::string::npos);
    body.erase(body.find(marker), marker.size());
    {
        std::ofstream out(path);
        out << body;
    }
    {
        LayoutBookStore store(16, "2x2", path);
        // MV_ACTIVE_LAYOUT (2x2) is only the start of a book without a file.
        CHECK(store.startLayout(1, "2x2", false) == "3x3");
        CHECK(store.layout("4x4")->tiles[0].audioBars);
        CHECK_FALSE(store.layout("2+8")->tiles[0].audioBars);
        CHECK(store.layout("2+8")->tiles[0].umdText == "EDITED");
        CHECK(readFile(path + ".bak") == body);
    }
    auto const migrated = readFile(path);
    CHECK(migrated.find("\"preset_revision\":2") != std::string::npos);
    {
        // A second start changes nothing.
        LayoutBookStore again(16, "2x2", path);
        CHECK(readFile(path) == migrated);
        CHECK(again.startLayout(1, "2x2", false) == "3x3");
        again.saveHead(1, "4x4");
    }
    {
        LayoutBookStore third(16, "2x2", path);
        // Saved head layout, then MV_OUT<h>_LAYOUT, then the book's active layout.
        CHECK(third.startLayout(1, "2x2", false) == "4x4");
        CHECK(third.startLayout(2, "1+5", true) == "1+5");
        CHECK(third.startLayout(2, "nope", true) == "3x3");
        CHECK(third.activate("2+6", 2));
    }
    LayoutBookStore fourth(16, "2x2", path);
    CHECK(fourth.startLayout(1, "2x2", false) == "2+6");
    CHECK(fourth.startLayout(2, "1+5", true) == "2+6");
    CHECK(readFile(path + ".bak") == body);

    // PUT /api/v1/outputs/{h} saves the head's layout for the next start.
    std::map<std::string, std::string> env{{"NMOS_ENABLE", "false"}, {"MV_BACKEND", "cpu"}};
    ConfigStore store(env, std::nullopt);
    RuntimeModel runtime(store.effectiveConfig());
    Metrics metrics;
    Api api(store.effectiveConfig(), store, fourth, runtime, metrics);
    CHECK(api.handle(HttpRequest{"PUT", "/api/v1/outputs/1", {}, R"({"layout":"1+7"})", {}}).status == 200);
    LayoutBookStore fifth(16, "2x2", path);
    CHECK(fifth.startLayout(1, "2x2", false) == "1+7");
    auto const presets = api.handle(HttpRequest{"GET", "/api/v1/presets", {}, {}, {}});
    CHECK(presets.status == 200);
    CHECK(presets.body.find("\"audio_bars\":true") != std::string::npos);
}

TEST_CASE("use as start layout: a head comes back to it after a restart, the environment still wins")
{
    auto const dir = std::string("/tmp/mv-start-test");
    std::system(("rm -rf " + dir + " && mkdir -p " + dir).c_str());
    auto const path = dir + "/layouts.json";
    std::map<std::string, std::string> env{{"NMOS_ENABLE", "false"}, {"MV_BACKEND", "cpu"}, {"MV_OUTPUTS", "2"}};
    ConfigStore store(env, std::nullopt);
    auto const cfg = store.effectiveConfig();
    {
        LayoutBookStore layouts(cfg.maxInputs, cfg.activeLayout, path);
        RuntimeModel runtime(cfg);
        Metrics metrics;
        Api api(cfg, store, layouts, runtime, metrics);
        auto const put = [&](int head, std::string const& body) {
            return api.handle(HttpRequest{"PUT", "/api/v1/outputs/" + std::to_string(head), {}, body, {}}).status;
        };
        CHECK(put(1, R"({"start_layout":"nope"})") == 404);
        CHECK(put(1, R"({"start_layout":3})") == 400);
        CHECK(put(1, R"({"start_layout":"3x3"})") == 200);
        CHECK(put(2, R"({"start_layout":"1+7"})") == 200);
        // The wall shows another layout afterwards; that does not move the start layouts.
        CHECK(api.handle(HttpRequest{"POST", "/api/v1/layouts/4x4/activate", {}, {}, {}}).status == 200);
        std::string error;
        auto const outputs = json::parse(api.handle(HttpRequest{"GET", "/api/v1/outputs", {}, {}, {}}).body, error);
        REQUIRE(error.empty());
        CHECK(outputs.get("outputs").get(0).get("layout").get<std::string>() == "4x4");
        CHECK(outputs.get("outputs").get(0).get("start_layout").get<std::string>() == "3x3");
        CHECK(outputs.get("outputs").get(0).get("start_layout_env").is<picojson::null>());
        CHECK(outputs.get("outputs").get(1).get("start_layout").get<std::string>() == "1+7");
        CHECK(put(2, R"({"start_layout":null})") == 200);
        CHECK(api.eventsJson().find(R"("start_layout":null,"start_layout_env":null)") != std::string::npos);
        CHECK(layouts.json().find(R"("start_layouts":{"1":"3x3"})") != std::string::npos);
    }
    // A restart: head 1 starts on its start layout, head 2 (cleared) on the layout it showed last.
    LayoutBookStore again(cfg.maxInputs, cfg.activeLayout, path);
    CHECK(again.startLayout(1, cfg.activeLayout, false) == "3x3");
    CHECK(again.startLayout(2, cfg.activeLayout, false) == "4x4");

    // MV_OUT<h>_LAYOUT, else MV_ACTIVE_LAYOUT, set in the environment pins the start; the file does not.
    ConfigStore pinned({{"NMOS_ENABLE", "false"}, {"MV_OUTPUTS", "2"}, {"MV_ACTIVE_LAYOUT", "2+8"}, {"MV_OUT2_LAYOUT", "1+5"}}, std::nullopt);
    CHECK(pinned.pinnedLayout(1) == "2+8");
    CHECK(pinned.pinnedLayout(2) == "1+5");
    CHECK(again.startLayout(1, "2+8", false, *pinned.pinnedLayout(1)) == "2+8");
    CHECK(again.startLayout(2, "1+5", true, *pinned.pinnedLayout(2)) == "1+5");
    CHECK(again.startLayout(1, "2x2", false, "not-in-book") == "3x3");
    {
        std::ofstream out(dir + "/mv.json");
        out << R"({"MV_ACTIVE_LAYOUT":"2+8"})";
    }
    ConfigStore fromFile({{"NMOS_ENABLE", "false"}}, dir + "/mv.json");
    CHECK_FALSE(fromFile.pinnedLayout(1).has_value());
    CHECK_FALSE(store.pinnedLayout(1).has_value());

    // Deleting a start layout clears it.
    Layout mine;
    mine.name = "mine";
    REQUIRE_FALSE(again.upsert(mine).has_value());
    CHECK(again.setStartLayout(2, std::string("mine")));
    CHECK_FALSE(again.setStartLayout(2, std::string("nope")));
    CHECK(again.startLayoutOf(2) == "mine");
    REQUIRE_FALSE(again.erase("mine").has_value());
    CHECK_FALSE(again.startLayoutOf(2).has_value());
}

TEST_CASE("an activation is not lost to the composer's status report")
{
    std::map<std::string, std::string> env{{"NMOS_ENABLE", "false"}, {"MV_BACKEND", "cpu"}};
    ConfigStore store(env, std::nullopt);
    RuntimeModel runtime(store.effectiveConfig());
    // The composer took its copy of the head before the API changed it.
    auto view = runtime.output(1);
    runtime.setHeadLayout(1, "3x3");
    runtime.setHeadAudio(1, 4, 2);
    view.frames = 10;
    runtime.setOutput(view);
    CHECK(runtime.headLayout(1) == "3x3");
    CHECK(runtime.headAudioFollow(1) == 4);
    CHECK(runtime.output(1).frames == 10);
}

TEST_CASE("uuid v5 ids")
{
    auto const ids = makeNmosIds("test-seed");
    CHECK(ids.node == "3c023964-57f2-59f1-b597-e33a48ebb58a");
    CHECK(ids.device == "ccf75a52-bf29-5a09-94cb-4b3b599218cc");
    CHECK(ids.domain == "3e896ea1-6698-57a5-9725-a88effb5c00c");
    CHECK(ids.videoReceiver(1) == "9ae8cfc1-92db-5ab1-a639-1fafcd7cb218");
    CHECK(ids.videoFlow(1, "1920x1080p50") == "ad33f609-8455-58ef-9f6c-7023af632082");
    CHECK(ids.videoReceiver(1) != ids.audioReceiver(1));
    CHECK(isUuid(ids.node));
    CHECK_FALSE(isUuid("not-a-uuid"));
}

TEST_CASE("tai index rounding matches MXL")
{
    CHECK(timestampToIndex(30000, 1001, 0) == 0);
    auto const second = (1001ull * 1000000000ull + 30000ull / 2ull) / 30000ull;
    CHECK(timestampToIndex(30000, 1001, second) == 1);
    CHECK(indexToTimestamp(30000, 1001, 0) == 0);
    CHECK(indexToTimestamp(30000, 1001, 1) == second);
    CHECK(timestampToIndex(50, 1, indexToTimestamp(50, 1, 123456)) == 123456);
    CHECK(timestampToIndex(0, 1, 10) == UINT64_MAX);
}

TEST_CASE("domain scan keeps mirror domains and ignores unknown fields")
{
    auto const root = std::string("/tmp/mv-domain-scan");
    std::system(("rm -rf " + root + " && mkdir -p " + root + "/cam " + root + "/mirror-abc " + root + "/not-a-domain").c_str());
    {
        std::ofstream out(root + "/cam/domain_def.json");
        out << "{\"id\":\"11111111-1111-1111-1111-111111111111\",\"label\":\"Cam\",\"extra\":true}";
    }
    {
        std::ofstream out(root + "/mirror-abc/domain_def.json");
        out << "{\"id\":\"22222222-2222-2222-2222-222222222222\",\"label\":\"mirror\",\"x-mxl-fabrics-agent\":{\"mirror\":true,\"source_host_id\":\"a\"}}";
    }
    auto const domains = scanDomains(root);
    REQUIRE(domains.size() == 2);
    auto const mirror = resolveDomain(root, "22222222-2222-2222-2222-222222222222");
    REQUIRE(mirror.has_value());
    CHECK(mirror->mirror);
    CHECK(mirror->path.find("mirror-abc") != std::string::npos);
    auto const local = resolveDomain(root, "11111111-1111-1111-1111-111111111111");
    REQUIRE(local.has_value());
    CHECK_FALSE(local->mirror);
    CHECK(local->label == "Cam");
    CHECK_FALSE(resolveDomain(root, "missing").has_value());
}

TEST_CASE("MV_GPU_FLOWS: auto by default, off, restart-flagged, invalid values rejected (1.5.1-lm.3)")
{
    auto const defaults = loadConfig({{"NMOS_ENABLE", "false"}}, {});
    CHECK(defaults.gpuFlows == "auto");
    CHECK(loadConfig({{"NMOS_ENABLE", "false"}, {"MV_GPU_FLOWS", "off"}}, {}).gpuFlows == "off");
    CHECK(loadConfig({{"NMOS_ENABLE", "false"}, {"MV_GPU_FLOWS", "OFF"}}, {}).gpuFlows == "off");
    CHECK(loadConfig({{"NMOS_ENABLE", "false"}}, {{"MV_GPU_FLOWS", "off"}}).gpuFlows == "off");
    // The environment wins over the file.
    CHECK(loadConfig({{"NMOS_ENABLE", "false"}, {"MV_GPU_FLOWS", "auto"}}, {{"MV_GPU_FLOWS", "off"}}).gpuFlows == "auto");
    CHECK_THROWS_AS(loadConfig({{"NMOS_ENABLE", "false"}, {"MV_GPU_FLOWS", "on"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"NMOS_ENABLE", "false"}, {"MV_GPU_FLOWS", "cuda"}}, {}), ConfigError);
    bool found = false;
    for (auto const& def : settingSchema())
    {
        if (std::string(def.name) == "MV_GPU_FLOWS")
        {
            found = true;
            CHECK(std::string(def.defaultValue) == "auto");
            CHECK(def.restart);
        }
    }
    CHECK(found);
}

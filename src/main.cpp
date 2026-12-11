#include "app/handover.hpp"
#include "app/runtime.hpp"
#include "config/store.hpp"
#include "layout/book.hpp"
#include "media/timebase.hpp"
#include "mxlio/engine.hpp"
#include "nmos/node.hpp"
#include "ops/api.hpp"
#include "ops/httpserver.hpp"
#include "media/cuda_compose.hpp"
#include "media/feed.hpp"
#include "media/preview.hpp"
#include "media/publisher.hpp"
#include "nmos/ids.hpp"
#include "ops/child.hpp"
#include "ops/mediamtx.hpp"
#include "ops/metrics.hpp"
#include "util/logging.hpp"
#include "version.hpp"

#ifdef MV_HAS_UI
#include "ops/webui_generated.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace
{
std::atomic<bool> gStop{false};

void onSignal(int)
{
    gStop.store(true);
}

std::map<std::string, std::string> environmentMap()
{
    std::map<std::string, std::string> env;
    for (char** cursor = environ; cursor != nullptr && *cursor != nullptr; ++cursor)
    {
        std::string entry(*cursor);
        auto const eq = entry.find('=');
        if (eq != std::string::npos)
        {
            env.emplace(entry.substr(0, eq), entry.substr(eq + 1));
        }
    }
    return env;
}
} // namespace

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0)
        {
            std::cout << "mxl-multiviewer " << MV_VERSION << "\n"
                      << "MXL pin " << MV_MXL_REVISION << "\n"
                      << "Usage: mxl-multiviewer [--config FILE]\n"
                      << "Configuration: environment > MV_CONFIG_FILE > defaults. See SPECIFICATION.md.\n";
            return 0;
        }
    }
    auto env = environmentMap();
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc && env.count("MV_CONFIG_FILE") == 0)
        {
            env["MV_CONFIG_FILE"] = argv[++i];
        }
    }
    mv::setLogFormatJson(true);
    try
    {
        mv::ConfigStore store(env, std::nullopt);
        auto config = store.effectiveConfig();
        mv::setLogLevel(mv::parseLogLevel(config.logLevel));
        mv::setLogFormatJson(config.logFormat != "text");
        // Local time of the clock tiles (§6.2): MV_TIMEZONE beats TZ. Set before any thread starts.
        if (!config.timezone.empty())
        {
            setenv("TZ", config.timezone.c_str(), 1);
        }
        tzset();
        // Updates without interruption (Livemotion, src/app/handover.hpp), first thing, before
        // any flow is opened: this process's presence (a shared lock on .mxl-handover.lock in
        // MV_STATE_DIR, the instance's volume) for its whole run. With LM_HANDOVER=standby and
        // another process of this instance running (it holds the lock, or, a version without the
        // lock, writes any flow in the output domain, whatever its heads' formats), this one is a
        // standby: it opens its flows but writes no grain, doesn't register in NMOS, doesn't save
        // its state and refuses control until it is told to take over.
        mxl_handover::logger() = [](bool warning, std::string const& message) {
            if (warning)
            {
                mv::logWarn("handover", {{"message", message}});
            }
            else
            {
                mv::logInfo("handover", {{"message", message}});
            }
        };
        mxl_handover::Presence presence;
        mxl_handover::Handover handover{mxl_handover::Handover::start(config.stateDir, config.outputDomainDir, presence)};
        mv::logInfo("time_zone", {{"zone", mv::localZoneName()}, {"utc_offset_s", std::to_string(mv::utcOffsetSeconds())}});
#if !defined(MV_WITH_NMOS)
        if (config.nmosEnable)
        {
            mv::logError("config", {{"error", "NMOS_ENABLE=true but this binary was built without nmos-cpp"}});
            return 78;
        }
#endif
        if (config.backend == "cuda" && !mv::cudaSupportCompiled())
        {
            mv::logError("config", {{"error", "MV_BACKEND=cuda but this binary has no CUDA backend"}});
            return 78;
        }
        mv::RuntimeModel runtime(config);
        std::filesystem::create_directories(config.stateDir);
        if (!handover.is_standby())
        {
            store.ensureFile(config.stateDir + "/config.json");
        }
        auto layoutsPath = config.layoutsFile.empty() ? config.stateDir + "/layouts.json" : config.layoutsFile;
        mv::LayoutBookStore layouts(config.maxInputs, config.activeLayout, layoutsPath, [&handover] { return handover.owns_state(); });
        // A head starts on a layout set in the environment, else its start layout, else its
        // saved layout, else MV_OUT<h>_LAYOUT, else the book's active layout (SPECIFICATION.md §6.1).
        for (int head = 1; head <= config.outputs; ++head)
        {
            auto const& configured = config.heads[static_cast<std::size_t>(head - 1)];
            auto const start = layouts.startLayout(head, configured.layout, configured.layoutSet, store.pinnedLayout(head).value_or(""));
            runtime.setHeadLayout(head, start);
            mv::logInfo("head_layout", {{"head", std::to_string(head)}, {"layout", start}});
        }
        mv::Metrics metrics;
        // Pictures of image tiles: stored under the state folder, URLs fetched off the render path.
        mv::ImageStore images(config.stateDir + "/images");
        // Preview (§8.4): JPEG per head, or one WebRTC mosaic of the heads. Never both. The mosaic
        // outlives the engine, whose head threads draw into it.
        auto const preview = mv::previewPlan(config);
        auto const mosaic = preview.webrtc ? std::make_unique<mv::PreviewMosaic>(config.outputs) : nullptr;
        mv::Engine engine(config, runtime, layouts, metrics, images);
        engine.setHandover(&handover);
        mv::NmosNode node(config, [&](int input, bool video, bool enable, std::string domain, std::string flow, std::string sender) {
            engine.setRoute(input, video, enable, std::move(domain), std::move(flow), std::move(sender));
        });
        if (handover.is_standby())
        {
            node.deferRegistration();
        }
        node.setControlGuard([&handover] { return handover.refuses_control(); });
        // IS-07 tally (Livemotion, §7): Program → right lamp red, Preview → left lamp green; the
        // composer stamps the change with the first grain it composes with it (feed `state`).
        node.setTallyCallback([&](int input, lm::tally::Kind kind, bool value, lm::tally::Link link, std::int64_t originNs, std::int64_t creationNs) {
            (void)originNs;
            runtime.setIs07Tally(input, kind == lm::tally::Kind::Program, link != lm::tally::Link::None, value, link == lm::tally::Link::Lost);
            if (creationNs > 0)
            {
                // Receipt − creation_timestamp. NMOS TAI is UTC + 37 s here, as the orchestrator and
                // nmos-cpp stamp it (CLOCK_TAI is not set up on every host).
                auto const utcNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                auto const receivedNs = static_cast<std::int64_t>(utcNs) + 37'000'000'000LL;
                metrics.observe("tally_latency_seconds", {{"input", std::to_string(input)}}, static_cast<double>(std::max<std::int64_t>(0, receivedNs - creationNs)) / 1e9);
            }
            mv::logInfo("tally_is07", {{"input", std::to_string(input)}, {"kind", lm::tally::kindName(kind)}, {"value", value ? "true" : "false"},
                                         {"link", lm::tally::linkName(link)}});
        });
        engine.setFlowCallback([&](int head, std::string const& videoFlow, std::string const& audioFlow, mv::VideoFormat const& format) {
            node.updateOutputFlow(head, videoFlow, audioFlow, format);
        });
        // Every control request (the HTTP handler) and the handover's snapshot take this lock.
        std::mutex control;
        mv::HandoverHooks hooks;
        hooks.grainIndex = [&engine] { return engine.handoverIndex(); };
        hooks.grainRate = [&engine] { return engine.handoverRate(); };
        hooks.setGrainRate = [&engine](std::uint32_t numerator, std::uint32_t denominator) { engine.setHandoverRate(numerator, denominator); };
        hooks.routes = [&engine] { return engine.routes(); };
        hooks.applyRoute = [&engine, &node](mv::RouteState const& route) {
            engine.setRoute(route.input, route.video, route.enable, route.domainId, route.flowId, route.senderId);
            node.restoreRoute(route.input, route.video, route.enable, route.domainId, route.flowId, route.senderId);
        };
        hooks.labels = [&engine] { return engine.senderLabels(); };
        hooks.setLabels = [&engine](std::vector<mv::HandoverLabel> const& labels) { engine.setSenderLabels(labels); };
        hooks.tallyConnections = [&node] { return node.tallyConnections(); };
        hooks.restoreTallyConnections = [&node](std::string const& json) { return node.restoreTallyConnections(json); };
        hooks.warmUp = [&engine] { engine.handoverWarmUp(); };
        hooks.registerNmos = [&node, &layouts, &engine] {
            // The state is this process's now: its files as it runs.
            layouts.persist();
            engine.saveRoutes();
            node.startRegistration();
        };
        mv::MultiviewerFunction function(config, runtime, layouts, control, std::move(hooks));
        mv::Api api(config, store, layouts, runtime, metrics);
        api.setImages(images);
#ifdef MV_HAS_UI
        api.setIndexPage(std::string(mv::webui::indexHtml()));
#endif
        metrics.set("preview_mode", {{"mode", "jpeg"}}, preview.jpeg ? 1 : 0);
        metrics.set("preview_mode", {{"mode", "webrtc"}}, preview.webrtc ? 1 : 0);
        // The preview publisher and the own MediaMTX belong to the process whose flows they are:
        // a standby starts them when it takes over, one that handed over stops them (main loop).
        std::unique_ptr<mv::PreviewPublisher> publisher;
        std::mutex publisherMu;
        mv::ChildProcess mediamtx("mediamtx");
        bool mediamtxStarted = false;
        if (preview.webrtc)
        {
            engine.setPreviewMosaic(mosaic.get());
            metrics.set("preview_publish_mode", {{"mode", "own"}}, preview.ownMediamtx ? 1 : 0);
            metrics.set("preview_publish_mode", {{"mode", "shared"}}, preview.ownMediamtx ? 0 : 1);
            mv::logInfo("preview", {{"mode", "webrtc"}, {"publish", preview.ownMediamtx ? "own" : "shared"}, {"url", preview.publishUrl}});
        }
        auto const startMediamtx = [&] {
            // Own mode: the image's MediaMTX runs as a supervised child with the generated config.
            auto const path = config.stateDir + "/mediamtx.yml";
            std::ofstream yml(path, std::ios::binary | std::ios::trunc);
            yml << mv::renderMediamtxConfig(config);
            if (!yml.flush())
            {
                mv::logError("mediamtx_config_failed", {{"path", path}});
                return false;
            }
            mediamtx.start({"mediamtx", path});
            mediamtxStarted = true;
            return true;
        };
        if (preview.ownMediamtx && !handover.is_standby() && !startMediamtx())
        {
            return 75;
        }
        api.setPreviewStatus([&] {
            std::lock_guard lock{publisherMu};
            auto status = publisher ? publisher->status() : mv::PreviewStatus{};
            status.mediamtxRunning = mediamtx.running();
            status.mediamtxRestarts = mediamtx.restarts();
            return status;
        });
        mv::HttpServer http;
        try
        {
            node.start();
            // Head feeds (§6.5): WebSocket /api/v1/outputs/{h}/feed, one channel per head.
            engine.setFeedSink([&http](int head, std::string const& data, bool binary) { http.broadcastTo("feed" + std::to_string(head), data, binary); });
            engine.start();
            // Routes restored from routes.json; outside the engine's route lock, because
            // an IS-05 activation takes the NMOS model lock first and the route lock second.
            for (auto const& route : engine.routes())
            {
                node.restoreRoute(route.input, route.video, route.enable, route.domainId, route.flowId, route.senderId);
            }
            http.start(config.webPort, [&](mv::HttpRequest const& request) {
                // The handover first: its routes, and control refused while a standby, frozen or
                // handed over (503, Retry-After).
                auto const reply = [](mxl_handover::Response const& answer) {
                    mv::HttpResponse response;
                    response.status = answer.status;
                    response.contentType = "application/json";
                    response.body = answer.body;
                    if (answer.retry_after)
                    {
                        response.headers.emplace_back("Retry-After", "1");
                    }
                    return response;
                };
                if (auto const refused = mxl_handover::guard(handover, request.method, request.path); refused.handled)
                {
                    return reply(refused);
                }
                if (auto const answer = mxl_handover::handle(handover, function, request.method, request.path, request.body); answer.handled)
                {
                    return reply(answer);
                }
                bool const mutating = request.method != "GET" && request.method != "HEAD" && request.method != "OPTIONS";
                std::unique_lock<std::mutex> controlLock{control, std::defer_lock};
                if (mutating)
                {
                    controlLock.lock();
                }
                if (!config.webEnable && (request.path == "/" || request.path == "/index.html" || request.path == "/preview.jpg"))
                {
                    mv::HttpResponse hidden;
                    hidden.status = 404;
                    hidden.contentType = "text/plain";
                    hidden.body = "web ui disabled";
                    return hidden;
                }
                if (auto const head = mv::feedHead(request.path, config.outputs); head != 0 && request.method == "GET")
                {
                    mv::HttpResponse feed;
                    if (head < 0)
                    {
                        feed.status = 404;
                        feed.contentType = "application/json";
                        feed.body = "{\"error\":\"head not found\"}";
                        return feed;
                    }
                    auto const upgrade = request.headers.find("upgrade");
                    if (upgrade == request.headers.end() || upgrade->second.find("ebsocket") == std::string::npos)
                    {
                        feed.status = 426;
                        feed.contentType = "application/json";
                        feed.body = "{\"error\":\"the feed is a WebSocket\"}";
                        feed.headers.emplace_back("Upgrade", "websocket");
                        return feed;
                    }
                    feed.websocket = true;
                    feed.channel = "feed" + std::to_string(head);
                    feed.body = engine.feedWelcome(head);
                    return feed;
                }
                if (request.path == "/" || request.path == "/index.html")
                {
                    mv::HttpResponse page;
                    page.contentType = "text/html; charset=utf-8";
#ifdef MV_HAS_UI
                    page.body = std::string(mv::webui::indexHtml());
#else
                    page.body = "<!doctype html><title>mxl-multiviewer</title><p>UI was not embedded. API is at /api/v1/info.</p>";
#endif
                    return page;
                }
                return api.handle(request);
            });
        }
        catch (mv::ConfigError const& ex)
        {
            mv::logError("startup", {{"error", ex.what()}});
            return 78;
        }
        catch (std::exception const& ex)
        {
            mv::logError("startup", {{"error", ex.what()}});
            return 75;
        }
        std::signal(SIGINT, onSignal);
        std::signal(SIGTERM, onSignal);
        mv::logInfo("ready", {{"web", std::to_string(config.webPort)}, {"nmos", std::to_string(config.nmosPort)}});
        auto nextEvents = std::chrono::steady_clock::now();
        // gpu_memory_bytes: one RM control every 30 s instead of one per composed frame (1.4.2: 50/s per head).
        constexpr auto kGpuMemorySample = std::chrono::seconds(30);
        auto nextGpuMemory = std::chrono::steady_clock::now() + kGpuMemorySample;
        int const eventMs = std::max(20, 1000 / std::max(1, config.overlayHz));
        while (!gStop.load())
        {
            runtime.setNmosUp(node.registered());
            metrics.set("nmos_registry_up", {}, runtime.nmosUp() ? 1 : 0);
            // The preview goes with the flows: started once this process writes them (at once, or
            // a standby that took over), stopped once it handed them over.
            bool const ownsFlows = !handover.is_standby() && !handover.is_releasing();
            if (ownsFlows && preview.ownMediamtx && !mediamtxStarted)
            {
                startMediamtx();
            }
            if (ownsFlows && preview.webrtc && config.previewFps > 0 && !publisher)
            {
                // NVENC in the compositor's CUDA context on the CUDA backend.
                auto started = std::make_unique<mv::PreviewPublisher>(*mosaic, preview.publishUrl, config.previewFps, engine.usesCuda());
                started->start([&metrics](double seconds) { metrics.observe("preview_encode_seconds", {}, seconds); });
                std::lock_guard lock{publisherMu};
                publisher = std::move(started);
            }
            if (handover.is_releasing() && std::string_view{handover.phase()} == "released" && (publisher || mediamtxStarted))
            {
                std::unique_ptr<mv::PreviewPublisher> stopped;
                {
                    std::lock_guard lock{publisherMu};
                    stopped = std::move(publisher);
                }
                if (stopped)
                {
                    stopped->stop();
                }
                if (mediamtxStarted)
                {
                    mediamtx.stop();
                    mediamtxStarted = false;
                }
                mv::logInfo("handover_preview_released", {});
            }
            if (publisher)
            {
                auto const status = publisher->status();
                for (char const* state : {"connecting", "publishing", "error"})
                {
                    metrics.set("preview_publish_state", {{"state", state}}, status.state == state ? 1 : 0);
                }
                for (char const* encoder : {"nvenc", "x264"})
                {
                    metrics.set("preview_encoder", {{"encoder", encoder}}, status.encoder == encoder ? 1 : 0);
                }
                metrics.set("preview_frames_total", {}, static_cast<double>(status.frames));
            }
            auto const now = std::chrono::steady_clock::now();
            if (now >= nextGpuMemory)
            {
                engine.sampleGpuMemory();
                nextGpuMemory = now + kGpuMemorySample;
            }
            for (int head = 1; head <= config.outputs; ++head)
            {
                int const clients = http.channelClients("feed" + std::to_string(head));
                runtime.setFeedClients(head, clients);
                metrics.set("feed_clients", {{"head", std::to_string(head)}}, clients);
            }
            if (now >= nextEvents)
            {
                http.broadcast(api.eventsJson());
                nextEvents = now + std::chrono::milliseconds(eventMs);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        std::atomic<bool> finished{false};
        std::thread watchdog([&] {
            for (int i = 0; i < config.shutdownTimeoutS * 10 && !finished.load(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (!finished.load())
            {
                _exit(143);
            }
        });
        http.stop();
        if (publisher)
        {
            publisher->stop();
        }
        engine.stop();
        // A standby never registered (the ids are the running one's): its node leaves the
        // registry alone; one that handed over deregisters as usual.
        node.stop();
        mediamtx.stop();
        if (!handover.owns_state())
        {
            // A standby, or handed over: the state files and the output domain are the other one's.
            mv::logInfo("handover_leaving_state", {{"phase", handover.phase()}, {"message", "leaving the state and the output domain to the other multiviewer"}});
        }
        else if (config.cleanupOnExit)
        {
            engine.removeOwnDomain();
        }
        finished.store(true);
        watchdog.join();
        return 143;
    }
    catch (mv::ConfigError const& ex)
    {
        mv::logError("config", {{"error", ex.what()}});
        return 78;
    }
    catch (std::exception const& ex)
    {
        mv::logError("fatal", {{"error", ex.what()}});
        return 75;
    }
}

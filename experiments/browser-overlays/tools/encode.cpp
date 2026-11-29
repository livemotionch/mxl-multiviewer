// Browser-overlay experiment: reads one MXL video flow (a head's output) and pushes every
// grain into a GStreamer pipeline (appsrc name=src), the way the stack's preview service
// would (mxlsrc ! ... ! x264enc). The buffer PTS is (index - first index) x frame duration,
// and an element named "pay" (rtph264pay) gets timestamp-offset = first index x ticks, so
// the RTP timestamp of every picture is  grain index x (90000 / rate)  mod 2^32. The browser
// reads it back with requestVideoFrameCallback (metadata.rtpTimestamp): picture -> grain index.
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <gst/app/gstappsrc.h>
#include <gst/gst.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

namespace
{
std::atomic<bool> gRun{true};
void onSignal(int) { gRun = false; }

std::string arg(int argc, char** argv, char const* name, std::string const& fallback)
{
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::string(argv[i]) == name)
        {
            return argv[i + 1];
        }
    }
    return fallback;
}
} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    gst_init(&argc, &argv);
    auto const domain = arg(argc, argv, "--domain", "");
    auto const flow = arg(argc, argv, "--flow", "");
    int const width = std::stoi(arg(argc, argv, "--width", "1920"));
    int const height = std::stoi(arg(argc, argv, "--height", "1080"));
    int const rate = std::stoi(arg(argc, argv, "--rate", "50"));
    long const maxFrames = std::stol(arg(argc, argv, "--frames", "0"));
    auto const description = arg(argc, argv, "--pipeline", "");
    if (domain.empty() || flow.empty() || description.empty())
    {
        std::cerr << "usage: mxl-mv-encode --domain DIR --flow UUID --width W --height H --rate N [--frames N] --pipeline 'appsrc name=src ! ...'\n";
        return 2;
    }
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(description.c_str(), &error);
    if (pipeline == nullptr || error != nullptr)
    {
        std::cerr << "pipeline: " << (error ? error->message : "?") << "\n";
        return 2;
    }
    GstElement* src = gst_bin_get_by_name(GST_BIN(pipeline), "src");
    GstElement* pay = gst_bin_get_by_name(GST_BIN(pipeline), "pay");
    auto* caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "v210", "width", G_TYPE_INT, width, "height", G_TYPE_INT, height, "framerate",
        GST_TYPE_FRACTION, rate, 1, "interlace-mode", G_TYPE_STRING, "progressive", "colorimetry", G_TYPE_STRING, "bt709", nullptr);
    g_object_set(src, "caps", caps, "is-live", TRUE, "format", GST_FORMAT_TIME, "do-timestamp", FALSE, "max-bytes", static_cast<guint64>(0), "block", FALSE,
        nullptr);
    gst_caps_unref(caps);

    auto* instance = mxlCreateInstance(domain.c_str(), nullptr);
    mxlFlowReader reader = nullptr;
    for (int attempt = 0; attempt < 100 && gRun.load(); ++attempt)
    {
        if (instance != nullptr && mxlCreateFlowReader(instance, flow.c_str(), nullptr, &reader) == MXL_STATUS_OK)
        {
            break;
        }
        reader = nullptr;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    if (reader == nullptr)
    {
        std::cerr << "no reader for " << flow << "\n";
        return 1;
    }
    mxlRational grainRate{rate, 1};
    std::uint64_t const ticks = 90000ull / static_cast<std::uint64_t>(rate);
    std::uint64_t const frameNs = 1000000000ull / static_cast<std::uint64_t>(rate);
    mxlFlowInfo info{};
    mxlFlowReaderGetInfo(reader, &info);
    std::uint64_t index = info.runtime.headIndex;
    std::uint64_t const first = index;
    if (pay != nullptr)
    {
        g_object_set(pay, "timestamp-offset", static_cast<guint>((first * ticks) & 0xffffffffull), nullptr);
    }
    std::cout << "{\"first_index\":" << first << ",\"ticks_per_frame\":" << ticks << "}" << std::endl;
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    long pushed = 0;
    long skipped = 0;
    auto lastReport = std::chrono::steady_clock::now();
    while (gRun.load() && (maxFrames == 0 || pushed < maxFrames))
    {
        mxlGrainInfo grain{};
        std::uint8_t* payload = nullptr;
        auto const status = mxlFlowReaderGetGrain(reader, index, 200000000, &grain, &payload);
        if (status == MXL_ERR_OUT_OF_RANGE_TOO_LATE)
        {
            auto const now = mxlGetCurrentIndex(&grainRate);
            skipped += static_cast<long>(now - index);
            index = now;
            continue;
        }
        if (status != MXL_STATUS_OK || payload == nullptr)
        {
            continue;
        }
        std::size_t const bytes = static_cast<std::size_t>((width + 47) / 48) * 128 * static_cast<std::size_t>(height);
        GstBuffer* buffer = gst_buffer_new_allocate(nullptr, bytes, nullptr);
        gst_buffer_fill(buffer, 0, payload, std::min<std::size_t>(bytes, grain.grainSize));
        GST_BUFFER_PTS(buffer) = (index - first) * frameNs;
        GST_BUFFER_DURATION(buffer) = frameNs;
        GST_BUFFER_OFFSET(buffer) = index;
        if (gst_app_src_push_buffer(GST_APP_SRC(src), buffer) != GST_FLOW_OK)
        {
            break;
        }
        ++pushed;
        ++index;
        auto const now = std::chrono::steady_clock::now();
        if (now - lastReport > std::chrono::seconds(5))
        {
            lastReport = now;
            std::cerr << "{\"pushed\":" << pushed << ",\"skipped\":" << skipped << ",\"index\":" << index << "}" << std::endl;
        }
    }
    gst_app_src_end_of_stream(GST_APP_SRC(src));
    GstBus* bus = gst_element_get_bus(pipeline);
    GstMessage* msg = gst_bus_timed_pop_filtered(bus, 10 * GST_SECOND, static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    if (msg != nullptr)
    {
        gst_message_unref(msg);
    }
    gst_object_unref(bus);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    mxlReleaseFlowReader(instance, reader);
    mxlDestroyInstance(instance);
    std::cerr << "{\"pushed\":" << pushed << ",\"skipped\":" << skipped << ",\"done\":true}" << std::endl;
    return 0;
}

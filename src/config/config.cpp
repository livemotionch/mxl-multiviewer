#include "config/config.hpp"

#include "util/jsonutil.hpp"

#include <ifaddrs.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <unistd.h>

namespace mv
{
namespace
{
std::string lower(std::string text)
{
    for (char& c : text)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

bool parseBool(std::string const& text, bool& out)
{
    auto const v = lower(text);
    if (v == "1" || v == "true" || v == "yes" || v == "on")
    {
        out = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "off")
    {
        out = false;
        return true;
    }
    return false;
}

bool parseInt(std::string const& text, long& out)
{
    if (text.empty())
    {
        return false;
    }
    char* end = nullptr;
    out = std::strtol(text.c_str(), &end, 10);
    return end != nullptr && *end == '\0';
}

bool parseDouble(std::string const& text, double& out)
{
    if (text.empty())
    {
        return false;
    }
    char* end = nullptr;
    out = std::strtod(text.c_str(), &end);
    return end != nullptr && *end == '\0';
}

std::optional<std::string> pick(std::string const& key, std::map<std::string, std::string> const& env, std::map<std::string, std::string> const& file,
    char const* fallback)
{
    if (auto const it = env.find(key); it != env.end())
    {
        return it->second;
    }
    if (auto const it = file.find(key); it != file.end())
    {
        return it->second;
    }
    if (fallback != nullptr)
    {
        return std::string(fallback);
    }
    return std::nullopt;
}

int requireInt(std::string const& key, std::string const& text, long min, long max)
{
    long value = 0;
    if (!parseInt(text, value) || value < min || value > max)
    {
        throw ConfigError(key + " must be an integer in [" + std::to_string(min) + "," + std::to_string(max) + "]");
    }
    return static_cast<int>(value);
}

bool requireBool(std::string const& key, std::string const& text)
{
    bool value = false;
    if (!parseBool(text, value))
    {
        throw ConfigError(key + " must be a boolean");
    }
    return value;
}

void requireEnum(std::string const& key, std::string const& text, std::set<std::string> const& allowed)
{
    if (!allowed.count(text))
    {
        throw ConfigError(key + " has an unsupported value");
    }
}

std::optional<std::pair<int, int>> parseRate(std::string const& token)
{
    if (token == "2398")
    {
        return std::pair<int, int>{24000, 1001};
    }
    if (token == "2997")
    {
        return std::pair<int, int>{30000, 1001};
    }
    if (token == "5994")
    {
        return std::pair<int, int>{60000, 1001};
    }
    auto const slash = token.find('/');
    if (slash != std::string::npos)
    {
        long num = 0;
        long den = 0;
        if (!parseInt(token.substr(0, slash), num) || !parseInt(token.substr(slash + 1), den) || num <= 0 || den <= 0)
        {
            return std::nullopt;
        }
        return std::pair<int, int>{static_cast<int>(num), static_cast<int>(den)};
    }
    long num = 0;
    if (!parseInt(token, num) || num <= 0)
    {
        return std::nullopt;
    }
    return std::pair<int, int>{static_cast<int>(num), 1};
}

void validateMap(std::string const& text, int maxInputs)
{
    if (text.empty())
    {
        return;
    }
    std::stringstream stream(text);
    std::string item;
    while (std::getline(stream, item, ','))
    {
        if (item.empty())
        {
            throw ConfigError("TSL_MAP contains an empty entry");
        }
        auto const colon = item.find(':');
        if (colon == std::string::npos)
        {
            throw ConfigError("TSL_MAP entries must look like display:input");
        }
        long display = 0;
        long input = 0;
        if (!parseInt(item.substr(0, colon), display) || !parseInt(item.substr(colon + 1), input) || display < 0 || input < 1 || input > maxInputs)
        {
            throw ConfigError("TSL_MAP entry is out of range");
        }
    }
}

// Empty, or an absolute URL of one of `schemes` with a host, an optional port, and no path other
// than "/", no credentials, query, or fragment. A trailing slash is removed.
std::string normalizeBaseUrl(std::string const& key, std::string const& value, std::vector<std::string> const& schemes)
{
    if (value.empty())
    {
        return {};
    }
    std::string names;
    for (auto const& name : schemes)
    {
        names += (names.empty() ? "" : " or ") + name;
    }
    auto const sep = value.find("://");
    auto const scheme = sep == std::string::npos ? std::string{} : lower(value.substr(0, sep));
    if (std::find(schemes.begin(), schemes.end(), scheme) == schemes.end())
    {
        throw ConfigError(key + " must be an absolute " + names + " URL");
    }
    auto rest = value.substr(sep + 3);
    if (!rest.empty() && rest.back() == '/')
    {
        rest.pop_back();
    }
    if (rest.empty() || rest.find_first_of("/@?# ") != std::string::npos)
    {
        throw ConfigError(key + " must be an absolute " + names + " URL with a host and no path");
    }
    return scheme + "://" + rest;
}

// PREVIEW_PATH_PREFIX: MediaMTX path segments joined by '/'; outer slashes are dropped, empty is the default.
std::string normalizePathPrefix(std::string const& value)
{
    auto const first = value.find_first_not_of('/');
    if (first == std::string::npos)
    {
        return Config{}.previewPathPrefix;
    }
    auto const prefix = value.substr(first, value.find_last_not_of('/') - first + 1);
    std::stringstream stream(prefix);
    std::string segment;
    while (std::getline(stream, segment, '/'))
    {
        if (segment.empty() || segment == "." || segment == ".." ||
            segment.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._~-") != std::string::npos)
        {
            throw ConfigError("PREVIEW_PATH_PREFIX must be path segments of letters, digits, '.', '_', '~' and '-' joined by '/'");
        }
    }
    return prefix;
}

void checkPorts(Config const& cfg)
{
    std::vector<std::pair<std::string, int>> ports{{"WEB_PORT", cfg.webPort}};
    if (cfg.nmosEnable)
    {
        ports.push_back({"NMOS_PORT", cfg.nmosPort});
        ports.push_back({"NMOS_PORT+1", cfg.nmosPort + 1});
    }
    if (cfg.tslEnable)
    {
        ports.push_back({"TSL_UDP_PORT", cfg.tslUdpPort});
        ports.push_back({"TSL_TCP_PORT", cfg.tslTcpPort});
    }
    if (cfg.previewMode == "webrtc" && cfg.previewPublishUrl.empty())
    {
        ports.push_back({"MEDIAMTX_RTSP_PORT", cfg.mediamtxRtspPort});
        ports.push_back({"MEDIAMTX_WHEP_PORT", cfg.mediamtxWhepPort});
        ports.push_back({"MEDIAMTX_HLS_PORT", cfg.mediamtxHlsPort});
        ports.push_back({"MEDIAMTX_ICE_UDP_PORT", cfg.mediamtxIcePort});
    }
    for (std::size_t i = 0; i < ports.size(); ++i)
    {
        if (ports[i].second < 1 || ports[i].second > 65535)
        {
            throw ConfigError(ports[i].first + " is not a valid port");
        }
        for (std::size_t j = i + 1; j < ports.size(); ++j)
        {
            if (ports[i].second == ports[j].second)
            {
                throw ConfigError(ports[i].first + " collides with " + ports[j].first);
            }
        }
    }
}
} // namespace

std::string VideoFormat::token() const
{
    if (rateDen == 1001 && rateNum == 24000)
    {
        return std::to_string(width) + "x" + std::to_string(height) + "p2398";
    }
    if (rateDen == 1001 && rateNum == 30000)
    {
        return std::to_string(width) + "x" + std::to_string(height) + "p2997";
    }
    if (rateDen == 1001 && rateNum == 60000)
    {
        return std::to_string(width) + "x" + std::to_string(height) + "p5994";
    }
    if (rateDen == 1)
    {
        return std::to_string(width) + "x" + std::to_string(height) + "p" + std::to_string(rateNum);
    }
    return std::to_string(width) + "x" + std::to_string(height) + "p" + std::to_string(rateNum) + "/" + std::to_string(rateDen);
}

std::string formatLabel(int width, int height, int rateNum, int rateDen, bool interlaced)
{
    VideoFormat format{width, height, rateNum, rateDen};
    auto token = format.token();
    auto const p = token.find('p');
    if (p != std::string::npos)
    {
        std::string rate = token.substr(p + 1);
        char kind = interlaced ? 'i' : 'p';
        if (width >= 3840 && height >= 2160)
        {
            return std::string("2160") + kind + rate;
        }
        if (height >= 1080)
        {
            return std::string("1080") + kind + rate;
        }
        if (height >= 720)
        {
            return std::string("720") + kind + rate;
        }
        return std::to_string(width) + "x" + std::to_string(height) + kind + rate;
    }
    return token;
}

VideoFormat parseVideoFormat(std::string const& token)
{
    auto const x = token.find('x');
    auto const p = token.find('p', x == std::string::npos ? 0 : x);
    if (x == std::string::npos || p == std::string::npos || token.find('i') != std::string::npos)
    {
        throw ConfigError("video format must look like 1920x1080p50 (progressive only)");
    }
    long width = 0;
    long height = 0;
    if (!parseInt(token.substr(0, x), width) || !parseInt(token.substr(x + 1, p - x - 1), height))
    {
        throw ConfigError("video format raster is not numeric");
    }
    if ((width % 2) != 0 || (height % 2) != 0 || width < 2 || height < 2 || width > 3840 || height > 2160)
    {
        throw ConfigError("video format raster must be even and at most 3840x2160");
    }
    auto const rate = parseRate(token.substr(p + 1));
    if (!rate)
    {
        throw ConfigError("video format rate is not supported");
    }
    double const hz = static_cast<double>(rate->first) / static_cast<double>(rate->second);
    if (hz < 23.0 || hz > 60.5)
    {
        throw ConfigError("video format rate is outside 23.98–60");
    }
    return VideoFormat{static_cast<int>(width), static_cast<int>(height), rate->first, rate->second};
}

std::vector<SettingDef> const& settingSchema()
{
    static std::vector<SettingDef> const schema = {
        {"HOST_ID", "", true},
        {"MXL_DOMAIN_SCAN_PATH", "/Volumes/mxl", true},
        {"MV_OUTPUT_DOMAIN_DIR", "/Volumes/mxl/multiviewer", true},
        {"MV_OUTPUT_DOMAIN_ID", "", true},
        {"MV_STATE_DIR", "/config", true},
        {"MXL_CLEANUP_ON_EXIT", "false", true},
        {"MV_BACKEND", "auto", true},
        {"MV_GPU_FLOWS", "auto", true},
        {"MV_MAX_INPUTS", "16", true},
        {"MV_OUTPUTS", "1", true},
        {"MV_OUTPUT_FORMAT", "1920x1080p50", false},
        {"MV_INPUT_OFFSET_GRAINS", "2", false},
        {"MV_HOLD_MS", "1000", false},
        {"MV_HISTORY_DURATION_NS", "200000000", true},
        {"MV_LAYOUTS_FILE", "", false},
        {"MV_ACTIVE_LAYOUT", "2x2", false},
        {"MV_AUDIO_CHANNELS", "2", false},
        {"MV_AUDIO_FOLLOW", "1", false},
        {"MV_OVERLAY_HZ", "25", false},
        {"MV_OVERLAY", "burned", false},
        {"MV_FEED_METER_HZ", "50", false},
        {"MV_PREVIEW_FPS", "5", false},
        {"MV_PREVIEW_WIDTH", "480", false},
        {"MV_PREVIEW_MODE", "jpeg", true},
        {"PREVIEW_PUBLISH_URL", "", true},
        {"PREVIEW_PATH_PREFIX", "mxl-multiviewer", true},
        {"PREVIEW_WHEP_URL", "", true},
        {"PREVIEW_HLS_URL", "", true},
        {"WIDGET_FRAME_ANCESTORS", "'self'", true},
        {"MEDIAMTX_RTSP_PORT", "8754", true},
        {"MEDIAMTX_WHEP_PORT", "8789", true},
        {"MEDIAMTX_HLS_PORT", "8788", true},
        {"MEDIAMTX_ICE_UDP_PORT", "8389", true},
        {"MV_GRID", "24", false},
        {"MV_BLACK_Y", "32", false},
        {"MV_SILENCE_DBFS", "-60", false},
        {"MV_CLIP_LINEAR", "0.999", false},
        {"MV_ALARM_DEBOUNCE_MS", "500", false},
        {"MV_ALARM_CLEAR_MS", "500", false},
        {"MV_FREEZE_MS", "2000", false},
        {"MV_TIMEZONE", "", true},
        {"MV_BACKGROUND_FILE", "", false},
        {"MV_CONFIG_FILE", "", true},
        {"NMOS_ENABLE", "true", true},
        {"NMOS_REGISTRY_ADDRESS", "", true},
        {"NMOS_REGISTRY_PORT", "3210", true},
        {"NMOS_QUERY_ADDRESS", "", true},
        {"NMOS_QUERY_PORT", "", true},
        {"NMOS_DNS_SD", "false", true},
        {"NMOS_PORT", "3262", true},
        {"NMOS_SEED", "", true},
        {"NMOS_LABEL", "", true},
        {"NMOS_HOST_ADDRESS", "", true},
        {"NMOS_TAGS", "{}", true},
        {"WEB_ENABLE", "true", true},
        {"WEB_PORT", "8110", true},
        {"TSL_ENABLE", "true", true},
        {"TSL_UDP_PORT", "8910", true},
        {"TSL_TCP_PORT", "8911", true},
        {"TSL_V31", "false", true},
        {"TSL_SCREEN", "-1", false},
        {"TSL_MAP", "", false},
        {"LOG_LEVEL", "info", false},
        {"LOG_FORMAT", "json", true},
        {"SHUTDOWN_TIMEOUT_S", "10", true},
        {"MV_OUT1_FORMAT", "", false},
        {"MV_OUT1_LAYOUT", "", false},
        {"MV_OUT1_AUDIO_FOLLOW", "", false},
        {"MV_OUT1_AUDIO_CHANNELS", "", false},
        {"MV_OUT1_OVERLAY", "", false},
        {"MV_OUT2_FORMAT", "", false},
        {"MV_OUT2_LAYOUT", "", false},
        {"MV_OUT2_AUDIO_FOLLOW", "", false},
        {"MV_OUT2_AUDIO_CHANNELS", "", false},
        {"MV_OUT2_OVERLAY", "", false},
        {"MV_OUT3_FORMAT", "", false},
        {"MV_OUT3_LAYOUT", "", false},
        {"MV_OUT3_AUDIO_FOLLOW", "", false},
        {"MV_OUT3_AUDIO_CHANNELS", "", false},
        {"MV_OUT3_OVERLAY", "", false},
        {"MV_OUT4_FORMAT", "", false},
        {"MV_OUT4_LAYOUT", "", false},
        {"MV_OUT4_AUDIO_FOLLOW", "", false},
        {"MV_OUT4_AUDIO_CHANNELS", "", false},
        {"MV_OUT4_OVERLAY", "", false},
    };
    return schema;
}

std::string canonicalSetting(std::string const& key)
{
    if (key == "MXL_OUTPUT_DOMAIN_DIR")
    {
        return "MV_OUTPUT_DOMAIN_DIR";
    }
    if (key == "MXL_OUTPUT_DOMAIN_ID")
    {
        return "MV_OUTPUT_DOMAIN_ID";
    }
    return key;
}

bool knownSetting(std::string const& key)
{
    auto const name = canonicalSetting(key);
    for (auto const& def : settingSchema())
    {
        if (name == def.name)
        {
            return true;
        }
    }
    return false;
}

bool ipv4Literal(std::string const& text)
{
    int octets = 0;
    int value = -1;
    for (std::size_t i = 0; i <= text.size(); ++i)
    {
        bool const end = i == text.size();
        if (!end && text[i] >= '0' && text[i] <= '9')
        {
            if (value < 0)
            {
                value = 0;
            }
            value = value * 10 + (text[i] - '0');
            if (value > 255)
            {
                return false;
            }
            continue;
        }
        if ((end || text[i] == '.') && value >= 0)
        {
            ++octets;
            value = -1;
            if (end)
            {
                break;
            }
            continue;
        }
        return false;
    }
    return octets == 4 && text.find("..") == std::string::npos && text.back() != '.';
}

bool announceableIpv4(std::string const& text)
{
    if (!ipv4Literal(text) || text == "0.0.0.0" || text.rfind("127.", 0) == 0)
    {
        return false;
    }
    return true;
}

std::string firstNonLoopbackIpv4()
{
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0)
    {
        return {};
    }
    std::string found;
    for (auto* item = list; item != nullptr; item = item->ifa_next)
    {
        if (item->ifa_addr == nullptr || item->ifa_addr->sa_family != AF_INET)
        {
            continue;
        }
        char buffer[INET_ADDRSTRLEN] = {};
        auto const* address = reinterpret_cast<sockaddr_in const*>(item->ifa_addr);
        if (inet_ntop(AF_INET, &address->sin_addr, buffer, sizeof(buffer)) == nullptr)
        {
            continue;
        }
        std::string const text(buffer);
        if (announceableIpv4(text))
        {
            found = text;
            break;
        }
    }
    freeifaddrs(list);
    return found;
}

std::map<std::string, std::vector<std::string>> parseNmosTags(std::string const& text)
{
    std::map<std::string, std::vector<std::string>> tags;
    if (text.empty() || text == "{}")
    {
        return tags;
    }
    std::string error;
    auto const root = json::parse(text, error);
    if (!error.empty() || !root.is<picojson::object>())
    {
        throw ConfigError("NMOS_TAGS must be a JSON object of string arrays");
    }
    for (auto const& [name, value] : root.get<picojson::object>())
    {
        if (!value.is<picojson::array>())
        {
            throw ConfigError("NMOS_TAGS value for " + name + " must be an array of strings");
        }
        for (auto const& item : value.get<picojson::array>())
        {
            if (!item.is<std::string>())
            {
                throw ConfigError("NMOS_TAGS value for " + name + " must be an array of strings");
            }
            tags[name].push_back(item.get<std::string>());
        }
    }
    return tags;
}

bool knownTimeZone(std::string const& name)
{
    if (name.empty() || name.front() == '/' || name.find("..") != std::string::npos)
    {
        return false;
    }
    for (char const c : name)
    {
        if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '/' && c != '_' && c != '-' && c != '+')
        {
            return false;
        }
    }
    char const* dir = std::getenv("TZDIR");
    std::ifstream in(std::string(dir != nullptr && *dir != '\0' ? dir : "/usr/share/zoneinfo") + "/" + name, std::ios::binary);
    char magic[4] = {};
    return in.read(magic, sizeof(magic)) && std::string(magic, sizeof(magic)) == "TZif";
}

std::string hostnameString()
{
    char buffer[256] = {};
    if (gethostname(buffer, sizeof(buffer) - 1) != 0)
    {
        return "multiviewer";
    }
    return buffer;
}

Config loadConfig(std::map<std::string, std::string> const& env, std::map<std::string, std::string> const& file)
{
    for (auto const& [key, value] : file)
    {
        (void)value;
        if (!knownSetting(key))
        {
            throw ConfigError("unknown config key " + key);
        }
    }
    auto raw = [&](char const* key) {
        char const* fallback = nullptr;
        for (auto const& def : settingSchema())
        {
            if (std::string(def.name) == key)
            {
                fallback = def.defaultValue;
                break;
            }
        }
        char const* alias = nullptr;
        if (std::string(key) == "MV_OUTPUT_DOMAIN_DIR")
        {
            alias = "MXL_OUTPUT_DOMAIN_DIR";
        }
        else if (std::string(key) == "MV_OUTPUT_DOMAIN_ID")
        {
            alias = "MXL_OUTPUT_DOMAIN_ID";
        }
        if (auto const it = env.find(key); it != env.end())
        {
            return it->second;
        }
        if (alias != nullptr)
        {
            if (auto const it = env.find(alias); it != env.end())
            {
                return it->second;
            }
        }
        if (auto const it = file.find(key); it != file.end())
        {
            return it->second;
        }
        if (alias != nullptr)
        {
            if (auto const it = file.find(alias); it != file.end())
            {
                return it->second;
            }
        }
        return fallback == nullptr ? std::string{} : std::string(fallback);
    };

    Config cfg;
    cfg.hostId = raw("HOST_ID");
    if (cfg.hostId.empty())
    {
        cfg.hostId = hostnameString();
    }
    cfg.scanPath = raw("MXL_DOMAIN_SCAN_PATH");
    cfg.outputDomainDir = raw("MV_OUTPUT_DOMAIN_DIR");
    cfg.outputDomainId = raw("MV_OUTPUT_DOMAIN_ID");
    cfg.stateDir = raw("MV_STATE_DIR");
    if (cfg.stateDir.empty())
    {
        throw ConfigError("MV_STATE_DIR must not be empty");
    }
    cfg.cleanupOnExit = requireBool("MXL_CLEANUP_ON_EXIT", raw("MXL_CLEANUP_ON_EXIT"));
    cfg.backend = lower(raw("MV_BACKEND"));
    requireEnum("MV_BACKEND", cfg.backend, {"auto", "cuda", "cpu"});
    cfg.gpuFlows = lower(raw("MV_GPU_FLOWS"));
    requireEnum("MV_GPU_FLOWS", cfg.gpuFlows, {"auto", "off"});
    cfg.maxInputs = requireInt("MV_MAX_INPUTS", raw("MV_MAX_INPUTS"), 1, 32);
    cfg.outputs = requireInt("MV_OUTPUTS", raw("MV_OUTPUTS"), 1, 4);
    cfg.outputFormat = parseVideoFormat(raw("MV_OUTPUT_FORMAT"));
    cfg.inputOffsetGrains = requireInt("MV_INPUT_OFFSET_GRAINS", raw("MV_INPUT_OFFSET_GRAINS"), 0, 30);
    cfg.holdMs = requireInt("MV_HOLD_MS", raw("MV_HOLD_MS"), 0, 60000);
    long history = 0;
    if (!parseInt(raw("MV_HISTORY_DURATION_NS"), history) || history < 1000000)
    {
        throw ConfigError("MV_HISTORY_DURATION_NS must be at least 1000000");
    }
    cfg.historyNs = static_cast<std::uint64_t>(history);
    cfg.layoutsFile = raw("MV_LAYOUTS_FILE");
    cfg.activeLayout = raw("MV_ACTIVE_LAYOUT");
    if (cfg.activeLayout.empty())
    {
        throw ConfigError("MV_ACTIVE_LAYOUT must not be empty");
    }
    cfg.audioChannels = requireInt("MV_AUDIO_CHANNELS", raw("MV_AUDIO_CHANNELS"), 0, 16);
    if (cfg.audioChannels != 0 && cfg.audioChannels != 2 && cfg.audioChannels != 16)
    {
        throw ConfigError("MV_AUDIO_CHANNELS must be 0, 2, or 16");
    }
    cfg.audioFollow = requireInt("MV_AUDIO_FOLLOW", raw("MV_AUDIO_FOLLOW"), 0, cfg.maxInputs);
    cfg.overlayHz = requireInt("MV_OVERLAY_HZ", raw("MV_OVERLAY_HZ"), 1, 60);
    cfg.overlay = raw("MV_OVERLAY");
    if (cfg.overlay != "burned" && cfg.overlay != "none")
    {
        throw ConfigError("MV_OVERLAY must be burned or none");
    }
    cfg.feedMeterHz = requireInt("MV_FEED_METER_HZ", raw("MV_FEED_METER_HZ"), 1, 100);
    cfg.previewFps = requireInt("MV_PREVIEW_FPS", raw("MV_PREVIEW_FPS"), 0, 30); // 0: no preview
    cfg.previewWidth = requireInt("MV_PREVIEW_WIDTH", raw("MV_PREVIEW_WIDTH"), 160, 1920);
    cfg.previewMode = lower(raw("MV_PREVIEW_MODE"));
    requireEnum("MV_PREVIEW_MODE", cfg.previewMode, {"jpeg", "webrtc"});
    cfg.previewPublishUrl = normalizeBaseUrl("PREVIEW_PUBLISH_URL", raw("PREVIEW_PUBLISH_URL"), {"rtsp", "rtsps"});
    cfg.previewPathPrefix = normalizePathPrefix(raw("PREVIEW_PATH_PREFIX"));
    cfg.previewWhepUrl = normalizeBaseUrl("PREVIEW_WHEP_URL", raw("PREVIEW_WHEP_URL"), {"http", "https"});
    cfg.previewHlsUrl = normalizeBaseUrl("PREVIEW_HLS_URL", raw("PREVIEW_HLS_URL"), {"http", "https"});
    cfg.widgetFrameAncestors = raw("WIDGET_FRAME_ANCESTORS");
    if (cfg.widgetFrameAncestors.empty())
    {
        cfg.widgetFrameAncestors = Config{}.widgetFrameAncestors;
    }
    // One CSP directive's source list: a ';' or ',' would start another directive or policy.
    for (unsigned char const c : cfg.widgetFrameAncestors)
    {
        if (c < 0x20 || c == 0x7f || c == ';' || c == ',')
        {
            throw ConfigError("WIDGET_FRAME_ANCESTORS must be a CSP source list, e.g. 'self' https://designer.example");
        }
    }
    cfg.mediamtxRtspPort = requireInt("MEDIAMTX_RTSP_PORT", raw("MEDIAMTX_RTSP_PORT"), 1, 65535);
    cfg.mediamtxWhepPort = requireInt("MEDIAMTX_WHEP_PORT", raw("MEDIAMTX_WHEP_PORT"), 1, 65535);
    cfg.mediamtxHlsPort = requireInt("MEDIAMTX_HLS_PORT", raw("MEDIAMTX_HLS_PORT"), 1, 65535);
    cfg.mediamtxIcePort = requireInt("MEDIAMTX_ICE_UDP_PORT", raw("MEDIAMTX_ICE_UDP_PORT"), 1, 65535);
    cfg.grid = requireInt("MV_GRID", raw("MV_GRID"), 1, 96);
    cfg.blackY = requireInt("MV_BLACK_Y", raw("MV_BLACK_Y"), 0, 1023);
    if (!parseDouble(raw("MV_SILENCE_DBFS"), cfg.silenceDbfs) || cfg.silenceDbfs > 0 || cfg.silenceDbfs < -120)
    {
        throw ConfigError("MV_SILENCE_DBFS must be between -120 and 0");
    }
    if (!parseDouble(raw("MV_CLIP_LINEAR"), cfg.clipLinear) || cfg.clipLinear <= 0 || cfg.clipLinear > 1)
    {
        throw ConfigError("MV_CLIP_LINEAR must be in (0,1]");
    }
    cfg.alarmDebounceMs = requireInt("MV_ALARM_DEBOUNCE_MS", raw("MV_ALARM_DEBOUNCE_MS"), 0, 60000);
    cfg.alarmClearMs = requireInt("MV_ALARM_CLEAR_MS", raw("MV_ALARM_CLEAR_MS"), 0, 60000);
    cfg.freezeMs = requireInt("MV_FREEZE_MS", raw("MV_FREEZE_MS"), 1000, 600000);
    cfg.timezone = raw("MV_TIMEZONE");
    if (!cfg.timezone.empty() && !knownTimeZone(cfg.timezone))
    {
        throw ConfigError("MV_TIMEZONE must be an IANA time zone such as Europe/Zurich");
    }
    cfg.backgroundFile = raw("MV_BACKGROUND_FILE");
    cfg.configFile = raw("MV_CONFIG_FILE");
    cfg.nmosEnable = requireBool("NMOS_ENABLE", raw("NMOS_ENABLE"));
    cfg.nmosRegistryAddress = raw("NMOS_REGISTRY_ADDRESS");
    cfg.nmosRegistryPort = requireInt("NMOS_REGISTRY_PORT", raw("NMOS_REGISTRY_PORT"), 1, 65535);
    cfg.nmosQueryAddress = raw("NMOS_QUERY_ADDRESS");
    if (cfg.nmosQueryAddress.empty())
    {
        cfg.nmosQueryAddress = cfg.nmosRegistryAddress;
    }
    auto const queryPortText = raw("NMOS_QUERY_PORT");
    if (queryPortText.empty())
    {
        if (cfg.nmosRegistryPort >= 65535)
        {
            throw ConfigError("NMOS_QUERY_PORT defaults to NMOS_REGISTRY_PORT + 1, which is not a valid port; set NMOS_QUERY_PORT");
        }
        cfg.nmosQueryPort = cfg.nmosRegistryPort + 1;
    }
    else
    {
        cfg.nmosQueryPort = requireInt("NMOS_QUERY_PORT", queryPortText, 1, 65535);
    }
    cfg.nmosDnsSd = requireBool("NMOS_DNS_SD", raw("NMOS_DNS_SD"));
    cfg.nmosPort = requireInt("NMOS_PORT", raw("NMOS_PORT"), 1, 65534);
    cfg.nmosSeed = raw("NMOS_SEED");
    if (cfg.nmosSeed.empty())
    {
        cfg.nmosSeed = cfg.hostId + "-multiviewer";
    }
    cfg.nmosLabel = raw("NMOS_LABEL");
    cfg.nmosHostAddress = raw("NMOS_HOST_ADDRESS");
    if (cfg.nmosHostAddress.empty())
    {
        cfg.nmosHostAddress = firstNonLoopbackIpv4();
    }
    if (cfg.nmosEnable && !announceableIpv4(cfg.nmosHostAddress))
    {
        throw ConfigError("NMOS_HOST_ADDRESS must be a non-loopback IPv4 address");
    }
    cfg.nmosTags = parseNmosTags(raw("NMOS_TAGS"));
    cfg.webEnable = requireBool("WEB_ENABLE", raw("WEB_ENABLE"));
    cfg.webPort = requireInt("WEB_PORT", raw("WEB_PORT"), 1, 65535);
    cfg.tslEnable = requireBool("TSL_ENABLE", raw("TSL_ENABLE"));
    cfg.tslUdpPort = requireInt("TSL_UDP_PORT", raw("TSL_UDP_PORT"), 1, 65535);
    cfg.tslTcpPort = requireInt("TSL_TCP_PORT", raw("TSL_TCP_PORT"), 1, 65535);
    cfg.tslV31 = requireBool("TSL_V31", raw("TSL_V31"));
    cfg.tslScreen = requireInt("TSL_SCREEN", raw("TSL_SCREEN"), -1, 65535);
    cfg.tslMap = raw("TSL_MAP");
    validateMap(cfg.tslMap, cfg.maxInputs);
    cfg.logLevel = lower(raw("LOG_LEVEL"));
    requireEnum("LOG_LEVEL", cfg.logLevel, {"trace", "debug", "info", "warn", "error"});
    cfg.logFormat = lower(raw("LOG_FORMAT"));
    requireEnum("LOG_FORMAT", cfg.logFormat, {"json", "text"});
    cfg.shutdownTimeoutS = requireInt("SHUTDOWN_TIMEOUT_S", raw("SHUTDOWN_TIMEOUT_S"), 1, 120);
    checkPorts(cfg);

    if (cfg.scanPath.empty() || cfg.outputDomainDir.empty())
    {
        throw ConfigError("MXL paths must not be empty");
    }

    cfg.heads.resize(static_cast<std::size_t>(cfg.outputs));
    for (int h = 0; h < cfg.outputs; ++h)
    {
        auto const prefix = "MV_OUT" + std::to_string(h + 1) + "_";
        HeadConfig head;
        head.format = cfg.outputFormat;
        head.layout = cfg.activeLayout;
        head.audioFollow = cfg.audioFollow;
        head.audioChannels = cfg.audioChannels;
        head.overlay = cfg.overlay;
        auto const format = raw((prefix + "FORMAT").c_str());
        if (!format.empty())
        {
            head.format = parseVideoFormat(format);
        }
        else if (h == 0)
        {
            head.format = cfg.outputFormat;
        }
        auto const layout = raw((prefix + "LAYOUT").c_str());
        if (!layout.empty())
        {
            head.layout = layout;
            head.layoutSet = true;
        }
        auto const follow = raw((prefix + "AUDIO_FOLLOW").c_str());
        if (!follow.empty())
        {
            head.audioFollow = requireInt(prefix + "AUDIO_FOLLOW", follow, 0, cfg.maxInputs);
        }
        auto const channels = raw((prefix + "AUDIO_CHANNELS").c_str());
        if (!channels.empty())
        {
            head.audioChannels = requireInt(prefix + "AUDIO_CHANNELS", channels, 0, 16);
            if (head.audioChannels != 0 && head.audioChannels != 2 && head.audioChannels != 16)
            {
                throw ConfigError(prefix + "AUDIO_CHANNELS must be 0, 2, or 16");
            }
        }
        auto const overlay = raw((prefix + "OVERLAY").c_str());
        if (!overlay.empty())
        {
            if (overlay != "burned" && overlay != "none")
            {
                throw ConfigError(prefix + "OVERLAY must be burned or none");
            }
            head.overlay = overlay;
        }
        cfg.heads[static_cast<std::size_t>(h)] = head;
    }
    if (!raw("MV_OUT1_FORMAT").empty())
    {
        cfg.outputFormat = cfg.heads[0].format;
    }
    return cfg;
}
} // namespace mv

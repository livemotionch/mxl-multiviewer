#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace mv
{
struct HttpRequest
{
    std::string method;
    std::string path;
    std::string query;
    std::string body;
    std::map<std::string, std::string> headers;
};

struct HttpResponse
{
    int status = 200;
    std::string contentType = "text/plain";
    std::string body;
    bool websocket = false;
    // WebSocket channel ("" is /api/v1/events); body, when set, is sent as the first text message.
    std::string channel{};
    // Extra response headers (CSP of the widget routes, CORS of /widgets).
    std::vector<std::pair<std::string, std::string>> headers{};
};

using HttpHandler = std::function<HttpResponse(HttpRequest const&)>;

class HttpServer
{
public:
    HttpServer();
    ~HttpServer();
    HttpServer(HttpServer const&) = delete;
    HttpServer& operator=(HttpServer const&) = delete;

    void start(int port, HttpHandler handler);
    void stop();
    [[nodiscard]] int port() const;
    void broadcast(std::string const& text);
    // To the WebSockets of one channel only; binary sends an opcode 2 frame.
    void broadcastTo(std::string const& channel, std::string const& data, bool binary = false);
    // WebSocket clients of one channel.
    [[nodiscard]] int channelClients(std::string const& channel) const;
    // Bytes sent on a channel since start (frames included).
    [[nodiscard]] std::uint64_t channelBytes(std::string const& channel) const;

private:
    struct Impl;
    Impl* impl_;
};
} // namespace mv

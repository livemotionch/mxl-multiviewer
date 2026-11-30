#include "ops/httpserver.hpp"

#include "util/sha1.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <map>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace mv
{
namespace
{
constexpr std::size_t kMaxBodyBytes = 16u * 1024u * 1024u;

std::string lower(std::string text)
{
    for (char& c : text)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

// One unmasked WebSocket frame (RFC 6455): text (0x81) or binary (0x82), any length.
std::string wsFrame(std::string const& data, bool binary)
{
    std::string frame;
    frame.reserve(data.size() + 10);
    frame.push_back(static_cast<char>(binary ? 0x82 : 0x81));
    auto const n = static_cast<std::uint64_t>(data.size());
    if (n < 126)
    {
        frame.push_back(static_cast<char>(n));
    }
    else if (n < 65536)
    {
        frame.push_back(static_cast<char>(126));
        frame.push_back(static_cast<char>((n >> 8) & 0xff));
        frame.push_back(static_cast<char>(n & 0xff));
    }
    else
    {
        frame.push_back(static_cast<char>(127));
        for (int shift = 56; shift >= 0; shift -= 8)
        {
            frame.push_back(static_cast<char>((n >> shift) & 0xff));
        }
    }
    frame += data;
    return frame;
}

bool sendAll(int fd, char const* data, std::size_t size)
{
    std::size_t sent = 0;
    while (sent < size)
    {
        auto const n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n <= 0)
        {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

std::string statusText(int status)
{
    switch (status)
    {
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 204:
        return "No Content";
    case 400:
        return "Bad Request";
    case 404:
        return "Not Found";
    case 409:
        return "Conflict";
    case 413:
        return "Payload Too Large";
    case 426:
        return "Upgrade Required";
    case 503:
        return "Service Unavailable";
    default:
        return "Error";
    }
}
} // namespace

struct HttpServer::Impl
{
    int listenFd = -1;
    int boundPort = 0;
    std::atomic<bool> run{false};
    std::thread thread;
    HttpHandler handler;
    std::mutex clientMu;
    std::vector<int> sockets;
    struct Conn
    {
        int fd = -1;
        bool websocket = false;
        std::string buffer;
        std::string channel{};
    };
    std::map<std::string, std::uint64_t> sentBytes;
    std::mutex connMu;
    std::vector<Conn> conns;

    void loop()
    {
        while (run.load())
        {
            std::vector<pollfd> fds;
            fds.push_back(pollfd{listenFd, POLLIN, 0});
            {
                std::lock_guard lock{connMu};
                for (auto const& conn : conns)
                {
                    fds.push_back(pollfd{conn.fd, POLLIN, 0});
                }
            }
            int const ready = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), 200);
            if (ready < 0)
            {
                continue;
            }
            if (!fds.empty() && (fds[0].revents & POLLIN) != 0)
            {
                int const fd = ::accept(listenFd, nullptr, nullptr);
                if (fd >= 0)
                {
                    std::lock_guard lock{connMu};
                    conns.push_back(Conn{fd, false, {}, {}});
                }
            }
            struct Job
            {
                int fd = -1;
                HttpRequest request;
            };
            std::vector<Job> jobs;
            std::vector<int> drop;
            {
                std::lock_guard lock{connMu};
                for (std::size_t i = 1; i < fds.size(); ++i)
                {
                    if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0)
                    {
                        continue;
                    }
                    auto& conn = conns[i - 1];
                    char buf[4096];
                    auto const n = ::recv(conn.fd, buf, sizeof(buf), 0);
                    if (n <= 0)
                    {
                        drop.push_back(conn.fd);
                        continue;
                    }
                    conn.buffer.append(buf, buf + n);
                    if (conn.websocket)
                    {
                        if (!conn.buffer.empty() && (static_cast<unsigned char>(conn.buffer[0]) & 0x0f) == 0x8)
                        {
                            drop.push_back(conn.fd);
                        }
                        conn.buffer.clear();
                        continue;
                    }
                    auto const headerEnd = conn.buffer.find("\r\n\r\n");
                    if (headerEnd == std::string::npos)
                    {
                        continue;
                    }
                    std::string const head = conn.buffer.substr(0, headerEnd);
                    std::size_t bodyLen = 0;
                    HttpRequest request;
                    std::istringstream lines(head);
                    std::string requestLine;
                    std::getline(lines, requestLine);
                    if (!requestLine.empty() && requestLine.back() == '\r')
                    {
                        requestLine.pop_back();
                    }
                    {
                        std::istringstream rl(requestLine);
                        std::string target;
                        rl >> request.method >> target;
                        auto const q = target.find('?');
                        if (q == std::string::npos)
                        {
                            request.path = target;
                        }
                        else
                        {
                            request.path = target.substr(0, q);
                            request.query = target.substr(q + 1);
                        }
                    }
                    std::string line;
                    while (std::getline(lines, line))
                    {
                        if (!line.empty() && line.back() == '\r')
                        {
                            line.pop_back();
                        }
                        auto const colon = line.find(':');
                        if (colon == std::string::npos)
                        {
                            continue;
                        }
                        auto key = lower(line.substr(0, colon));
                        auto value = line.substr(colon + 1);
                        while (!value.empty() && value.front() == ' ')
                        {
                            value.erase(value.begin());
                        }
                        request.headers[key] = value;
                        if (key == "content-length")
                        {
                            bodyLen = static_cast<std::size_t>(std::strtoul(value.c_str(), nullptr, 10));
                        }
                    }
                    // Uploads (pictures, imports) are a few MiB; a larger body is refused before it is read.
                    if (bodyLen > kMaxBodyBytes)
                    {
                        std::string const body = "{\"error\":\"the body is too large\"}";
                        std::string const refused = "HTTP/1.1 413 " + statusText(413) + "\r\nContent-Type: application/json\r\nContent-Length: " +
                                                    std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                        sendAll(conn.fd, refused.data(), refused.size());
                        drop.push_back(conn.fd);
                        continue;
                    }
                    if (conn.buffer.size() < headerEnd + 4 + bodyLen)
                    {
                        continue;
                    }
                    request.body = conn.buffer.substr(headerEnd + 4, bodyLen);
                    conn.buffer.erase(0, headerEnd + 4 + bodyLen);
                    jobs.push_back(Job{conn.fd, std::move(request)});
                }
            }
            std::vector<std::pair<int, std::string>> upgraded;
            for (auto const& job : jobs)
            {
                HttpResponse response;
                if (handler)
                {
                    response = handler(job.request);
                }
                if (response.websocket)
                {
                    auto const keyIt = job.request.headers.find("sec-websocket-key");
                    auto const key = keyIt == job.request.headers.end() ? std::string{} : keyIt->second;
                    auto const digest = sha1(std::string_view(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
                    auto const accept = base64Encode(digest.data(), digest.size());
                    std::string upgrade = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + accept +
                                          "\r\n\r\n";
                    if (!sendAll(job.fd, upgrade.data(), upgrade.size()))
                    {
                        drop.push_back(job.fd);
                    }
                    else
                    {
                        timeval timeout{};
                        timeout.tv_usec = 500000;
                        ::setsockopt(job.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
                        if (!response.body.empty())
                        {
                            auto const frame = wsFrame(response.body, false);
                            sendAll(job.fd, frame.data(), frame.size());
                        }
                        upgraded.emplace_back(job.fd, response.channel);
                    }
                    continue;
                }
                std::string message = "HTTP/1.1 " + std::to_string(response.status) + " " + statusText(response.status) + "\r\nContent-Type: " +
                                      response.contentType + "\r\nContent-Length: " + std::to_string(response.body.size()) + "\r\n";
                for (auto const& [name, value] : response.headers)
                {
                    message += name + ": " + value + "\r\n";
                }
                message += "Connection: close\r\n\r\n" + response.body;
                sendAll(job.fd, message.data(), message.size());
                drop.push_back(job.fd);
            }
            if (!upgraded.empty())
            {
                std::lock_guard lock{connMu};
                for (auto& conn : conns)
                {
                    for (auto const& [fd, channel] : upgraded)
                    {
                        if (fd == conn.fd)
                        {
                            conn.websocket = true;
                            conn.channel = channel;
                        }
                    }
                }
            }
            if (!drop.empty())
            {
                std::lock_guard lock{connMu};
                for (int fd : drop)
                {
                    ::close(fd);
                }
                conns.erase(std::remove_if(conns.begin(), conns.end(), [&](Conn const& conn) {
                    return std::find(drop.begin(), drop.end(), conn.fd) != drop.end();
                }),
                    conns.end());
            }
        }
    }
};

HttpServer::HttpServer()
    : impl_(new Impl)
{
}

HttpServer::~HttpServer()
{
    stop();
    delete impl_;
}

void HttpServer::start(int port, HttpHandler handler)
{
    stop();
    impl_->handler = std::move(handler);
    impl_->listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (impl_->listenFd < 0)
    {
        throw std::runtime_error("socket failed");
    }
    int const one = 1;
    ::setsockopt(impl_->listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::bind(impl_->listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        ::close(impl_->listenFd);
        impl_->listenFd = -1;
        throw std::runtime_error("bind failed");
    }
    sockaddr_in bound{};
    socklen_t len = sizeof(bound);
    ::getsockname(impl_->listenFd, reinterpret_cast<sockaddr*>(&bound), &len);
    impl_->boundPort = ntohs(bound.sin_port);
    if (::listen(impl_->listenFd, 64) != 0)
    {
        throw std::runtime_error("listen failed");
    }
    impl_->run.store(true);
    impl_->thread = std::thread([this] { impl_->loop(); });
}

void HttpServer::stop()
{
    if (impl_ == nullptr)
    {
        return;
    }
    impl_->run.store(false);
    if (impl_->listenFd >= 0)
    {
        ::shutdown(impl_->listenFd, SHUT_RDWR);
        ::close(impl_->listenFd);
        impl_->listenFd = -1;
    }
    if (impl_->thread.joinable())
    {
        impl_->thread.join();
    }
    std::lock_guard lock{impl_->connMu};
    for (auto& conn : impl_->conns)
    {
        ::close(conn.fd);
    }
    impl_->conns.clear();
}

int HttpServer::port() const
{
    return impl_->boundPort;
}

void HttpServer::broadcast(std::string const& text)
{
    broadcastTo("", text, false);
}

void HttpServer::broadcastTo(std::string const& channel, std::string const& data, bool binary)
{
    auto const frame = wsFrame(data, binary);
    std::lock_guard lock{impl_->connMu};
    for (auto& conn : impl_->conns)
    {
        if (conn.websocket && conn.channel == channel)
        {
            // A client that does not read for the send timeout is cut off (the poll loop then
            // drops it); one slow client never stalls the sender for longer.
            if (!sendAll(conn.fd, frame.data(), frame.size()))
            {
                ::shutdown(conn.fd, SHUT_RDWR);
                continue;
            }
            impl_->sentBytes[channel] += frame.size();
        }
    }
}

int HttpServer::channelClients(std::string const& channel) const
{
    std::lock_guard lock{impl_->connMu};
    return static_cast<int>(std::count_if(impl_->conns.begin(), impl_->conns.end(), [&](auto const& conn) { return conn.websocket && conn.channel == channel; }));
}

std::uint64_t HttpServer::channelBytes(std::string const& channel) const
{
    std::lock_guard lock{impl_->connMu};
    auto const it = impl_->sentBytes.find(channel);
    return it == impl_->sentBytes.end() ? 0 : it->second;
}
} // namespace mv

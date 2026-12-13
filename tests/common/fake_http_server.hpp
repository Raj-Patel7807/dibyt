#pragma once
// Minimal loopback HTTP server for tests: one request per connection. The handler
// returns the complete raw response, so tests can also send broken replies.
#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "common/networking/tcp.hpp"

namespace dibyt::test {

struct FakeRequest {
    std::string method;
    std::string path;
    std::string authorization;
    std::string body;
};

inline std::string http_reply(int status, const std::string& body) {
    return "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: application/json\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

class FakeHttpServer {
public:
    using Handler = std::function<std::string(const FakeRequest&)>;

    explicit FakeHttpServer(Handler handler) : handler_(std::move(handler)) {}
    ~FakeHttpServer() { stop(); }

    bool start(uint16_t port = 0) {
        if (server_.start("127.0.0.1", port, 8) != core::ErrorCode::kOk) {
            return false;
        }
        running_ = true;
        thread_ = std::thread([this] {
            while (running_.load()) {
                networking::TcpConnection conn;
                if (server_.accept_connection(std::chrono::milliseconds(100), conn) == core::ErrorCode::kOk) {
                    serve(conn);
                }
            }
        });
        return true;
    }

    void stop() {
        running_ = false;
        if (thread_.joinable()) {
            thread_.join();
        }
        server_.stop();
    }

    [[nodiscard]] uint16_t port() const noexcept { return server_.bound_port(); }

private:
    void serve(networking::TcpConnection& conn) {
        std::string data;
        std::vector<uint8_t> buffer(8192);
        size_t head_end = std::string::npos;
        size_t length = 0;
        FakeRequest request;
        while (head_end == std::string::npos || data.size() < head_end + length) {
            size_t got = 0;
            if (conn.recv_some(buffer, got) != core::ErrorCode::kOk || got == 0) {
                return;
            }
            data.append(reinterpret_cast<const char*>(buffer.data()), got);
            if (head_end == std::string::npos && (head_end = data.find("\r\n\r\n")) != std::string::npos) {
                const std::string head = data.substr(0, head_end);
                head_end += 4;
                const auto sp1 = head.find(' ');
                const auto sp2 = head.find(' ', sp1 + 1);
                request.method = head.substr(0, sp1);
                request.path = head.substr(sp1 + 1, sp2 - sp1 - 1);
                for (size_t pos = head.find("\r\n"); pos != std::string::npos;) {
                    const auto end = head.find("\r\n", pos + 2);
                    const auto line = head.substr(pos + 2, end == std::string::npos ? std::string::npos : end - pos - 2);
                    if (line.rfind("Content-Length: ", 0) == 0) length = std::stoul(line.substr(16));
                    if (line.rfind("Authorization: ", 0) == 0) request.authorization = line.substr(15);
                    pos = end;
                }
            }
        }
        request.body = data.substr(head_end, length);
        const auto reply = handler_(request);
        (void)conn.send_all({reinterpret_cast<const uint8_t*>(reply.data()), reply.size()});
    }

    Handler handler_;
    networking::TcpServer server_;
    std::atomic<bool> running_{false};
    std::thread thread_;
};

} // namespace dibyt::test

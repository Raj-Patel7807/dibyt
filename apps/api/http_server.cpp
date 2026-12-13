#include "http_server.hpp"

#include <array>
#include <charconv>
#include <chrono>

namespace dibyt::api {

namespace {

using core::ErrorCode;

const char* reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 413: return "Content Too Large";
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        default: return status < 500 ? "Bad Request" : "Internal Server Error";
    }
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    return text;
}

HttpMethod method_from(std::string_view text) {
    if (text == "GET") return HttpMethod::kGet;
    if (text == "POST") return HttpMethod::kPost;
    if (text == "PUT") return HttpMethod::kPut;
    if (text == "DELETE") return HttpMethod::kDelete;
    if (text == "OPTIONS") return HttpMethod::kOptions;
    return HttpMethod::kUnsupported;
}

void send_response(networking::TcpConnection& conn, const HttpResponse& resp) {
    const auto wire = serialize_response(resp);
    (void)conn.send_all(std::span(reinterpret_cast<const uint8_t*>(wire.data()), wire.size()));
}

} // namespace

int parse_request_head(std::string_view head, HttpRequest& out) {
    const auto line_end = head.find("\r\n");
    const auto request_line = head.substr(0, line_end);
    const auto sp1 = request_line.find(' ');
    const auto sp2 = request_line.rfind(' ');
    if (sp1 == std::string_view::npos || sp2 == sp1) {
        return 400;
    }
    const auto version = request_line.substr(sp2 + 1);
    if (version != "HTTP/1.1" && version != "HTTP/1.0") {
        return 400;
    }
    out.method = method_from(request_line.substr(0, sp1));
    if (out.method == HttpMethod::kUnsupported) {
        return 501;
    }
    const auto target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
    if (target.empty() || target.front() != '/' || target.find_first_of(" \t") != std::string_view::npos) {
        return 400;
    }
    const auto q = target.find('?');
    out.path = std::string(target.substr(0, q));
    out.query = q == std::string_view::npos ? std::string{} : std::string(target.substr(q + 1));
    if (out.path.find("..") != std::string::npos || out.path.find('%') != std::string::npos) {
        return 400; // no encoded or relative paths: every route is a plain literal
    }

    std::string_view rest = line_end == std::string_view::npos ? std::string_view{} : head.substr(line_end + 2);
    size_t count = 0;
    while (!rest.empty()) {
        const auto end = rest.find("\r\n");
        const auto line = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 2);
        if (line.empty()) {
            continue;
        }
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0 || ++count > 64) {
            return colon == std::string_view::npos || colon == 0 ? 400 : 431;
        }
        auto name = lower(line.substr(0, colon));
        if (name.find_first_of(" \t") != std::string::npos) {
            return 400;
        }
        if (out.headers.contains(name) && (name == "host" || name == "content-length" || name == "authorization")) {
            return 400; // duplicates of these are ambiguous
        }
        out.headers[std::move(name)] = std::string(trim(line.substr(colon + 1)));
    }
    return 0;
}

std::string serialize_response(const HttpResponse& resp) {
    std::string out = "HTTP/1.1 " + std::to_string(resp.status_code) + " " + reason_phrase(resp.status_code) + "\r\n";
    for (const auto& [name, value] : resp.headers) {
        out += name + ": " + value + "\r\n";
    }
    out += "X-Content-Type-Options: nosniff\r\n";
    out += "Content-Length: " + std::to_string(resp.body.size()) + "\r\nConnection: close\r\n\r\n";
    return out + resp.body;
}

ErrorCode LocalApiServer::start(std::string_view bind_address, uint16_t port) {
    if (bind_address != "127.0.0.1" && bind_address != "::1") {
        return ErrorCode::kSecurityViolation;
    }
    if (auto err = listener_.start(bind_address, port, 16); err != ErrorCode::kOk) {
        return err;
    }
    stopping_ = false;
    thread_ = std::thread(&LocalApiServer::accept_loop, this);
    return ErrorCode::kOk;
}

void LocalApiServer::stop() noexcept {
    if (stopping_.exchange(true)) {
        return;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    listener_.stop();
}

void LocalApiServer::accept_loop() {
    while (!stopping_.load()) {
        networking::TcpConnection conn;
        if (listener_.accept_connection(std::chrono::milliseconds(100), conn) != ErrorCode::kOk) {
            continue;
        }
        handle(conn);
        conn.close();
    }
}

void LocalApiServer::handle(networking::TcpConnection& conn) {
    std::string data;
    std::array<uint8_t, 4096> buffer{};
    size_t head_end = std::string::npos;
    while ((head_end = data.find("\r\n\r\n")) == std::string::npos) {
        if (data.size() > kMaxHeaderBytes) {
            send_response(conn, error_response(431, "invalid_argument", "headers too large", ""));
            return;
        }
        size_t got = 0;
        if (conn.recv_some(buffer, got) != ErrorCode::kOk || got == 0) {
            return; // timeout or client went away
        }
        data.append(reinterpret_cast<const char*>(buffer.data()), got);
    }
    if (head_end > kMaxHeaderBytes) {
        send_response(conn, error_response(431, "invalid_argument", "headers too large", ""));
        return;
    }

    HttpRequest req;
    if (int status = parse_request_head(std::string_view(data).substr(0, head_end), req); status != 0) {
        send_response(conn, error_response(status, "invalid_argument", "malformed request", ""));
        return;
    }
    if (req.headers.contains("transfer-encoding")) {
        send_response(conn, error_response(411, "invalid_argument", "send a Content-Length body", ""));
        return;
    }
    size_t length = 0;
    if (const auto it = req.headers.find("content-length"); it != req.headers.end()) {
        const auto& text = it->second;
        auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), length);
        if (text.empty() || ec != std::errc{} || ptr != text.data() + text.size()) {
            send_response(conn, error_response(400, "invalid_argument", "bad Content-Length", ""));
            return;
        }
        if (length > kMaxBodyBytes) {
            send_response(conn, error_response(413, "invalid_argument", "body too large", ""));
            return;
        }
    }
    req.body = data.substr(head_end + 4);
    while (req.body.size() < length) {
        size_t got = 0;
        if (conn.recv_some(buffer, got) != ErrorCode::kOk || got == 0) {
            return;
        }
        req.body.append(reinterpret_cast<const char*>(buffer.data()), got);
    }
    req.body.resize(length);
    send_response(conn, router_.route_request(req));
}

} // namespace dibyt::api

#include "common/networking/tcp.hpp"
#include <cstring>
#include <iostream>
#include <memory>

#if defined(_MSC_VER)
    #pragma comment(lib, "ws2_32.lib")
#elif !defined(_WIN32)
    #include <fcntl.h>
    #include <netdb.h>
    #include <poll.h>
    #include <errno.h>
#endif

namespace dibyt::networking {

namespace {

bool set_blocking(socket_handle_t fd, bool blocking) noexcept {
#if defined(_WIN32)
    u_long non_blocking = blocking ? 0 : 1;
    return ioctlsocket(fd, static_cast<long>(FIONBIO), &non_blocking) == 0;
#else
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK)) == 0;
#endif
}

// A blocking connect() ignores socket timeouts and can take minutes when packets are
// dropped, so connect without blocking and wait for the result here.
bool connect_within(socket_handle_t fd, const addrinfo& address, std::chrono::milliseconds timeout) noexcept {
    if (!set_blocking(fd, false)) {
        return false;
    }
    if (connect(fd, address.ai_addr, static_cast<socklen_t>(address.ai_addrlen)) != 0) {
#if defined(_WIN32)
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            return false;
        }
        fd_set writable;
        fd_set failed;
        FD_ZERO(&writable);
        FD_ZERO(&failed);
        FD_SET(fd, &writable);
        FD_SET(fd, &failed);
        timeval wait{};
        wait.tv_sec = static_cast<long>(timeout.count() / 1000);
        wait.tv_usec = static_cast<long>((timeout.count() % 1000) * 1000);
        if (select(0, nullptr, &writable, &failed, &wait) <= 0 || !FD_ISSET(fd, &writable)) {
            return false;
        }
#else
        if (errno != EINPROGRESS) {
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        pollfd waiting{fd, POLLOUT, 0};
        int ready = -1;
        do {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            ready = poll(&waiting, 1, left.count() > 0 ? static_cast<int>(left.count()) : 0);
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0) {
            return false;
        }
#endif
        int error = 0;
        socklen_t length = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) != 0 || error != 0) {
            return false;
        }
    }
    return set_blocking(fd, true);
}

} // namespace

bool init_network_subsystem() noexcept {
#if defined(_WIN32)
    WSADATA wsa_data;
    return WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0;
#else
    return true;
#endif
}

void shutdown_network_subsystem() noexcept {
#if defined(_WIN32)
    WSACleanup();
#endif
}

void SocketHandle::close() noexcept {
    if (handle_ != kInvalidSocketHandle) {
#if defined(_WIN32)
        closesocket(handle_);
#else
        ::close(handle_);
#endif
        handle_ = kInvalidSocketHandle;
    }
}

TcpConnection::TcpConnection(SocketHandle socket, const SocketConfig& config)
    : socket_(std::move(socket)), config_(config) {
    if (socket_.is_valid()) {
        (void)configure_options(config_);
    }
}

core::ErrorCode TcpConnection::configure_options(const SocketConfig& config) noexcept {
    if (!socket_.is_valid()) {
        return core::ErrorCode::kInvalidArgument;
    }
    config_ = config;
    socket_handle_t fd = socket_.get();

    // TCP_NODELAY
    int nodelay = config.tcp_nodelay ? 1 : 0;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    // SO_KEEPALIVE
    int keepalive = config.keepalive ? 1 : 0;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&keepalive), sizeof(keepalive));

    // Timeouts
#if defined(_WIN32)
    DWORD timeout_ms = static_cast<DWORD>(config.timeout.count());
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#else
    struct timeval tv;
    tv.tv_sec = config.timeout.count() / 1000;
    tv.tv_usec = (config.timeout.count() % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#endif

    return core::ErrorCode::kOk;
}

core::ErrorCode TcpConnection::send_all(std::span<const uint8_t> data) noexcept {
    if (!socket_.is_valid()) {
        return core::ErrorCode::kNetworkError;
    }
    if (tls_) {
        return tls_send_all(*tls_, data);
    }
    size_t total_sent = 0;
    const size_t length = data.size();
    socket_handle_t fd = socket_.get();

    while (total_sent < length) {
#if defined(_WIN32)
        int sent = send(fd, reinterpret_cast<const char*>(data.data() + total_sent), 
                        static_cast<int>(length - total_sent), 0);
        if (sent == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAEINTR) continue;
            return core::ErrorCode::kNetworkError;
        }
#else
#if defined(MSG_NOSIGNAL)
        constexpr int kSendFlags = MSG_NOSIGNAL; // a closed peer must not raise SIGPIPE
#else
        constexpr int kSendFlags = 0;
#endif
        ssize_t sent = ::send(fd, data.data() + total_sent, length - total_sent, kSendFlags);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return core::ErrorCode::kNetworkError;
        }
#endif
        if (sent == 0) {
            return core::ErrorCode::kNetworkError;
        }
        total_sent += static_cast<size_t>(sent);
    }
    return core::ErrorCode::kOk;
}

core::ErrorCode TcpConnection::recv_exact(std::span<uint8_t> buffer) noexcept {
    if (!socket_.is_valid()) {
        return core::ErrorCode::kNetworkError;
    }
    if (tls_) {
        for (size_t done = 0; done < buffer.size();) {
            size_t got = 0;
            if (tls_recv_some(*tls_, buffer.subspan(done), got) != core::ErrorCode::kOk || got == 0) {
                return core::ErrorCode::kNetworkError; // error or EOF mid-stream
            }
            done += got;
        }
        return core::ErrorCode::kOk;
    }
    size_t total_read = 0;
    const size_t length = buffer.size();
    socket_handle_t fd = socket_.get();

    while (total_read < length) {
#if defined(_WIN32)
        int r = recv(fd, reinterpret_cast<char*>(buffer.data() + total_read), 
                     static_cast<int>(length - total_read), 0);
        if (r == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAEINTR) continue;
            return core::ErrorCode::kNetworkError;
        }
#else
        ssize_t r = ::recv(fd, buffer.data() + total_read, length - total_read, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return core::ErrorCode::kNetworkError;
        }
#endif
        if (r == 0) {
            // Unexpected EOF mid-stream
            return core::ErrorCode::kNetworkError;
        }
        total_read += static_cast<size_t>(r);
    }
    return core::ErrorCode::kOk;
}

core::ErrorCode TcpConnection::recv_some(std::span<uint8_t> buffer, size_t& out_read) noexcept {
    out_read = 0;
    if (!socket_.is_valid() || buffer.empty()) {
        return core::ErrorCode::kNetworkError;
    }
    if (tls_) {
        return tls_recv_some(*tls_, buffer, out_read);
    }
    socket_handle_t fd = socket_.get();
    while (true) {
#if defined(_WIN32)
        int r = recv(fd, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0);
        if (r == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEINTR) continue;
            return core::ErrorCode::kNetworkError;
        }
#else
        ssize_t r = ::recv(fd, buffer.data(), buffer.size(), 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return core::ErrorCode::kNetworkError;
        }
#endif
        out_read = static_cast<size_t>(r);
        return core::ErrorCode::kOk;
    }
}

core::ErrorCode TcpConnection::send_frame(const protocol::Frame& frame) {
    std::vector<uint8_t> wire;
    protocol::encode_frame(frame, wire);
    return send_all(wire);
}

core::ErrorCode TcpConnection::recv_frame(protocol::Frame& out_frame, uint32_t max_payload) {
    // 1. Read fixed 24-byte header
    uint8_t header_bytes[protocol::kHeaderSizeBytes];
    auto err = recv_exact(header_bytes);
    if (err != core::ErrorCode::kOk) {
        return err;
    }

    // 2. Decode and validate header
    std::span<const uint8_t, protocol::kHeaderSizeBytes> hdr_span(header_bytes, protocol::kHeaderSizeBytes);
    err = protocol::decode_header(hdr_span, out_frame.header);
    if (err != core::ErrorCode::kOk) {
        return err;
    }

    // 3. Read payload according to bounded payload length
    uint32_t payload_len = out_frame.header.payload_length;
    if (payload_len > max_payload) {
        return core::ErrorCode::kProtocolViolation;
    }
    out_frame.payload.resize(payload_len);
    if (payload_len > 0) {
        err = recv_exact(out_frame.payload);
        if (err != core::ErrorCode::kOk) {
            return err;
        }

        // Verify CRC32
        uint32_t calculated_crc = protocol::compute_crc32(out_frame.payload);
        if (calculated_crc != out_frame.header.crc32) {
            return core::ErrorCode::kIntegrityMismatch;
        }
    }

    return core::ErrorCode::kOk;
}

core::ErrorCode TcpConnection::connect_to(
    std::string_view host, 
    uint16_t port, 
    std::chrono::milliseconds timeout, 
    TcpConnection& out_conn
) {
    init_network_subsystem();

    // getaddrinfo accepts IP literals and host names (IPv4 and IPv6). Try each address in turn.
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* found = nullptr;
    const std::string host_str(host);
    const std::string port_str = std::to_string(port);
    if (host_str.empty() || getaddrinfo(host_str.c_str(), port_str.c_str(), &hints, &found) != 0) {
        return host_str.empty() ? core::ErrorCode::kInvalidArgument : core::ErrorCode::kNetworkError;
    }
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> addresses(found, freeaddrinfo);

    SocketHandle sock;
    for (const addrinfo* ai = found; ai != nullptr; ai = ai->ai_next) {
        SocketHandle candidate(socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol));
        if (candidate.is_valid() && connect_within(candidate.get(), *ai, timeout)) {
            sock = std::move(candidate);
            break;
        }
    }
    if (!sock.is_valid()) {
        return core::ErrorCode::kNetworkError;
    }

    SocketConfig config;
    config.timeout = timeout;
    out_conn = TcpConnection(std::move(sock), config);
    return core::ErrorCode::kOk;
}

void shutdown_socket(socket_handle_t handle) noexcept {
    if (handle == kInvalidSocketHandle) {
        return;
    }
#if defined(_WIN32)
    ::shutdown(handle, SD_BOTH);
#else
    ::shutdown(handle, SHUT_RDWR);
#endif
}

TcpServer::TcpServer() {
    init_network_subsystem();
}

TcpServer::~TcpServer() {
    stop();
}

core::ErrorCode TcpServer::start(std::string_view bind_ip, uint16_t port, uint32_t max_concurrency) {
    stop();
    max_concurrency_ = max_concurrency;

    socket_handle_t fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == kInvalidSocketHandle) {
        return core::ErrorCode::kNetworkError;
    }

    listen_socket_ = SocketHandle(fd);

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    std::string ip_str(bind_ip);
    if (inet_pton(AF_INET, ip_str.c_str(), &addr.sin_addr) <= 0) {
        return core::ErrorCode::kInvalidArgument;
    }

    if (bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        return core::ErrorCode::kNetworkError;
    }

    // Listen with bounded backlog
    int backlog = static_cast<int>(max_concurrency_);
    if (listen(fd, backlog) != 0) {
        return core::ErrorCode::kNetworkError;
    }

    // Resolve bound port (especially if port 0 was passed)
    socklen_t len = sizeof(addr);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
        bound_port_ = ntohs(addr.sin_port);
    } else {
        bound_port_ = port;
    }

    is_running_ = true;
    return core::ErrorCode::kOk;
}

core::ErrorCode TcpServer::accept_connection(std::chrono::milliseconds timeout, TcpConnection& out_conn) {
    if (!is_running_ || !listen_socket_.is_valid()) {
        return core::ErrorCode::kNetworkError;
    }

    socket_handle_t lfd = listen_socket_.get();

    // Select/poll for timeout
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(lfd, &read_fds);

    timeval tv{};
    tv.tv_sec = static_cast<long>(timeout.count() / 1000);
    tv.tv_usec = static_cast<long>((timeout.count() % 1000) * 1000);

    int sel = select(static_cast<int>(lfd + 1), &read_fds, nullptr, nullptr, &tv);
    if (sel <= 0) {
        return core::ErrorCode::kNetworkError; // Timeout or error
    }

    sockaddr_in client_addr{};
    socklen_t addr_len = sizeof(client_addr);
    socket_handle_t client_fd = accept(lfd, reinterpret_cast<sockaddr*>(&client_addr), &addr_len);
    if (client_fd == kInvalidSocketHandle) {
        return core::ErrorCode::kNetworkError;
    }

    SocketHandle client_sock(client_fd);
    out_conn = TcpConnection(std::move(client_sock));
    return core::ErrorCode::kOk;
}

void TcpServer::stop() noexcept {
    is_running_ = false;
    listen_socket_.close();
}

} // namespace dibyt::networking

#include "common/networking/tls.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>

#include "common/home.hpp"
#include "common/networking/tcp.hpp"

#if defined(DIBYT_WITH_TLS)
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

namespace dibyt::networking {

using core::ErrorCode;

bool parse_fingerprint(std::string_view text, std::string& out) {
    if (text.substr(0, 7) == "sha256:" || text.substr(0, 7) == "SHA256:") {
        text.remove_prefix(7);
    }
    out.clear();
    for (char c : text) {
        if (c == ':') {
            continue;
        }
        if (c >= 'A' && c <= 'F') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
        out.push_back(c);
    }
    return out.size() == 64;
}

#if defined(DIBYT_WITH_TLS)

namespace {

struct PkeyFree {
    void operator()(EVP_PKEY* key) const noexcept { EVP_PKEY_free(key); }
};
struct X509Free {
    void operator()(X509* cert) const noexcept { X509_free(cert); }
};
struct BioFree {
    void operator()(BIO* bio) const noexcept { BIO_free(bio); }
};
using Pkey = std::unique_ptr<EVP_PKEY, PkeyFree>;
using Cert = std::unique_ptr<X509, X509Free>;
using Bio = std::unique_ptr<BIO, BioFree>;

SSL_CTX* as_ctx(void* ctx) { return static_cast<SSL_CTX*>(ctx); }

std::string cert_fingerprint(X509* cert) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (X509_digest(cert, EVP_sha256(), digest, &length) != 1) {
        return {};
    }
    constexpr std::string_view kHex = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < length; ++i) {
        out.push_back(kHex[digest[i] >> 4]);
        out.push_back(kHex[digest[i] & 0xF]);
    }
    return out;
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return in ? text.str() : std::string();
}

std::string to_pem(const std::function<int(BIO*)>& write) {
    Bio bio(BIO_new(BIO_s_mem()));
    if (!bio || write(bio.get()) != 1) {
        return {};
    }
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio.get(), &data);
    return size > 0 ? std::string(data, static_cast<size_t>(size)) : std::string();
}

// A P-256 key and a self-signed certificate valid for 20 years. Receivers trust the
// pinned fingerprint, not the names or dates, so the fields are kept simple.
ErrorCode create_identity(const std::filesystem::path& key_file, const std::filesystem::path& cert_file,
                          std::string& error) {
    Pkey key(EVP_EC_gen("P-256"));
    Cert cert(X509_new());
    if (!key || !cert) {
        error = "cannot create a TLS key";
        return ErrorCode::kInternalError;
    }
    unsigned char serial[16];
    if (RAND_bytes(serial, sizeof(serial)) != 1) {
        error = "no secure random source";
        return ErrorCode::kInternalError;
    }
    serial[0] &= 0x7F; // keep the serial number positive
    std::unique_ptr<BIGNUM, decltype(&BN_free)> number(BN_bin2bn(serial, sizeof(serial), nullptr), BN_free);
    X509_NAME* name = X509_get_subject_name(cert.get());
    const bool built =
        number && X509_set_version(cert.get(), 2) == 1 &&
        BN_to_ASN1_INTEGER(number.get(), X509_get_serialNumber(cert.get())) != nullptr &&
        X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600) != nullptr &&
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), 20L * 365 * 24 * 3600) != nullptr &&
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("dibyt-agent"), -1, -1, 0) == 1 &&
        X509_set_issuer_name(cert.get(), name) == 1 && X509_set_pubkey(cert.get(), key.get()) == 1 &&
        X509_sign(cert.get(), key.get(), EVP_sha256()) > 0;
    const std::string key_pem = built ? to_pem([&](BIO* bio) {
        return PEM_write_bio_PrivateKey(bio, key.get(), nullptr, nullptr, 0, nullptr, nullptr);
    }) : std::string();
    const std::string cert_pem = built ? to_pem([&](BIO* bio) { return PEM_write_bio_X509(bio, cert.get()); })
                                       : std::string();
    if (key_pem.empty() || cert_pem.empty()) {
        error = "cannot create a TLS certificate";
        return ErrorCode::kInternalError;
    }
    // Certificate first: a key without a certificate is created again next time.
    std::ofstream out(cert_file, std::ios::binary | std::ios::trunc);
    out << cert_pem;
    out.close();
    if (!out || home::write_secret(key_file, key_pem) != ErrorCode::kOk) {
        error = "cannot write the TLS key or certificate in " + key_file.parent_path().string();
        return ErrorCode::kStorageError;
    }
    return ErrorCode::kOk;
}

} // namespace

bool data_plane_tls_supported() noexcept {
    return true;
}

TlsContext::~TlsContext() {
    SSL_CTX_free(as_ctx(ctx_));
}

ErrorCode TlsContext::load_or_create_server(const std::filesystem::path& dir, std::shared_ptr<TlsContext>& out,
                                            std::string& error) {
    const auto key_file = dir / "server.key";
    const auto cert_file = dir / "server.crt";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!std::filesystem::exists(key_file, ec) || !std::filesystem::exists(cert_file, ec)) {
        if (auto err = create_identity(key_file, cert_file, error); err != ErrorCode::kOk) {
            return err;
        }
    }

    const std::string key_pem = read_file(key_file);
    const std::string cert_pem = read_file(cert_file);
    Bio key_bio(BIO_new_mem_buf(key_pem.data(), static_cast<int>(key_pem.size())));
    Bio cert_bio(BIO_new_mem_buf(cert_pem.data(), static_cast<int>(cert_pem.size())));
    Pkey key(key_bio ? PEM_read_bio_PrivateKey(key_bio.get(), nullptr, nullptr, nullptr) : nullptr);
    Cert cert(cert_bio ? PEM_read_bio_X509(cert_bio.get(), nullptr, nullptr, nullptr) : nullptr);

    std::shared_ptr<TlsContext> context(new TlsContext());
    context->ctx_ = SSL_CTX_new(TLS_server_method());
    SSL_CTX* ctx = as_ctx(context->ctx_);
    const bool ready = key && cert && ctx && SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) == 1 &&
                       SSL_CTX_use_certificate(ctx, cert.get()) == 1 &&
                       SSL_CTX_use_PrivateKey(ctx, key.get()) == 1 && SSL_CTX_check_private_key(ctx) == 1;
    ERR_clear_error();
    if (!ready) {
        error = "cannot load the TLS key and certificate from " + dir.string() +
                " (delete both files to create new ones)";
        return ErrorCode::kInvalidArgument;
    }
    // Sessions are short and few; no resumption keeps the server stateless.
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_num_tickets(ctx, 0);
    context->fingerprint_ = cert_fingerprint(cert.get());
    out = std::move(context);
    return ErrorCode::kOk;
}

std::shared_ptr<TlsContext> TlsContext::client() {
    std::shared_ptr<TlsContext> context(new TlsContext());
    context->ctx_ = SSL_CTX_new(TLS_client_method());
    SSL_CTX* ctx = as_ctx(context->ctx_);
    if (!ctx || SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1) {
        return nullptr;
    }
    // No CA check: the caller compares the certificate fingerprint with its pin.
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    return context;
}

struct TlsStream {
    SSL* ssl{nullptr};
};

void TlsStreamDeleter::operator()(TlsStream* stream) const noexcept {
    if (stream != nullptr) {
        SSL_free(stream->ssl);
        delete stream;
    }
}

namespace {

#if defined(_WIN32)
bool attach_socket(SSL* ssl, socket_handle_t fd) {
    return SSL_set_fd(ssl, static_cast<int>(fd)) == 1;
}
#else
// OpenSSL's own socket BIO uses write(), which raises SIGPIPE when the peer has gone.
// This one sends with MSG_NOSIGNAL (like TcpConnection), so a closed peer is an error.
int bio_write(BIO* bio, const char* data, int length) {
    const auto fd = static_cast<int>(reinterpret_cast<intptr_t>(BIO_get_data(bio)));
    ssize_t sent;
    do {
        sent = ::send(fd, data, static_cast<size_t>(length), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    return sent < 0 ? -1 : static_cast<int>(sent);
}

int bio_read(BIO* bio, char* data, int length) {
    const auto fd = static_cast<int>(reinterpret_cast<intptr_t>(BIO_get_data(bio)));
    ssize_t got;
    do {
        got = ::recv(fd, data, static_cast<size_t>(length), 0);
    } while (got < 0 && errno == EINTR);
    return got < 0 ? -1 : static_cast<int>(got); // timeouts and errors end the session
}

long bio_ctrl(BIO*, int command, long, void*) {
    return command == BIO_CTRL_FLUSH ? 1 : 0;
}

int bio_create(BIO* bio) {
    BIO_set_init(bio, 1);
    return 1;
}

BIO_METHOD* socket_method() {
    static BIO_METHOD* method = [] {
        BIO_METHOD* m = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "dibyt socket");
        if (m != nullptr) {
            BIO_meth_set_write(m, bio_write);
            BIO_meth_set_read(m, bio_read);
            BIO_meth_set_ctrl(m, bio_ctrl);
            BIO_meth_set_create(m, bio_create);
        }
        return m;
    }();
    return method;
}

bool attach_socket(SSL* ssl, socket_handle_t fd) {
    BIO* bio = socket_method() != nullptr ? BIO_new(socket_method()) : nullptr;
    if (bio == nullptr) {
        return false;
    }
    BIO_set_data(bio, reinterpret_cast<void*>(static_cast<intptr_t>(fd)));
    SSL_set_bio(ssl, bio, bio); // the SSL object owns the BIO now
    return true;
}
#endif

std::unique_ptr<TlsStream, TlsStreamDeleter> new_stream(const TlsContext& context, socket_handle_t fd) {
    std::unique_ptr<TlsStream, TlsStreamDeleter> stream(new TlsStream());
    stream->ssl = SSL_new(as_ctx(context.native()));
    if (stream->ssl == nullptr || !attach_socket(stream->ssl, fd)) {
        return nullptr;
    }
    return stream;
}

} // namespace

ErrorCode TcpConnection::start_tls_server(const TlsContext& context) {
    auto stream = socket_.is_valid() ? new_stream(context, socket_.get()) : nullptr;
    const bool ok = stream && SSL_accept(stream->ssl) == 1;
    ERR_clear_error();
    if (!ok) {
        return ErrorCode::kSecurityViolation;
    }
    tls_ = std::move(stream);
    return ErrorCode::kOk;
}

ErrorCode TcpConnection::start_tls_client(const TlsContext& context, std::string& out_fingerprint) {
    out_fingerprint.clear();
    auto stream = socket_.is_valid() ? new_stream(context, socket_.get()) : nullptr;
    const bool ok = stream && SSL_connect(stream->ssl) == 1;
    ERR_clear_error();
    if (!ok) {
        return ErrorCode::kSecurityViolation;
    }
    Cert peer(SSL_get1_peer_certificate(stream->ssl));
    if (!peer) {
        return ErrorCode::kSecurityViolation;
    }
    out_fingerprint = cert_fingerprint(peer.get());
    tls_ = std::move(stream);
    return ErrorCode::kOk;
}

ErrorCode tls_send_all(TlsStream& stream, std::span<const uint8_t> data) noexcept {
    size_t written = 0;
    const bool ok = data.empty() || (SSL_write_ex(stream.ssl, data.data(), data.size(), &written) == 1 &&
                                     written == data.size());
    ERR_clear_error();
    return ok ? ErrorCode::kOk : ErrorCode::kNetworkError;
}

ErrorCode tls_recv_some(TlsStream& stream, std::span<uint8_t> buffer, size_t& out_read) noexcept {
    out_read = 0;
    if (SSL_read_ex(stream.ssl, buffer.data(), buffer.size(), &out_read) == 1) {
        return ErrorCode::kOk;
    }
    const int reason = SSL_get_error(stream.ssl, 0);
    ERR_clear_error();
    return reason == SSL_ERROR_ZERO_RETURN ? ErrorCode::kOk : ErrorCode::kNetworkError;
}

#else // no OpenSSL: no data-plane TLS

bool data_plane_tls_supported() noexcept {
    return false;
}

TlsContext::~TlsContext() = default;

ErrorCode TlsContext::load_or_create_server(const std::filesystem::path&, std::shared_ptr<TlsContext>&,
                                            std::string& error) {
    error = "this build has no TLS support (OpenSSL was not found at build time)";
    return ErrorCode::kInvalidArgument;
}

std::shared_ptr<TlsContext> TlsContext::client() {
    return nullptr;
}

struct TlsStream {};

void TlsStreamDeleter::operator()(TlsStream* stream) const noexcept {
    delete stream;
}

ErrorCode TcpConnection::start_tls_server(const TlsContext&) {
    return ErrorCode::kInvalidArgument;
}

ErrorCode TcpConnection::start_tls_client(const TlsContext&, std::string& out_fingerprint) {
    out_fingerprint.clear();
    return ErrorCode::kInvalidArgument;
}

ErrorCode tls_send_all(TlsStream&, std::span<const uint8_t>) noexcept {
    return ErrorCode::kNetworkError;
}

ErrorCode tls_recv_some(TlsStream&, std::span<uint8_t>, size_t& out_read) noexcept {
    out_read = 0;
    return ErrorCode::kNetworkError;
}

#endif

} // namespace dibyt::networking

#include "storagefabric/core/net.h"

#include <cstring>
#include <algorithm>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

using sock_t = SOCKET;
constexpr sock_t kInvalidSocket = INVALID_SOCKET;
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
using sock_t = int;
constexpr sock_t kInvalidSocket = -1;
#endif

namespace storagefabric {

namespace netdetail {
#ifdef _WIN32
bool ensure_net_initialized() {
    static bool init = [] {
        WSADATA wsa;
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    return init;
}
#else
bool ensure_net_initialized() { return true; }
#endif
}  // namespace netdetail

namespace {
Status last_socket_error(std::string_view op) {
#ifdef _WIN32
    const int err = WSAGetLastError();
    return Status(StatusCode::IoError, std::string(op) + " failed, winsock error=" + std::to_string(err));
#else
    return Status(StatusCode::IoError, std::string(op) + " failed: " + std::strerror(errno));
#endif
}

void close_socket(sock_t s) {
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}

// The error of the failed call, taken before closing the socket replaces it.
Status fail_and_close(sock_t s, std::string_view op) {
    const Status why = last_socket_error(op);
    close_socket(s);
    return why;
}

// Resolves an IPv4 host. A name that means nothing is an error: the zero
// address would connect to this machine, or listen on every interface.
bool resolve(const std::string& host, in_addr& out) {
    if (inet_pton(AF_INET, host.c_str(), &out) == 1) return true;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (host.empty() || getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || res == nullptr) return false;
    std::memcpy(&out, &reinterpret_cast<const sockaddr_in*>(res->ai_addr)->sin_addr, sizeof(out));
    freeaddrinfo(res);
    return true;
}
}  // namespace

// ---------------------------------------------------------------------------
// TcpChannel
// ---------------------------------------------------------------------------
TcpChannel::~TcpChannel() { close(); }

TcpChannel::TcpChannel(TcpChannel&& o) noexcept { *this = std::move(o); }

TcpChannel& TcpChannel::operator=(TcpChannel&& o) noexcept {
    if (this != &o) {
        close();
#ifdef _WIN32
        fd_ = o.fd_;
        o.fd_ = 0;
#else
        fd_ = o.fd_;
        o.fd_ = -1;
#endif
        open_ = o.open_;
        o.open_ = false;
    }
    return *this;
}

Status TcpChannel::connect(const std::string& host, std::uint16_t port) {
    if (!netdetail::ensure_net_initialized()) {
        return Status(StatusCode::KernelError, "Winsock init failed");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (!resolve(host, addr.sin_addr)) return Status(StatusCode::InvalidArgument, "cannot resolve host '" + host + "'");
    const sock_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidSocket) return last_socket_error("socket");
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return fail_and_close(s, "connect");
    close();
#ifdef _WIN32
    fd_ = static_cast<std::uintptr_t>(s);
#else
    fd_ = s;
#endif
    open_ = true;
    return Status::ok_status();
}

Status TcpChannel::send(ByteSpan data) {
#ifdef _WIN32
    if (!open_) return Status(StatusCode::InvalidState, "socket not connected");
    std::size_t sent = 0;
    while (sent < data.size()) {
        int n = ::send(static_cast<SOCKET>(fd_), reinterpret_cast<const char*>(data.data() + sent),
                       static_cast<int>(data.size() - sent), 0);
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) continue;
            return last_socket_error("send");
        }
        sent += static_cast<std::size_t>(n);
    }
    return Status::ok_status();
#else
    if (!open_) return Status(StatusCode::InvalidState, "socket not connected");
    std::size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return last_socket_error("send");
        }
        sent += static_cast<std::size_t>(n);
    }
    return Status::ok_status();
#endif
}

Result<Bytes> TcpChannel::recv_exact(std::size_t n) {
    if (!open_) return Result<Bytes>::failure(StatusCode::InvalidState, "socket not connected");
    Bytes out;
    out.resize(n);
    std::size_t got = 0;
#ifdef _WIN32
    while (got < n) {
        int r = ::recv(static_cast<SOCKET>(fd_), reinterpret_cast<char*>(out.data() + got),
                       static_cast<int>(n - got), 0);
        if (r == 0) return Result<Bytes>::failure(StatusCode::Truncated, "peer closed");
        if (r == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) continue;
            return Result<Bytes>::failure(StatusCode::IoError, "recv failed");
        }
        got += static_cast<std::size_t>(r);
    }
#else
    while (got < n) {
        ssize_t r = ::recv(fd_, out.data() + got, n - got, 0);
        if (r == 0) return Result<Bytes>::failure(StatusCode::Truncated, "peer closed");
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return Result<Bytes>::failure(StatusCode::IoError, "recv failed");
        }
        got += static_cast<std::size_t>(r);
    }
#endif
    return out;
}

Status TcpChannel::send_frame(const Frame& f) {
    Bytes raw = encode_frame(f.kind, ByteSpan(f.payload.data(), f.payload.size()));
    if (raw.empty()) return Status(StatusCode::Overflow, "frame too large");
    return send(ByteSpan(raw.data(), raw.size()));
}

Result<Frame> TcpChannel::recv_frame() {
    // Read the fixed 16-byte header, then the payload length it declares, then
    // decode the FULL frame (header+payload) so magic/version/CRC are validated.
    Bytes header;
    {
        auto r = recv_exact(kFrameHeaderSize);
        if (r.failed()) return Result<Frame>::failure(r.error_code(), r.error_message());
        header = std::move(r.value());
    }
    // Parse the declared payload length from header bytes [8..12) little-endian.
    std::uint32_t len = 0;
    for (int i = 0; i < 4; ++i) len |= static_cast<std::uint32_t>(header[8 + i]) << (8 * i);
    if (len > kMaxFramePayload) return Result<Frame>::failure(StatusCode::Overflow, "oversized payload");
    Bytes full;
    full.reserve(kFrameHeaderSize + static_cast<std::size_t>(len));
    full.insert(full.end(), header.begin(), header.end());
    if (len > 0) {
        auto payload = recv_exact(len);
        if (payload.failed()) return Result<Frame>::failure(payload.error_code(), payload.error_message());
        full.insert(full.end(), payload.value().begin(), payload.value().end());
    }
    std::size_t consumed = 0;
    auto df = decode_frame(ByteSpan(full.data(), full.size()), consumed);
    if (df.failed()) return Result<Frame>::failure(df.error_code(), df.error_message());
    return df.value();
}

void TcpChannel::close() noexcept {
#ifdef _WIN32
    if (fd_ != 0) {
        SOCKET s = static_cast<SOCKET>(fd_);
        shutdown(s, SD_BOTH);
        closesocket(s);
        fd_ = 0;
        open_ = false;
    }
#else
    if (fd_ >= 0) {
        shutdown(fd_, SHUT_RDWR);
        ::close(fd_);
        fd_ = -1;
        open_ = false;
    }
#endif
}

// ---------------------------------------------------------------------------
// TcpListener
// ---------------------------------------------------------------------------
TcpListener::~TcpListener() { close(); }

TcpListener::TcpListener(TcpListener&& o) noexcept { *this = std::move(o); }

TcpListener& TcpListener::operator=(TcpListener&& o) noexcept {
    if (this != &o) {
        close();
#ifdef _WIN32
        fd_ = o.fd_; o.fd_ = 0;
#else
        fd_ = o.fd_; o.fd_ = -1;
#endif
        port_ = o.port_;
    }
    return *this;
}

Status TcpListener::listen(const std::string& host, std::uint16_t port) {
    if (!netdetail::ensure_net_initialized()) {
        return Status(StatusCode::KernelError, "Winsock init failed");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (!resolve(host, addr.sin_addr)) return Status(StatusCode::InvalidArgument, "cannot resolve host '" + host + "'");
    const sock_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidSocket) return last_socket_error("socket");
    const int on = 1;
#ifdef _WIN32
    // Without this another process could take over the port with SO_REUSEADDR.
    const int option = SO_EXCLUSIVEADDRUSE;
#else
    const int option = SO_REUSEADDR;
#endif
    if (setsockopt(s, SOL_SOCKET, option, reinterpret_cast<const char*>(&on), sizeof(on)) != 0) return fail_and_close(s, "setsockopt");
    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return fail_and_close(s, "bind");
    if (::listen(s, SOMAXCONN) != 0) return fail_and_close(s, "listen");
    // Port 0 lets the system choose; port() then names the chosen one.
    socklen_t len = sizeof(addr);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return fail_and_close(s, "getsockname");
    close();
#ifdef _WIN32
    fd_ = static_cast<std::uintptr_t>(s);
#else
    fd_ = s;
#endif
    port_ = ntohs(addr.sin_port);
    return Status::ok_status();
}

Result<TcpChannel> TcpListener::accept() {
#ifdef _WIN32
    sockaddr_in client{};
    int len = sizeof(client);
    SOCKET s = ::accept(static_cast<SOCKET>(fd_), reinterpret_cast<sockaddr*>(&client), &len);
    if (s == INVALID_SOCKET) return Result<TcpChannel>::failure(StatusCode::IoError, "accept failed");
    TcpChannel ch;
    ch.fd_ = static_cast<std::uintptr_t>(s);
    ch.open_ = true;
    return ch;
#else
    sockaddr_in client{};
    socklen_t len = sizeof(client);
    int s = ::accept(fd_, reinterpret_cast<sockaddr*>(&client), &len);
    if (s < 0) return Result<TcpChannel>::failure(StatusCode::IoError, "accept failed");
    TcpChannel ch;
    ch.fd_ = s;
    ch.open_ = true;
    return ch;
#endif
}

void TcpListener::close() noexcept {
#ifdef _WIN32
    if (fd_ != 0) {
        closesocket(static_cast<SOCKET>(fd_));
        fd_ = 0;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

}  // namespace storagefabric

// A socket on 127.0.0.1 that never waits, for the other end of the machine's connections.
#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cstddef>
#include <cstdint>
#include <utility>

class HostSocket {
public:
#ifdef _WIN32
    using Handle = SOCKET;
    using Size = int;
    static constexpr Handle kNone = INVALID_SOCKET;
#else
    using Handle = int;
    using Size = socklen_t;
    static constexpr Handle kNone = -1;
#endif
    static constexpr int kNothingYet = -1, kError = -2;  // in place of a number of bytes

    HostSocket() = default;
    // `type` is SOCK_STREAM, which listens at once, or SOCK_DGRAM. The host chooses the port.
    explicit HostSocket(int type)
    {
#ifdef _WIN32
        static const int started = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d); }();
        (void)started;
#endif
        adopt(::socket(AF_INET, type, 0));
        sockaddr_in a = local(0);
        bind(handle_, reinterpret_cast<sockaddr *>(&a), sizeof a);
        if (type == SOCK_STREAM)
            listen(handle_, 16);
    }
    HostSocket(HostSocket &&other) noexcept : handle_(std::exchange(other.handle_, kNone)) {}
    HostSocket &operator=(HostSocket &&other) noexcept
    {
        std::swap(handle_, other.handle_);
        return *this;
    }
    ~HostSocket() { close(); }

    bool isOpen() const { return handle_ != kNone; }
    void close()
    {
        if (!isOpen())
            return;
#ifdef _WIN32
        closesocket(handle_);
#else
        ::close(handle_);
#endif
        handle_ = kNone;
    }
    void abort()  // the other end gets an error
    {
        linger now{};
        now.l_onoff = 1;
        setsockopt(handle_, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char *>(&now), sizeof now);
        close();
    }
    int port() const
    {
        sockaddr_in a{};
        Size size = sizeof a;
        getsockname(handle_, reinterpret_cast<sockaddr *>(&a), &size);
        return ntohs(a.sin_port);
    }
    HostSocket accept()
    {
        HostSocket s;
        s.adopt(::accept(handle_, nullptr, nullptr));
        return s;
    }
    int send(const uint8_t *data, size_t size)
    {
        return result(::send(handle_, reinterpret_cast<const char *>(data), Size(size), 0));
    }
    int receive(uint8_t *data, size_t size)  // 0 at the end
    {
        return result(::recv(handle_, reinterpret_cast<char *>(data), Size(size), 0));
    }
    void finishSending() { ::shutdown(handle_, 1); }
    void sendTo(const uint8_t *data, size_t size, int port)
    {
        const sockaddr_in a = local(port);
        ::sendto(handle_, reinterpret_cast<const char *>(data), Size(size), 0, reinterpret_cast<const sockaddr *>(&a),
                 sizeof a);
    }
    int receiveFrom(uint8_t *data, size_t size, int &port)
    {
        sockaddr_in a{};
        Size length = sizeof a;
        const int n = result(::recvfrom(handle_, reinterpret_cast<char *>(data), Size(size), 0,
                                        reinterpret_cast<sockaddr *>(&a), &length));
        port = ntohs(a.sin_port);
        return n;
    }

private:
    static sockaddr_in local(int port)
    {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(uint16_t(port));
        return a;
    }
    void adopt(Handle handle)
    {
        handle_ = handle;
        if (!isOpen())
            return;
#ifdef _WIN32
        u_long on = 1;
        ioctlsocket(handle_, long(FIONBIO), &on);
#else
        fcntl(handle_, F_SETFL, fcntl(handle_, F_GETFL, 0) | O_NONBLOCK);
#endif
    }
    static int result(long long n)
    {
        if (n >= 0)
            return int(n);
#ifdef _WIN32
        return WSAGetLastError() == WSAEWOULDBLOCK ? kNothingYet : kError;
#else
        return errno == EAGAIN || errno == EWOULDBLOCK ? kNothingYet : kError;
#endif
    }

    Handle handle_ = kNone;
};

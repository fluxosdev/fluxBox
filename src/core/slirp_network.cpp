#include "slirp_network.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#define FD_SETSIZE 1024  // sockets that select() can take; 64 without this
#include <winsock2.h>
#else
#include <poll.h>
#endif

#include <libslirp.h>

#include <vector>

namespace fb {

namespace {
// TCP limits itself to the window of the machine. The rest gets lost when nobody takes it.
constexpr size_t kMaxQueued = 256;

in_addr ipv4(uint32_t address)
{
    in_addr a{};
    a.s_addr = htonl(address);
    return a;
}

// The sockets that libslirp waits for, and what has happened to them.
struct Sockets {
#ifdef _WIN32
    // Not WSAPoll(), which does not report a refused connection in older versions of Windows 10.
    struct Entry {
        SOCKET socket;
        int events;
    };
    std::vector<Entry> entries;
    fd_set readable, writable, special;

    int add(slirp_os_socket s, int events)
    {
        if (entries.size() >= FD_SETSIZE)
            return -1;
        entries.push_back({s, events});
        return int(entries.size()) - 1;
    }
    bool look()
    {
        FD_ZERO(&readable);
        FD_ZERO(&writable);
        FD_ZERO(&special);
        for (const Entry &e : entries) {
            if (e.events & SLIRP_POLL_IN)
                FD_SET(e.socket, &readable);
            if (e.events & SLIRP_POLL_OUT)
                FD_SET(e.socket, &writable);
            if ((e.events & SLIRP_POLL_PRI) || !(e.events & SLIRP_POLL_IN))
                FD_SET(e.socket, &special);
        }
        const timeval now{};
        return entries.empty() || select(0, &readable, &writable, &special, &now) >= 0;
    }
    int result(int index)
    {
        const Entry &e = entries[size_t(index)];
        int r = 0;
        if (FD_ISSET(e.socket, &readable))
            r |= SLIRP_POLL_IN;
        if (FD_ISSET(e.socket, &writable))
            r |= SLIRP_POLL_OUT;
        if (FD_ISSET(e.socket, &special))  // urgent data, or else a connection that has failed
            r |= e.events & SLIRP_POLL_PRI ? SLIRP_POLL_PRI : SLIRP_POLL_OUT | SLIRP_POLL_ERR;
        return r;
    }
#else
    static constexpr int kPairs[][2] = {{SLIRP_POLL_IN, POLLIN}, {SLIRP_POLL_OUT, POLLOUT}, {SLIRP_POLL_PRI, POLLPRI},
                                        {SLIRP_POLL_ERR, POLLERR}, {SLIRP_POLL_HUP, POLLHUP}};
    std::vector<pollfd> entries;

    int add(slirp_os_socket s, int events)
    {
        pollfd p{s, 0, 0};
        for (const auto &[ours, theirs] : kPairs)
            if (events & ours)
                p.events = short(p.events | theirs);
        entries.push_back(p);
        return int(entries.size()) - 1;
    }
    bool look() { return entries.empty() || ::poll(entries.data(), nfds_t(entries.size()), 0) >= 0; }
    int result(int index)
    {
        int r = 0;
        for (const auto &[ours, theirs] : kPairs)
            if (entries[size_t(index)].revents & theirs)
                r |= ours;
        return r;
    }
#endif
};
} // namespace

struct SlirpNetwork::Callbacks {
    static slirp_ssize_t sendPacket(const void *data, size_t size, void *self)
    {
        auto &frames = static_cast<SlirpNetwork *>(self)->frames_;
        const auto *bytes = static_cast<const uint8_t *>(data);
        if (frames.size() < kMaxQueued)
            frames.emplace_back(bytes, bytes + size);
        return slirp_ssize_t(size);
    }
    static int64_t clock(void *self)
    {
        // A clock is 22/105 us. The time does not start at 0, which libslirp takes for "never".
        return 1'000'000'000 + static_cast<SlirpNetwork *>(self)->clocks_ * 22'000 / 105;
    }

    static SlirpCb table()
    {
        SlirpCb c{};
        c.send_packet = sendPacket;
        c.guest_error = [](const char *, void *) {};
        c.clock_get_ns = clock;
        // Timers are for IPv6 only, which is off.
        c.timer_new = [](SlirpTimerCb, void *, void *) -> void * { return nullptr; };
        c.timer_free = [](void *, void *) {};
        c.timer_mod = [](void *, int64_t, void *) {};
        c.notify = [](void *) {};
        c.register_poll_socket = [](slirp_os_socket, void *) {};
        c.unregister_poll_socket = [](slirp_os_socket, void *) {};
        return c;
    }
};

SlirpNetwork::SlirpNetwork() { start(); }
SlirpNetwork::~SlirpNetwork() { stop(); }

void SlirpNetwork::start()
{
    static const SlirpCb callbacks = Callbacks::table();
    constexpr uint32_t kNetwork = 0x0A000200;  // 10.0.2.0
    SlirpConfig c{};
    c.version = 6;  // the first with register_poll_socket()
    c.in_enabled = true;
    c.vnetwork = ipv4(kNetwork);
    c.vnetmask = ipv4(0xFFFFFF00);
    c.vhost = ipv4(kNetwork + 2);
    c.vnameserver = ipv4(kNetwork + 3);
    c.vdhcp_start = ipv4(kNetwork + 15);
    slirp_ = slirp_new(&c, &callbacks, this);
}

void SlirpNetwork::stop()
{
    if (slirp_)
        slirp_cleanup(slirp_);
    slirp_ = nullptr;
    frames_.clear();
}

void SlirpNetwork::reset()
{
    stop();
    start();
}

void SlirpNetwork::send(std::span<const uint8_t> frame)
{
    if (slirp_)
        slirp_input(slirp_, frame.data(), int(frame.size()));
}

bool SlirpNetwork::receive(Frame &frame)
{
    if (frames_.empty())
        return false;
    frame = std::move(frames_.front());
    frames_.pop_front();
    return true;
}

void SlirpNetwork::poll(int clocks)
{
    clocks_ += clocks;
    if (!slirp_)
        return;
    Sockets sockets;
    uint32_t timeout = 0;  // it is asked often enough
    slirp_pollfds_fill_socket(
        slirp_, &timeout,
        [](slirp_os_socket s, int events, void *to) { return static_cast<Sockets *>(to)->add(s, events); }, &sockets);
    const bool ok = sockets.look();
    slirp_pollfds_poll(
        slirp_, !ok, [](int index, void *from) { return static_cast<Sockets *>(from)->result(index); }, &sockets);
}

} // namespace fb

// The network behind the card: libslirp, as in QEMU and 86Box. It gives the machine a small network
// of its own, and passes its connections on through the host's ordinary sockets. That needs no
// driver and no rights on the host, and nobody outside can start a connection to the machine.
//
//   10.0.2.15  the machine, if it asks by DHCP or BOOTP
//   10.0.2.2   the router. Connections to it go to the host itself, to 127.0.0.1
//   10.0.2.3   the name server: passes questions on to the host's
//
// All of it runs on the thread of the machine, and by the machine's time: nothing is sent again
// while it is paused.
#pragma once

#include "network_link.h"

#include <cstdint>
#include <deque>

struct Slirp;

namespace fb {

class SlirpNetwork final : public NetworkLink {
public:
    SlirpNetwork();
    ~SlirpNetwork() override;
    SlirpNetwork(const SlirpNetwork &) = delete;
    SlirpNetwork &operator=(const SlirpNetwork &) = delete;
    bool ok() const { return slirp_ != nullptr; }

    void reset() override;  // ends all connections
    void send(std::span<const uint8_t> frame) override;
    bool receive(Frame &frame) override;
    void poll(int clocks) override;

private:
    struct Callbacks;  // what libslirp calls

    void start();
    void stop();

    Slirp *slirp_ = nullptr;
    std::deque<Frame> frames_;  // for the machine
    int64_t clocks_ = 0;
};

} // namespace fb

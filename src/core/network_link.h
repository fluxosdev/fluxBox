// What a network card's cable leads to.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace fb {

class NetworkLink {
public:
    // Whole Ethernet frames, from the destination address on and without the checksum.
    using Frame = std::vector<uint8_t>;

    virtual ~NetworkLink() = default;
    virtual void reset() {}
    // A frame from the card.
    virtual void send(std::span<const uint8_t> frame) = 0;
    // The next frame for the card, if there is one.
    virtual bool receive(Frame &frame) = 0;
    // The card calls this about once every millisecond of the machine's time.
    virtual void poll(int clocks) = 0;
};

} // namespace fb

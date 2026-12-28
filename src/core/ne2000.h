// Novell's NE2000 network card, or the NE1000, the same for 8-bit slots: a DP8390 network
// controller with memory of its own (16 or 8 KB), which programs reach through a data port.
//
// Not emulated: collisions, damaged frames and the counters of them, and what the controller's
// FIFO holds after a loopback test.
#pragma once

#include "network_link.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace fb {

class Ne2000 {
public:
    static constexpr int kPorts = 0x20;
    static constexpr std::array<uint8_t, 6> kAddress{0x00, 0x00, 0x1B, 0x46, 0x4C, 0x58};

    // `wide` makes it an NE2000. Without a link, its cable is not connected to anything.
    explicit Ne2000(bool wide, std::unique_ptr<NetworkLink> link = nullptr);
    void reset();

    // `reg` is the port's distance from the card's base address.
    uint8_t read(int reg);
    void write(int reg, uint8_t v);
    // Whether a word at that port is one cycle and not two of a byte each.
    bool takesWords(int reg) const { return wide_ && (reg & 0x19) == 0x10 && (dataConfig_ & 0x01); }
    uint16_t readWord();
    void writeWord(uint16_t v);

    void tick(int clocks);
    int quietClocks() const;  // see quiet.h
    bool irq() const { return (status_ & mask_) != 0; }

private:
    enum class Remote { None, Read, Write, Send };

    void resetController();
    void command(uint8_t v);
    uint8_t readRegister(int reg);
    void writeRegister(int reg, uint8_t v);

    uint8_t memory(uint16_t at) const;
    void store(uint16_t at, uint8_t v);
    void advanceRemote(int bytes);

    void startSending();
    void finishSending();
    void fetchFrame();
    bool wanted() const;
    void deliver();
    void retryDelivery();

    const bool wide_;
    std::unique_ptr<NetworkLink> link_;
    const uint16_t ramBase_;         // where the controller sees the memory
    std::vector<uint8_t> ram_;
    std::array<uint8_t, 16> prom_{};

    // The DP8390's registers.
    uint8_t command_ = 0;
    bool running_ = false;
    uint8_t status_ = 0, mask_ = 0;  // of interrupts
    uint8_t ringStart_ = 0, ringStop_ = 0, boundary_ = 0, current_ = 0;  // in pages of 256 bytes
    uint8_t sendPage_ = 0, sendStatus_ = 0, receiveStatus_ = 0;
    uint16_t sendCount_ = 0;
    uint8_t receiveConfig_ = 0, sendConfig_ = 0, dataConfig_ = 0;
    std::array<uint8_t, 6> address_{};
    std::array<uint8_t, 8> multicast_{};
    Remote remote_ = Remote::None;   // the transfer through the data port
    uint16_t remoteAddress_ = 0, remoteCount_ = 0;
    uint8_t nextFrame_ = 0;          // the page after the frame that Remote::Send reads

    int sending_ = 0;                // clocks until the frame has been sent; 0 if there is none
    NetworkLink::Frame outgoing_;
    int arriving_ = 0;               // clocks until all of `incoming_` is there
    bool waiting_ = false;           // it is, and waits for room in the memory
    NetworkLink::Frame incoming_;
    int nextPoll_ = 0;
};

} // namespace fb

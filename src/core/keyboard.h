// The 83-key PC/XT keyboard and the motherboard shift register it feeds.
#pragma once

#include <cstdint>
#include <deque>

namespace fb {

// The key of the first two keyboards that does the work of one that only the 101-key
// keyboard has. Next to the left shift key, European ones have what is \ on the XT's.
constexpr uint8_t oldKey(uint16_t scancode) { return scancode == 0x56 ? 0x2B : scancode & 0xFF; }

class Keyboard {
public:
    void reset();

    void keyEvent(uint16_t scancode, bool pressed);

    // Port B lines: clockEnable is PB6, clear is PB7.
    void setControl(bool clockEnable, bool clear);
    void tick(int clocks);
    int quietClocks() const;  // see quiet.h

    uint8_t data() const { return shift_; }
    bool irq() const { return full_; }

private:
    static constexpr int kClocksPerByte = 4800;    // ~1 ms serial transfer
    static constexpr int kResetHoldClocks = 40000; // clock held low this long = reset
    static constexpr int kSelfTestClocks = 24000;

    std::deque<uint8_t> queue_;
    uint8_t shift_ = 0;
    bool full_ = false;
    bool clockEnable_ = true, clear_ = false;
    int64_t lowClocks_ = 0;
    int delay_ = 0;
};

} // namespace fb

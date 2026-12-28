// A PS/2 mouse with three buttons, on the keyboard controller's second port.
//
// It counts what it is told to: programs can set the resolution, but what the host
// moves is reported as it is.
#pragma once

#include "quiet.h"

#include <cstdint>
#include <deque>
#include <vector>

namespace fb {

class Ps2Mouse {
public:
    void reset() { *this = Ps2Mouse(); }  // power on

    // Relative motion in mouse counts; `buttons` bit 0 is left, bit 1 right, bit 2 the middle.
    void move(int dx, int dy, int buttons);

    void receive(uint8_t v);  // a command or its argument
    void tick(int clocks);
    // How long until there is a byte to send.
    int wait() const
    {
        return !queue_.empty() ? queue_.front().delay : streams() && !pending_.empty() ? sampleDelay_ : kQuiet;
    }
    uint8_t send();  // once wait() has come down to 0

private:
    // Motion with the same buttons down. A click may be over before the next report is
    // due, so every change of the buttons gets its own.
    struct Motion {
        int dx = 0, dy = 0, buttons = 0;
    };
    struct Byte {
        uint8_t value;
        int delay;  // after the one before
    };
    static constexpr size_t kMaxPending = 16;
    static constexpr int kClocksPerByte = 4800;      // ~1 ms on the cable
    static constexpr int kSelfTestClocks = 1500000;  // ~0.3 s

    bool streams() const { return reporting_ && !remote_ && !wrap_; }
    void setDefaults();
    void reply(uint8_t v, int delay = kClocksPerByte) { queue_.push_back({v, delay}); }
    void answer(std::vector<uint8_t> data);
    std::vector<uint8_t> packet();

    int rate_ = 100, resolution_ = 2;
    bool reporting_ = false, remote_ = false, wrap_ = false, doubled_ = false;
    uint8_t awaiting_ = 0;  // command that wants an argument
    int buttons_ = 0;
    int sampleDelay_ = 0;
    std::deque<Motion> pending_;
    std::deque<Byte> queue_;
    std::vector<uint8_t> last_;  // to send again
};

} // namespace fb

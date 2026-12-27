// Intel 8253 programmable interval timer.
#pragma once

#include <cstdint>

namespace fb {

class Pit8253 {
public:
    void reset() { *this = Pit8253(); }

    void tick();  // one 1.193182 MHz clock on all three counters
    void setGate(int channel, bool level);
    bool out(int channel) const { return ch_[channel].out; }

    uint8_t read(int reg);
    void write(int reg, uint8_t v);

private:
    struct Channel {
        uint8_t mode = 0;
        uint8_t access = 3;      // 1 = LSB, 2 = MSB, 3 = LSB then MSB
        bool bcd = false;
        bool gate = true;
        bool out = false;
        bool programmed = false; // a count has been written since the mode
        bool load = false;       // transfer reload -> counter on the next clock
        bool running = false;
        bool strobed = false;    // modes 4/5: strobe already emitted
        uint16_t reload = 0;
        uint16_t counter = 0;
        uint16_t latch = 0;
        uint8_t latchedBytes = 0;
        uint8_t writeLow = 0;
        bool writeHighNext = false;
        bool readHighNext = false;

        void tick();
        void decrement();
        uint8_t read();
        void write(uint8_t v);
        void control(uint8_t v);
        void setGate(bool level);
    };
    Channel ch_[3];
};

} // namespace fb

// Intel 8259A interrupt controller (edge-triggered as wired on the PC).
#pragma once

#include <cstdint>

namespace fb {

class Pic8259 {
public:
    void reset() { *this = Pic8259(); }

    void setLine(int irq, bool level);
    bool pending() const { return highestPending() >= 0; }
    uint8_t acknowledge();
    // The IRQ that acknowledge() would serve, so that a board can chain a slave.
    int pendingIrq() const { return highestPending(); }

    uint8_t read(int a0) const;
    void write(int a0, uint8_t v);

private:
    int highestPending() const;
    int priorityOf(int irq) const { return (irq - lowest_ - 1) & 7; }
    void endOfInterrupt(int irq, bool rotate);
    int highestInService() const;

    uint8_t irr_ = 0, isr_ = 0, imr_ = 0xFF, lines_ = 0;
    uint8_t vectorBase_ = 0;
    int lowest_ = 7;       // IRQ with the lowest priority (rotates)
    int initStep_ = 0;     // next ICW expected on A0=1, 0 when initialised
    bool ready_ = false;
    bool single_ = true, needIcw4_ = false;
    bool autoEoi_ = false, rotateOnAeoi_ = false;
    bool readIsr_ = false, specialMask_ = false;
};

} // namespace fb

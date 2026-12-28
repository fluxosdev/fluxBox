#include "uart8250.h"

#include <algorithm>

namespace fb {

void Uart8250::reset()
{
    divisor_ = 12;
    ier_ = lcr_ = mcr_ = msr_ = scratch_ = rbr_ = 0;
    lsr_ = HoldingEmpty | ShiftEmpty;
    transmitInterrupt_ = false;
    sending_ = receiving_ = 0;
    if (device_)
        device_->setLines(false, false);
    updateModemStatus();
    msr_ &= 0xF0;
}

int Uart8250::characterClocks() const
{
    // Start, data, parity and stop bits at 16 clocks of 1.8432 MHz / divisor,
    // in units of the 4.77 MHz system clock.
    const int bits = 1 + 5 + (lcr_ & 3) + (lcr_ & 0x08 ? 1 : 0) + (lcr_ & 0x04 ? 2 : 1);
    const int64_t divisor = divisor_ ? divisor_ : 65536;
    return int(std::max<int64_t>(1, divisor * 16 * bits * 4772727 / 1843200));
}

uint8_t Uart8250::modemLines() const
{
    if (mcr_ & 0x10)  // loopback: the outputs feed the inputs
        return uint8_t((mcr_ & 0x02 ? 0x10 : 0) | (mcr_ & 0x01 ? 0x20 : 0) | (mcr_ & 0x0C) << 4);
    return device_ ? device_->lines() : 0;
}

void Uart8250::updateModemStatus()
{
    const uint8_t lines = modemLines(), was = msr_ & 0xF0;
    uint8_t changed = uint8_t((lines ^ was) >> 4);
    if (lines & 0x40)
        changed &= uint8_t(~0x04);  // RI only reports its trailing edge
    msr_ = uint8_t(lines | (msr_ & 0x0F) | changed);
}

uint8_t Uart8250::interruptId() const
{
    if ((ier_ & 0x04) && (lsr_ & 0x1E)) return 0x06;
    if ((ier_ & 0x01) && (lsr_ & DataReady)) return 0x04;
    if ((ier_ & 0x02) && transmitInterrupt_) return 0x02;
    if ((ier_ & 0x08) && (msr_ & 0x0F)) return 0x00;
    return 0x01;
}

bool Uart8250::irq() const
{
    // The adapter gates the interrupt with OUT2, which loopback disconnects.
    return (mcr_ & 0x18) == 0x08 && interruptId() != 0x01;
}

uint8_t Uart8250::read(int reg)
{
    if ((lcr_ & 0x80) && reg < 2)
        return uint8_t(reg ? divisor_ >> 8 : divisor_);
    switch (reg) {
    case 0:
        lsr_ &= uint8_t(~DataReady);
        return rbr_;
    case 1: return ier_;
    case 2: {
        const uint8_t id = interruptId();
        if (id == 0x02)
            transmitInterrupt_ = false;
        return id;
    }
    case 3: return lcr_;
    case 4: return mcr_;
    case 5: {
        const uint8_t v = lsr_;
        lsr_ &= 0xE1;
        return v;
    }
    case 6: {
        const uint8_t v = msr_;
        msr_ &= 0xF0;
        return v;
    }
    default: return scratch_;
    }
}

void Uart8250::write(int reg, uint8_t v)
{
    if ((lcr_ & 0x80) && reg < 2) {
        divisor_ = uint16_t(reg ? (divisor_ & 0x00FF) | v << 8 : (divisor_ & 0xFF00) | v);
        return;
    }
    switch (reg) {
    case 0:
        transmitInterrupt_ = false;
        if (lsr_ & ShiftEmpty) {  // falls straight through to the shift register
            shift_ = v;
            sending_ = characterClocks();
            lsr_ &= uint8_t(~ShiftEmpty);
            transmitInterrupt_ = true;
        } else {
            holding_ = v;
            lsr_ &= uint8_t(~HoldingEmpty);
        }
        break;
    case 1:
        if ((v & 0x02) && !(ier_ & 0x02) && (lsr_ & HoldingEmpty))
            transmitInterrupt_ = true;
        ier_ = v & 0x0F;
        break;
    case 3: lcr_ = v; break;
    case 4:
        mcr_ = v & 0x1F;
        if (device_)
            device_->setLines(!(v & 0x10) && (v & 0x01), !(v & 0x10) && (v & 0x02));
        updateModemStatus();
        break;
    case 5: lsr_ = uint8_t((lsr_ & 0x60) | (v & 0x1F)); break;
    case 6: msr_ = uint8_t((msr_ & 0xF0) | (v & 0x0F)); break;
    case 7: scratch_ = v; break;
    }
}

void Uart8250::received(uint8_t v)
{
    if (lsr_ & DataReady)
        lsr_ |= Overrun;
    rbr_ = v & dataMask();
    lsr_ |= DataReady;
}

void Uart8250::tick(int clocks)
{
    if (device_)
        device_->tick(clocks);
    updateModemStatus();

    if (!(lsr_ & ShiftEmpty) && (sending_ -= clocks) <= 0) {
        if (mcr_ & 0x10)
            received(shift_);
        else if (device_)
            device_->receive(shift_ & dataMask());
        if (lsr_ & HoldingEmpty) {
            lsr_ |= ShiftEmpty;
        } else {
            shift_ = holding_;
            sending_ += characterClocks();
            lsr_ |= HoldingEmpty;
            transmitInterrupt_ = true;
        }
    }

    if (receiving_ > 0) {
        if ((receiving_ -= clocks) <= 0 && !(mcr_ & 0x10))
            received(incoming_);
    } else if (device_ && device_->send(incoming_)) {
        receiving_ = characterClocks();
    }
}

int Uart8250::quietClocks() const
{
    int quiet = device_ ? device_->quietClocks(receiving_ <= 0) : kQuiet;
    if (!(lsr_ & ShiftEmpty))
        quiet = std::min(quiet, quietFor(sending_));
    if (receiving_ > 0)
        quiet = std::min(quiet, quietFor(receiving_));
    return quiet;
}

} // namespace fb

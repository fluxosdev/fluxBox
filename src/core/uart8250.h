// National 8250/16450 serial port, as on IBM's asynchronous adapters.
#pragma once

#include "quiet.h"

#include <cstdint>
#include <memory>

namespace fb {

// Whatever is plugged into a serial port.
class SerialDevice {
public:
    virtual ~SerialDevice() = default;
    virtual void tick(int) {}
    // See quiet.h. If `listening`, a byte that send() would return is an event.
    virtual int quietClocks(bool /*listening*/) const { return kQuiet; }
    virtual void receive(uint8_t) {}                 // a byte from the machine
    virtual bool send(uint8_t &) { return false; }   // the next byte to it, if any
    virtual void setLines(bool, bool) {}             // DTR, RTS
    // CTS 10h, DSR 20h, RI 40h, DCD 80h, as in the modem status register.
    virtual uint8_t lines() const { return 0; }
};

class Uart8250 {
public:
    void attach(std::unique_ptr<SerialDevice> device) { device_ = std::move(device); }
    void reset();

    uint8_t read(int reg);  // 0-7
    void write(int reg, uint8_t v);
    void tick(int clocks);
    int quietClocks() const;  // see quiet.h
    bool irq() const;

private:
    enum : uint8_t { DataReady = 0x01, Overrun = 0x02, HoldingEmpty = 0x20, ShiftEmpty = 0x40 };

    uint8_t interruptId() const;
    uint8_t modemLines() const;
    void updateModemStatus();
    void received(uint8_t v);
    int characterClocks() const;
    uint8_t dataMask() const { return uint8_t(0xFF >> (3 - (lcr_ & 3))); }

    std::unique_ptr<SerialDevice> device_;
    uint16_t divisor_ = 12;
    uint8_t ier_ = 0, lcr_ = 0, mcr_ = 0, lsr_ = HoldingEmpty | ShiftEmpty, msr_ = 0, scratch_ = 0;
    uint8_t rbr_ = 0, holding_ = 0, shift_ = 0;
    bool transmitInterrupt_ = false;
    int sending_ = 0, receiving_ = 0;  // clocks left of the character on each line
    uint8_t incoming_ = 0;
};

} // namespace fb

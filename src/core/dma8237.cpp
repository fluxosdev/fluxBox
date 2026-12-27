#include "dma8237.h"

namespace fb {

void Dma8237::reset()
{
    for (Channel &c : ch_)
        c = Channel();
    for (uint8_t &p : page_)
        p = 0;
    command_ = status_ = temp_ = 0;
    mask_ = 0x0F;
    highByte_ = false;
    stolen_ = 0;
}

uint32_t Dma8237::address(int channel) const
{
    // Page register file wiring: 81h = channel 2, 82h = channel 3, 83h = 0/1.
    static const int pageIndex[4] = {3, 3, 1, 2};
    return uint32_t(page_[pageIndex[channel]]) << 16 | ch_[channel].addr;
}

bool Dma8237::advance(int channel)
{
    Channel &c = ch_[channel];
    c.addr = uint16_t(c.mode & 0x20 ? c.addr - 1 : c.addr + 1);
    stolen_ += 4;
    if (c.count-- != 0)
        return false;
    status_ |= uint8_t(1 << channel);
    if (c.mode & 0x10) {  // auto-initialise
        c.addr = c.baseAddr;
        c.count = c.baseCount;
    } else {
        mask_ |= uint8_t(1 << channel);
    }
    return true;
}

bool Dma8237::deviceToMemory(int channel, uint8_t value, bool &terminal)
{
    if (!ready(channel))
        return false;
    if ((ch_[channel].mode & 0x0C) == 0x04)  // verify transfers move no data
        writeMem_(address(channel), value);
    terminal = advance(channel);
    return true;
}

bool Dma8237::memoryToDevice(int channel, uint8_t &value, bool &terminal)
{
    if (!ready(channel))
        return false;
    value = readMem_(address(channel));
    terminal = advance(channel);
    return true;
}

bool Dma8237::refresh()
{
    if (!ready(0))
        return false;
    advance(0);
    return true;
}

uint8_t Dma8237::read(int reg)
{
    reg &= 0x0F;
    if (reg < 8) {
        const Channel &c = ch_[reg >> 1];
        const uint16_t v = reg & 1 ? c.count : c.addr;
        const bool high = highByte_;
        highByte_ = !highByte_;
        return uint8_t(high ? v >> 8 : v);
    }
    if (reg == 8) {
        const uint8_t s = status_;
        status_ &= 0xF0;
        return s;
    }
    return reg == 0x0D ? temp_ : 0xFF;
}

void Dma8237::write(int reg, uint8_t v)
{
    reg &= 0x0F;
    if (reg < 8) {
        Channel &c = ch_[reg >> 1];
        uint16_t &base = reg & 1 ? c.baseCount : c.baseAddr;
        uint16_t &current = reg & 1 ? c.count : c.addr;
        base = uint16_t(highByte_ ? (base & 0x00FF) | v << 8 : (base & 0xFF00) | v);
        current = uint16_t(highByte_ ? (current & 0x00FF) | v << 8 : (current & 0xFF00) | v);
        highByte_ = !highByte_;
        return;
    }
    const uint8_t bit = uint8_t(1 << (v & 3));
    switch (reg) {
    case 0x08: command_ = v; break;
    case 0x09: status_ = uint8_t(v & 4 ? status_ | bit << 4 : status_ & ~(bit << 4)); break;
    case 0x0A: mask_ = uint8_t(v & 4 ? mask_ | bit : mask_ & ~bit); break;
    case 0x0B: ch_[v & 3].mode = v; break;
    case 0x0C: highByte_ = false; break;
    case 0x0D:
        command_ = status_ = temp_ = 0;
        mask_ = 0x0F;
        highByte_ = false;
        break;
    case 0x0E: mask_ = 0; break;
    case 0x0F: mask_ = v & 0x0F; break;
    }
}

} // namespace fb

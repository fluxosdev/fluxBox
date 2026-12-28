#include "pit8253.h"

namespace fb {

void Pit8253::Channel::decrement()
{
    if (!bcd) {
        --counter;
        return;
    }
    // Decimal borrow, digit by digit.
    for (int shift = 0; shift < 16; shift += 4) {
        const uint16_t digit = uint16_t(0xF << shift);
        if (counter & digit) {
            counter = uint16_t(counter - (1 << shift));
            return;
        }
        counter = uint16_t((counter & ~digit) | (9 << shift));
    }
}

void Pit8253::Channel::tick()
{
    if (!programmed)
        return;

    if (load) {
        load = false;
        counter = reload;
        running = true;
        strobed = false;
        if (mode == 1)
            out = false;
        if (mode == 3 && (counter & 1)) {
            // Odd counts: the high half is one clock longer than the low half.
            if (!out)
                decrement();
            else
                ++counter;
        }
        return;
    }
    if (!running)
        return;

    switch (mode) {
    case 0:
        if (!gate)
            return;
        decrement();
        if (counter == 0)
            out = true;
        break;
    case 1:
        decrement();
        if (counter == 0)
            out = true;
        break;
    case 2:
        if (!gate)
            return;
        if (counter == 1) {
            counter = reload;
            out = true;
        } else {
            decrement();
            if (counter == 1)
                out = false;
        }
        break;
    case 3:
        if (!gate)
            return;
        decrement();
        decrement();
        if (counter == 0) {
            out = !out;
            counter = reload;
            if (counter & 1) {
                if (!out)
                    decrement();
                else
                    ++counter;
            }
        }
        break;
    case 4:
    case 5:
        if (mode == 4 && !gate)
            return;
        out = true;
        decrement();
        if (counter == 0 && !strobed) {
            out = false;
            strobed = true;
        }
        break;
    }
}

// False if tick() does nothing at all.
bool Pit8253::Channel::counting() const
{
    return programmed && (load || (running && (gate || mode == 1 || mode == 5)));
}

int Pit8253::Channel::quietTicks() const
{
    if (!counting())
        return kQuiet;
    if (load || bcd)
        return 0;
    switch (mode) {
    case 0:
    case 1: return out ? kQuiet : uint16_t(counter - 1);  // a counter of 0 stands for 65536
    case 2: return counter == 1 ? 0 : uint16_t(counter - 2);
    case 3: return counter & 1 ? 0 : (counter ? counter : 0x10000) / 2 - 1;
    default: return !out ? 0 : strobed ? kQuiet : uint16_t(counter - 1);
    }
}

int Pit8253::Channel::ticksBeforeRise() const
{
    return mode == 2 && counting() && !load && !bcd ? uint16_t(counter - 1) : quietTicks();
}

void Pit8253::Channel::setGate(bool level)
{
    const bool rising = level && !gate;
    gate = level;
    switch (mode) {
    case 1:
    case 5:
        if (rising && programmed)
            load = true;
        break;
    case 2:
    case 3:
        if (!level)
            out = true;
        else if (rising && programmed)
            load = true;
        break;
    }
}

void Pit8253::Channel::latchCount()
{
    if (latchedBytes)
        return;
    latch = counter;
    latchedBytes = access == 3 ? 2 : 1;
}

void Pit8253::Channel::latchStatus()
{
    if (statusLatched)
        return;
    status = uint8_t((out ? 0x80 : 0) | (!programmed || load ? 0x40 : 0) | access << 4 | mode << 1 | (bcd ? 1 : 0));
    statusLatched = true;
}

void Pit8253::Channel::control(uint8_t v)
{
    const uint8_t rw = (v >> 4) & 3;
    if (rw == 0) {  // counter latch command
        latchCount();
        return;
    }
    access = rw;
    mode = (v >> 1) & 7;
    if (mode > 5)
        mode &= 3;
    bcd = v & 1;
    out = mode != 0;
    programmed = load = running = strobed = false;
    writeHighNext = readHighNext = false;
    latchedBytes = 0;
    statusLatched = false;
}

void Pit8253::Channel::write(uint8_t v)
{
    if (access == 3 && !writeHighNext) {
        writeLow = v;
        writeHighNext = true;
        if (mode == 0) {  // the first byte of a new count stops the counter
            running = false;
            out = false;
        }
        return;
    }
    if (access == 1)
        reload = v;
    else if (access == 2)
        reload = uint16_t(v << 8);
    else
        reload = uint16_t(v << 8 | writeLow);
    writeHighNext = false;

    const bool first = !programmed;
    programmed = true;
    switch (mode) {
    case 0:
        out = false;
        load = true;
        break;
    case 4:
        load = true;
        break;
    case 2:
    case 3:
        if (first)
            load = true;  // otherwise the new count applies at the next cycle
        break;
    }
}

uint8_t Pit8253::Channel::read()
{
    if (statusLatched) {
        statusLatched = false;
        return status;
    }
    const uint16_t value = latchedBytes ? latch : counter;
    bool high = access == 2;
    if (access == 3) {
        high = readHighNext;
        readHighNext = !readHighNext;
    }
    if (latchedBytes)
        --latchedBytes;
    return uint8_t(high ? value >> 8 : value);
}

void Pit8253::tick()
{
    for (Channel &c : ch_)
        c.tick();
}

void Pit8253::skip(int ticks)
{
    for (Channel &c : ch_)
        if (c.counting())
            c.counter = uint16_t(c.counter - (c.mode == 3 ? 2 * ticks : ticks));
}

void Pit8253::setGate(int channel, bool level)
{
    if (ch_[channel].gate != level)
        ch_[channel].setGate(level);
}

uint8_t Pit8253::read(int reg) { return reg < 3 ? ch_[reg].read() : 0xFF; }

void Pit8253::write(int reg, uint8_t v)
{
    if (reg < 3)
        ch_[reg].write(v);
    else if ((v >> 6) < 3)
        ch_[v >> 6].control(v);
    else if (readBack_)
        for (int i = 0; i < 3; ++i) {
            if (!(v & (2 << i)))
                continue;
            if (!(v & 0x20)) ch_[i].latchCount();
            if (!(v & 0x10)) ch_[i].latchStatus();
        }
}

} // namespace fb

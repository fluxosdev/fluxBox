#include "serial_devices.h"

#include <algorithm>

namespace fb {

void SerialMouse::setLines(bool dtr, bool rts)
{
    const bool on = dtr && rts;
    if (on && !powered_)
        identifyDelay_ = 4772727 / 1000 * 14;  // drivers toggle RTS and wait for the 'M'
    if (!on)
        identifyDelay_ = 0;
    if (on != powered_) {
        queue_.clear();
        pending_.clear();
    }
    powered_ = on;
}

void SerialMouse::tick(int clocks)
{
    if (identifyDelay_ > 0 && (identifyDelay_ -= clocks) <= 0) {
        identifyDelay_ = 0;
        queue_.push_back('M');
    }
}

int SerialMouse::quietClocks(bool listening) const
{
    if (identifyDelay_ > 0)
        return quietFor(identifyDelay_);
    const bool ready = powered_ && (!queue_.empty() || !pending_.empty());
    return listening && ready ? 0 : kQuiet;
}

void SerialMouse::move(int dx, int dy, int buttons)
{
    const bool changed = (buttons & 3) != buttons_;
    buttons_ = buttons & 3;
    if (!powered_ || (!changed && !dx && !dy))
        return;
    // If the program does not listen for long, only the last state counts.
    if (pending_.empty() || (changed && pending_.size() < kMaxPending))
        pending_.push_back({});
    Motion &m = pending_.back();
    m.dx = std::clamp(m.dx + dx, -2000, 2000);
    m.dy = std::clamp(m.dy + dy, -2000, 2000);
    m.buttons = buttons_;
}

bool SerialMouse::send(uint8_t &v)
{
    if (!powered_ || identifyDelay_ > 0)
        return false;
    if (queue_.empty()) {
        if (pending_.empty())
            return false;
        Motion &m = pending_.front();
        const int x = std::clamp(m.dx, -127, 127), y = std::clamp(m.dy, -127, 127);
        m.dx -= x;
        m.dy -= y;
        queue_.push_back(uint8_t(0x40 | (m.buttons & 1) << 5 | (m.buttons & 2) << 3 | (y & 0xC0) >> 4 | (x & 0xC0) >> 6));
        queue_.push_back(uint8_t(x & 0x3F));
        queue_.push_back(uint8_t(y & 0x3F));
        if (!m.dx && !m.dy)
            pending_.pop_front();
    }
    v = queue_.front();
    queue_.pop_front();
    return true;
}

} // namespace fb

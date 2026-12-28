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
        dx_ = dy_ = 0;
        sentButtons_ = buttons_;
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
    const bool ready = powered_ && (!queue_.empty() || dx_ || dy_ || buttons_ != sentButtons_);
    return listening && ready ? 0 : kQuiet;
}

void SerialMouse::move(int dx, int dy, int buttons)
{
    buttons_ = buttons & 3;
    if (!powered_)
        return;
    dx_ = std::clamp(dx_ + dx, -2000, 2000);
    dy_ = std::clamp(dy_ + dy, -2000, 2000);
}

bool SerialMouse::send(uint8_t &v)
{
    if (!powered_ || identifyDelay_ > 0)
        return false;
    if (queue_.empty()) {
        if (!dx_ && !dy_ && buttons_ == sentButtons_)
            return false;
        const int x = std::clamp(dx_, -127, 127), y = std::clamp(dy_, -127, 127);
        dx_ -= x;
        dy_ -= y;
        sentButtons_ = buttons_;
        queue_.push_back(uint8_t(0x40 | (buttons_ & 1) << 5 | (buttons_ & 2) << 3 | (y & 0xC0) >> 4 | (x & 0xC0) >> 6));
        queue_.push_back(uint8_t(x & 0x3F));
        queue_.push_back(uint8_t(y & 0x3F));
    }
    v = queue_.front();
    queue_.pop_front();
    return true;
}

} // namespace fb

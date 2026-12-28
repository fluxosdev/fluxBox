#include "keyboard.h"

#include "quiet.h"

#include <algorithm>

namespace fb {

void Keyboard::reset()
{
    *this = Keyboard();
}

void Keyboard::keyEvent(uint16_t scancode, bool pressed)
{
    const uint8_t key = oldKey(scancode);
    if (!key || key > 0x53)
        return;
    if (queue_.size() < 16)
        queue_.push_back(uint8_t(key | (pressed ? 0 : 0x80)));
    else if (queue_.back() != 0xFF)
        queue_.push_back(0xFF);  // the keyboard's own overrun code
}

void Keyboard::setControl(bool clockEnable, bool clear)
{
    if (clockEnable && !clockEnable_) {
        if (lowClocks_ >= kResetHoldClocks) {
            queue_.clear();
            queue_.push_back(0xAA);  // self-test passed
            delay_ = kSelfTestClocks;
        }
        lowClocks_ = 0;
    }
    clockEnable_ = clockEnable;
    clear_ = clear;
    if (clear) {
        full_ = false;
        shift_ = 0;
    }
}

void Keyboard::tick(int clocks)
{
    if (!clockEnable_) {
        lowClocks_ += clocks;
        return;
    }
    if (delay_ > 0) {
        delay_ = std::max(0, delay_ - clocks);
        return;
    }
    if (full_ || clear_ || queue_.empty())
        return;
    shift_ = queue_.front();
    queue_.pop_front();
    full_ = true;
    delay_ = kClocksPerByte;
}

int Keyboard::quietClocks() const
{
    if (!clockEnable_)
        return kQuiet;
    if (delay_ > 0)
        return quietFor(delay_);
    return full_ || clear_ || queue_.empty() ? kQuiet : 0;
}

} // namespace fb

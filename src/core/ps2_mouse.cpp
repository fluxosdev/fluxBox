#include "ps2_mouse.h"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <utility>

namespace fb {

namespace {
constexpr int kClockHz = 4772727;
enum : uint8_t { Ack = 0xFA, Resend = 0xFE, SelfTestPassed = 0xAA };

// What a mouse makes of small movements when its scaling is 2:1.
int doubled(int v)
{
    static constexpr int small[] = {0, 1, 1, 3, 6, 9};
    const int size = std::abs(v), out = size < 6 ? small[size] : std::min(size * 2, 255);
    return v < 0 ? -out : out;
}
} // namespace

void Ps2Mouse::move(int dx, int dy, int buttons)
{
    const bool changed = (buttons & 7) != buttons_;
    buttons_ = buttons & 7;
    if ((!reporting_ && !remote_) || (!changed && !dx && !dy))
        return;
    // If the program does not listen for long, only the last state counts.
    if (pending_.empty() || (changed && pending_.size() < kMaxPending))
        pending_.push_back({});
    Motion &m = pending_.back();
    m.dx = std::clamp(m.dx + dx, -2000, 2000);
    m.dy = std::clamp(m.dy + dy, -2000, 2000);
    m.buttons = buttons_;
}

void Ps2Mouse::tick(int clocks)
{
    sampleDelay_ = std::max(0, sampleDelay_ - clocks);
    if (!queue_.empty())
        queue_.front().delay = std::max(0, queue_.front().delay - clocks);
}

uint8_t Ps2Mouse::send()
{
    if (queue_.empty()) {
        last_ = packet();
        for (uint8_t v : last_)
            reply(v);
        sampleDelay_ = kClockHz / rate_;
    }
    const uint8_t v = queue_.front().value;
    queue_.pop_front();
    return v;
}

std::vector<uint8_t> Ps2Mouse::packet()
{
    int x = 0, y = 0, buttons = buttons_;
    if (!pending_.empty()) {
        Motion &m = pending_.front();
        x = std::clamp(m.dx, -255, 255);
        y = std::clamp(m.dy, -255, 255);
        buttons = m.buttons;
        m.dx -= x;
        m.dy -= y;
        if (!m.dx && !m.dy)
            pending_.pop_front();
    }
    y = -y;  // up is positive
    if (doubled_ && !remote_) {
        x = doubled(x);
        y = doubled(y);
    }
    return {uint8_t(0x08 | buttons | (x < 0 ? 0x10 : 0) | (y < 0 ? 0x20 : 0)), uint8_t(x), uint8_t(y)};
}

void Ps2Mouse::setDefaults()
{
    rate_ = 100;
    resolution_ = 2;
    reporting_ = remote_ = wrap_ = doubled_ = false;
    pending_.clear();
}

void Ps2Mouse::answer(std::vector<uint8_t> data)
{
    last_ = std::move(data);
    for (uint8_t v : last_)
        reply(v);
}

void Ps2Mouse::receive(uint8_t v)
{
    queue_.clear();
    if (wrap_ && v != 0xEC && v != 0xFF) {
        reply(v);
        return;
    }
    if (const uint8_t command = std::exchange(awaiting_, uint8_t(0)); command && v < 0xE6) {
        static constexpr int rates[] = {10, 20, 40, 60, 80, 100, 200};
        const bool valid = command == 0xE8 ? v < 4 : std::find(std::begin(rates), std::end(rates), v) != std::end(rates);
        if (valid)
            (command == 0xE8 ? resolution_ : rate_) = v;
        reply(valid ? Ack : Resend);
        return;
    }
    if (v == 0xFE) {
        answer(std::vector<uint8_t>(last_));
        return;
    }
    if (v < 0xE6 || v == 0xED || v == 0xEF || v == 0xF1 || (v > 0xF6 && v < 0xFF)) {
        reply(Resend);
        return;
    }
    reply(Ack);
    switch (v) {
    case 0xE6: case 0xE7: doubled_ = v == 0xE7; break;
    case 0xE8: case 0xF3: awaiting_ = v; break;
    case 0xE9:  // status
        answer({uint8_t((remote_ ? 0x40 : 0) | (reporting_ ? 0x20 : 0) | (doubled_ ? 0x10 : 0) | (buttons_ & 1) << 2
                        | (buttons_ & 4) >> 1 | (buttons_ & 2) >> 1),
                uint8_t(resolution_), uint8_t(rate_)});
        break;
    case 0xEA: remote_ = false; pending_.clear(); break;
    case 0xEB: answer(packet()); break;
    case 0xEC: wrap_ = false; break;
    case 0xEE: wrap_ = true; break;
    case 0xF0: remote_ = true; pending_.clear(); break;
    case 0xF2: answer({0x00}); break;  // identity
    case 0xF4: case 0xF5: reporting_ = v == 0xF4; pending_.clear(); break;
    case 0xF6: setDefaults(); break;
    case 0xFF:
        setDefaults();
        last_ = {SelfTestPassed, 0x00};
        reply(SelfTestPassed, kSelfTestClocks);
        reply(0x00);
        break;
    }
}

} // namespace fb

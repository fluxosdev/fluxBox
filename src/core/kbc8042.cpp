#include "kbc8042.h"

#include "keyboard.h"
#include "quiet.h"

#include <algorithm>
#include <vector>

namespace fb {

namespace {
// Scancode set 2 (what the AT keyboard sends) for each set 1 code. The last ones are the
// extra key of European keyboards, F11 and F12.
constexpr uint8_t kAtCodes = 0x55;
const uint8_t kSet2[0x59] = {
    0x00, 0x76, 0x16, 0x1E, 0x26, 0x25, 0x2E, 0x36, 0x3D, 0x3E, 0x46, 0x45, 0x4E, 0x55, 0x66, 0x0D, 0x15, 0x1D,
    0x24, 0x2D, 0x2C, 0x35, 0x3C, 0x43, 0x44, 0x4D, 0x54, 0x5B, 0x5A, 0x14, 0x1C, 0x1B, 0x23, 0x2B, 0x34, 0x33,
    0x3B, 0x42, 0x4B, 0x4C, 0x52, 0x0E, 0x12, 0x5D, 0x1A, 0x22, 0x21, 0x2A, 0x32, 0x31, 0x3A, 0x41, 0x49, 0x4A,
    0x59, 0x7C, 0x11, 0x29, 0x58, 0x05, 0x06, 0x04, 0x0C, 0x03, 0x0B, 0x83, 0x0A, 0x01, 0x09, 0x77, 0x7E, 0x6C,
    0x75, 0x7D, 0x7B, 0x6B, 0x73, 0x74, 0x79, 0x69, 0x72, 0x7A, 0x70, 0x71, 0x84, 0x00, 0x61, 0x78, 0x07,
};
enum : uint8_t { Ack = 0xFA, Resend = 0xFE, SelfTestPassed = 0xAA };
} // namespace

void Kbc8042::reset()
{
    const uint8_t inputs = inputPort_;
    const bool enhanced = enhanced_, mouse = hasMouse_;
    *this = Kbc8042();
    inputPort_ = inputs;
    enhanced_ = enhanced;
    hasMouse_ = mouse;
    keyboardReply(SelfTestPassed, kSelfTestClocks);  // the keyboard powers up too
}

void Kbc8042::keyEvent(uint16_t scancode, bool pressed)
{
    const uint8_t key = enhanced_ ? scancode & 0xFF : oldKey(scancode), code = uint8_t(key | (pressed ? 0 : 0x80));
    if (!scanning_ || key >= (enhanced_ ? sizeof kSet2 : kAtCodes) || !kSet2[key])
        return;
    std::vector<Item> items;
    if (!enhanced_ || !(scancode & kExtended)) {
        items = {{code, true}};
    } else if (scancode == kPause) {  // sends everything at once, and nothing when it is released
        if (!pressed)
            return;
        items = {{0xE1, false}, {0x1D, true}, {0x45, true}, {0xE1, false}, {0x9D, true}, {0xC5, true}};
    } else if (scancode == kBreak) {  // Pause with Ctrl, which is no different
        if (!pressed)
            return;
        items = {{0xE0, false}, {0x46, true}, {0xE0, false}, {0xC6, true}};
    } else if (scancode == kPrintScreen) {  // comes with a shift key of its own
        items = pressed ? std::vector<Item>{{0xE0, false}, {0x2A, true}, {0xE0, false}, {0x37, true}}
                        : std::vector<Item>{{0xE0, false}, {0xB7, true}, {0xE0, false}, {0xAA, true}};
    } else {
        items = {{0xE0, false}, {code, true}};
    }
    if (keys_.size() + items.size() <= 16)
        keys_.insert(keys_.end(), items.begin(), items.end());
    else if (keys_.back().code != 0xFF)
        keys_.push_back({0xFF, false});  // overrun, after translation
}

// ---------------------------------------------------------------------------
// Processor side
// ---------------------------------------------------------------------------

uint8_t Kbc8042::readData()
{
    outputFull_ = fromMouse_ = false;
    return data_;
}

uint8_t Kbc8042::readStatus() const
{
    return uint8_t((outputFull_ ? 0x01 : 0) | (busy_ > 0 ? 0x02 : 0) | (systemFlag_ ? 0x04 : 0)
                   | (lastWasCommand_ ? 0x08 : 0) | (inputPort_ & 0x80 ? 0x10 : 0) | (fromMouse_ ? 0x20 : 0));
}

void Kbc8042::respond(uint8_t v, bool asMouse)
{
    response_ = v;
    responseAsMouse_ = asMouse;
    responseDelay_ = kControllerClocks;
}

void Kbc8042::setOutputPort(uint8_t v)
{
    if (!(v & 0x01))
        cpuReset_ = true;
    outputPort_ = v | 0x01;
}

void Kbc8042::writeCommand(uint8_t v)
{
    lastWasCommand_ = true;
    busy_ = kControllerClocks;
    pendingCommand_ = 0;
    if (v >= 0xF0) {  // pulse the output port's low bits
        if (!(v & 0x01))
            cpuReset_ = true;
        return;
    }
    if (v >= 0x20 && v < 0x40) {
        respond(v == 0x20 ? commandByte_ : ram_[v & 0x1F]);
        return;
    }
    switch (v) {
    case 0xAA:  // the self-test also resets the port, which opens the A20 gate
        outputPort_ = 0xDF;
        systemFlag_ = false;
        commandByte_ |= hasMouse_ ? 0x30 : 0x10;
        respond(0x55);
        break;
    case 0xAB: respond(0x00); break;  // keyboard lines work
    case 0xAD: commandByte_ |= 0x10; break;
    case 0xAE: commandByte_ &= uint8_t(~0x10); break;
    case 0xC0: respond(inputPort_); break;
    case 0xD0:
        respond(uint8_t((outputPort_ & 0xCF) | (outputFull_ && !fromMouse_ ? 0x10 : 0) | (fromMouse_ ? 0x20 : 0)));
        break;
    case 0xE0: respond(uint8_t(commandByte_ & 0x10 ? 0x02 : 0x03)); break;
    case 0xA7: case 0xA8:
        if (hasMouse_)
            commandByte_ = uint8_t((commandByte_ & ~0x20) | (v == 0xA7 ? 0x20 : 0));
        break;
    case 0xA9:  // mouse lines work
        if (hasMouse_)
            respond(0x00);
        break;
    default:
        if ((v >= 0x60 && v < 0x80) || v == 0xD1 || (hasMouse_ && v >= 0xD2 && v <= 0xD4))
            pendingCommand_ = v;
        break;
    }
}

void Kbc8042::writeData(uint8_t v)
{
    lastWasCommand_ = false;
    busy_ = kControllerClocks;
    const uint8_t command = pendingCommand_;
    pendingCommand_ = 0;
    if (command == 0xD1) {
        setOutputPort(v);
    } else if (command == 0x60) {
        commandByte_ = v;
        systemFlag_ = v & 0x04;
    } else if (command == 0xD2 || command == 0xD3) {  // back again, as if it came from the keyboard or mouse
        respond(v, command == 0xD3);
    } else if (command == 0xD4) {
        commandByte_ &= uint8_t(~0x20);
        mouse_.receive(v);
    } else if (command) {
        ram_[command & 0x1F] = v;
    } else {
        commandByte_ &= uint8_t(~0x10);  // sending to the keyboard enables it
        keyboardCommand(v);
    }
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------

void Kbc8042::keyboardReply(uint8_t v, int delay)
{
    replies_.push_back({v, false});
    cableDelay_ = std::max(cableDelay_, delay);
}

void Kbc8042::keyboardCommand(uint8_t v)
{
    constexpr int kReplyClocks = 2 * kClocksPerByte;
    if (keyboardPending_ && v < 0xED) {  // the argument of ED (lights), F0 (code set) or F3 (repeat rate)
        keyboardReply(Ack, kReplyClocks);
        if (keyboardPending_ == 0xF0 && v == 0)
            keyboardReply(0x02, 0);  // the set in use; the keyboard stays with it
        keyboardPending_ = 0;
        return;
    }
    keyboardPending_ = 0;
    if (v == 0xFE) {
        keyboardReply(lastSent_, kReplyClocks);
        return;
    }
    replies_.clear();
    breakNext_ = false;
    switch (v) {
    case 0xEE: keyboardReply(0xEE, kReplyClocks); return;
    case 0xED: case 0xF3: keyboardPending_ = v; break;
    case 0xF4: keys_.clear(); scanning_ = true; break;
    case 0xF5: keys_.clear(); scanning_ = false; break;
    case 0xF6: keys_.clear(); scanning_ = true; break;
    case 0xFF: keys_.clear(); scanning_ = true; break;
    case 0xF0: keyboardPending_ = enhanced_ ? v : 0; break;
    case 0xF2:
        keyboardReply(Ack, kReplyClocks);
        if (enhanced_) {  // its identity
            keyboardReply(0xAB, 0);
            keyboardReply(commandByte_ & 0x40 ? 0x41 : 0x83, 0);
        }
        return;
    default:
        if (v < 0xED) {
            keyboardReply(Resend, kReplyClocks);
            return;
        }
        break;  // EFh-F2h do nothing on the 84-key keyboard
    }
    keyboardReply(Ack, kReplyClocks);
    if (v == 0xFF)
        keyboardReply(SelfTestPassed, 0);
}

void Kbc8042::tick(int clocks)
{
    busy_ = std::max(0, busy_ - clocks);
    if (hasMouse_)
        mouse_.tick(clocks);
    if (responseDelay_ > 0) {
        if (outputFull_ && responseDelay_ <= clocks)
            return;  // wait for the last byte to be collected
        responseDelay_ -= clocks;
        if (responseDelay_ <= 0) {
            data_ = response_;
            outputFull_ = true;
            fromMouse_ = responseAsMouse_;
        }
        return;
    }
    if (cableDelay_ > 0)
        cableDelay_ -= clocks;
    else if (sendKey())
        return;
    if (!outputFull_ && !mouseHeld() && mouse_.wait() == 0) {
        data_ = mouse_.send();
        outputFull_ = fromMouse_ = true;
    }
}

// Passes on a byte from the keyboard, if there is one and the program wants it.
bool Kbc8042::sendKey()
{
    if (outputFull_ || (commandByte_ & 0x10))
        return false;  // the controller holds the keyboard's clock line
    std::deque<Item> &queue = replies_.empty() ? keys_ : replies_;
    if (queue.empty())
        return false;
    const Item item = queue.front();
    if (item.key && !(commandByte_ & 0x40)) {  // no translation: raw set 2
        if ((item.code & 0x80) && !breakNext_) {
            data_ = 0xF0;
            breakNext_ = true;
        } else {
            data_ = kSet2[item.code & 0x7F];
            breakNext_ = false;
            queue.pop_front();
        }
    } else {
        data_ = item.code;
        queue.pop_front();
    }
    lastSent_ = data_;
    outputFull_ = true;
    cableDelay_ = item.code == Ack && !replies_.empty() && replies_.front().code == SelfTestPassed ? kSelfTestClocks
                                                                                                    : kClocksPerByte;
    return true;
}

int Kbc8042::quietClocks() const
{
    if (responseDelay_ > 0)  // stays at 1 until the last byte has been collected
        return outputFull_ && responseDelay_ == 1 ? kQuiet : quietFor(responseDelay_);
    const int mouse = outputFull_ || mouseHeld() ? kQuiet : quietFor(mouse_.wait());
    if (cableDelay_ > 0)
        return std::min(mouse, quietFor(cableDelay_));
    return outputFull_ || (commandByte_ & 0x10) || (replies_.empty() && keys_.empty()) ? mouse : 0;
}

} // namespace fb

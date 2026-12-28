// The AT's keyboard controller (an Intel 8042) and the keyboard on it: the AT's own
// with 84 keys, or the later one with 101, which knows more commands.
// The controller also drives the A20 gate and the processor's reset line. The version
// from the PS/2, which later boards took over, has a second port for a mouse.
#pragma once

#include "ps2_mouse.h"

#include <cstdint>
#include <deque>

namespace fb {

class Kbc8042 {
public:
    void reset();

    // What the switches and jumpers wired to the controller say.
    void setInputPort(uint8_t v) { inputPort_ = v; }

    void setEnhancedKeyboard(bool on) { enhanced_ = on; }
    // Without a mouse there is no port for it either.
    void setMouse(bool on) { hasMouse_ = on; }
    bool hasMouse() const { return hasMouse_; }
    void moveMouse(int dx, int dy, int buttons) { mouse_.move(dx, dy, buttons); }

    // `scancode` is the XT (set 1) code; the controller normally translates to it.
    // kExtended marks the keys that only the 101-key keyboard has a second time.
    void keyEvent(uint16_t scancode, bool pressed);
    static constexpr uint16_t kExtended = 0x100, kPrintScreen = 0x137, kPause = 0x145, kBreak = 0x146;

    uint8_t readData();
    uint8_t readStatus() const;
    void writeData(uint8_t v);
    void writeCommand(uint8_t v);

    void tick(int clocks);
    int quietClocks() const;  // see quiet.h
    bool irq() const { return outputFull_ && !fromMouse_ && (commandByte_ & 0x01); }
    bool mouseIrq() const { return outputFull_ && fromMouse_ && (commandByte_ & 0x02); }
    bool a20() const { return outputPort_ & 0x02; }
    // True once after software pulsed the processor's reset line.
    bool takeCpuReset() { const bool r = cpuReset_; cpuReset_ = false; return r; }

private:
    void respond(uint8_t v, bool asMouse = false);  // from the controller itself
    void setOutputPort(uint8_t v);
    void keyboardCommand(uint8_t v);
    void keyboardReply(uint8_t v, int delay);
    bool sendKey();
    bool mouseHeld() const { return !hasMouse_ || (commandByte_ & 0x20); }

    static constexpr int kClocksPerByte = 4800;     // ~1 ms on the keyboard cable
    static constexpr int kControllerClocks = 120;   // ~25 us of 8042 firmware
    static constexpr int kSelfTestClocks = 1500000; // ~0.3 s

    uint8_t inputPort_ = 0xBF;
    bool enhanced_ = false, hasMouse_ = false;
    uint8_t outputPort_ = 0xDF;
    uint8_t commandByte_ = 0;
    uint8_t ram_[32] = {};
    uint8_t data_ = 0;
    bool outputFull_ = false, fromMouse_ = false;
    bool lastWasCommand_ = false;
    bool systemFlag_ = false;
    bool cpuReset_ = false;
    uint8_t pendingCommand_ = 0;  // controller command waiting for its data byte
    int busy_ = 0;                // clocks for which the input buffer reads as full
    int responseDelay_ = 0;       // > 0 while a controller response is on its way
    uint8_t response_ = 0;
    bool responseAsMouse_ = false;

    struct Item { uint8_t code; bool key; };  // key: subject to scancode translation
    std::deque<Item> replies_, keys_;
    uint8_t keyboardPending_ = 0; // keyboard command waiting for its data byte
    uint8_t lastSent_ = 0;
    bool scanning_ = true;
    bool breakNext_ = false;      // untranslated: F0h has been sent, the code follows
    int cableDelay_ = 0;

    Ps2Mouse mouse_;
};

} // namespace fb

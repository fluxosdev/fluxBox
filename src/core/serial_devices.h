// Things that plug into a serial port.
#pragma once

#include "uart8250.h"

#include <deque>
#include <filesystem>
#include <fstream>

namespace fb {

// Microsoft two-button serial mouse, powered from the port's control lines.
class SerialMouse final : public SerialDevice {
public:
    // Relative motion in mouse counts; `buttons` bit 0 is left, bit 1 right.
    void move(int dx, int dy, int buttons);

    void tick(int clocks) override;
    int quietClocks(bool listening) const override;
    bool send(uint8_t &v) override;
    void setLines(bool dtr, bool rts) override;
    uint8_t lines() const override { return powered_ ? 0x30 : 0; }

private:
    bool powered_ = false;
    int identifyDelay_ = 0;
    int dx_ = 0, dy_ = 0, buttons_ = 0, sentButtons_ = 0;
    std::deque<uint8_t> queue_;
};

// Records everything the machine sends, like a serial printer that never ends.
class SerialFile final : public SerialDevice {
public:
    explicit SerialFile(const std::filesystem::path &path) : out_(path, std::ios::binary | std::ios::app) {}
    bool isOpen() const { return out_.is_open(); }
    void receive(uint8_t v) override { out_.put(char(v)); out_.flush(); }
    uint8_t lines() const override { return 0xB0; }  // CTS, DSR and DCD: always ready

private:
    std::ofstream out_;
};

} // namespace fb

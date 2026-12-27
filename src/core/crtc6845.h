// Motorola MC6845 CRT controller, stepped one character clock at a time.
#pragma once

#include <array>
#include <cstdint>

namespace fb {

class Crtc6845 {
public:
    void reset() { *this = Crtc6845(); }

    void select(uint8_t v) { index_ = v & 0x1F; }
    uint8_t read() const;
    void write(uint8_t v);

    void tick();  // advance to the next character

    // Outputs for the current character.
    uint16_t address() const { return uint16_t((rowStart_ + hcc_) & 0x3FFF); }
    int rowScan() const { return ra_; }
    bool displayEnable() const { return hde_ && vde_; }
    bool hsync() const { return hsyncLeft_ > 0; }
    bool vsync() const { return vsyncLeft_ > 0; }
    bool cursor() const;
    unsigned fieldCount() const { return fields_; }

private:
    void nextLine();
    void enterRow();
    void startField();

    std::array<uint8_t, 18> reg_{};
    uint8_t index_ = 0;
    uint8_t hcc_ = 0;           // horizontal character counter
    uint8_t vcc_ = 0;           // vertical row counter
    uint8_t ra_ = 0;            // scanline within the row
    uint16_t rowStart_ = 0;
    int adjustLine_ = -1;       // >= 0 while in the vertical total adjust area
    int hsyncLeft_ = 0, vsyncLeft_ = 0;
    bool hde_ = true, vde_ = true;
    unsigned fields_ = 0;
};

} // namespace fb

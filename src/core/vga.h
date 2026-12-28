// IBM's VGA as an adapter card (the PS/2 Display Adapter), 256 KB, on a colour
// monitor: the EGA with readable registers, 256-colour modes and a palette of
// 262,144 colours, which analog lines carry to the monitor.
#pragma once

#include "ega.h"

namespace fb {

class Vga final : public Ega {
public:
    Vga();

    void reset() override;
    int memoryWaitStates() const override { return 1; }
    uint8_t ioRead(uint16_t port) override;
    void ioWrite(uint16_t port, uint8_t v) override;

private:
    Vertical vertical() const override;
    int horizontalTotal() const override { return crtc_[0] + 5; }
    int64_t dotClock() const override { return (misc_ >> 2 & 3) == 1 ? 28322000 : 25175000; }
    bool doubleScan() const override { return crtc_[9] & 0x80; }
    bool cursorLine() const override;
    int fontOffset(bool second) const override;
    uint16_t mapAddress(uint16_t counter, int rowScan) const override;
    uint8_t monitorColour(uint8_t palette) const override;
    bool eightBitPixels() const override { return gfx_[5] & 0x40; }
    void writeCrtc(uint8_t v) override;
    void splitStarts() override { panning_ = !(attr_[0x10] & 0x20); }
    void lineDrawn() override;
    void finishFrame() override;
    uint32_t readPlane(uint32_t at, int &plane) const override;
    uint32_t writePlanes(uint32_t at, int &planes) const override;

    uint8_t readDac();
    void writeDac(uint8_t v);

    std::array<uint8_t, 768> dac_{};      // red, green and blue, six bits each
    std::array<uint32_t, 256> colours_{};  // the same as 0xRRGGBB
    uint8_t dacMask_ = 0xFF;
    uint8_t dacIndex_ = 0;
    int dacPart_ = 0;                     // of the next access: red, green or blue
    bool dacReading_ = false;
    std::vector<uint32_t> rgb_;
};

} // namespace fb

// IBM Enhanced Graphics Adapter with 256 KB, on an Enhanced Color Display.
//
// The card has no built-in personality of its own: its ROM, which the machine
// maps at C0000, programs the registers below for every video mode.
#pragma once

#include "video.h"

#include <array>
#include <cstdint>
#include <vector>

namespace fb {

class Ega : public VideoCard {
public:
    Ega();

    void reset() override;
    void tick(int cpuClocks) override;
    int quietClocks() const override;

    bool decodesMemory(uint32_t addr) const override;
    uint8_t memRead(uint32_t addr) override;
    uint8_t memPeek(uint32_t addr) const override;
    void memWrite(uint32_t addr, uint8_t v) override;
    int memoryWaitStates() const override { return 3; }

    bool decodes(uint16_t port) const override;
    uint8_t ioRead(uint16_t port) override;
    void ioWrite(uint16_t port, uint8_t v) override;
    bool irq() const override { return irq_; }  // vertical retrace, on IRQ 2

    std::vector<std::vector<uint8_t>> textScreen() const override;

protected:
    static constexpr uint32_t kPlaneSize = 0x10000;

    // What a line number has to reach for things to happen.
    struct Vertical { int total, displayEnd, sync, syncLines, split; };

    // --- where the VGA differs ---------------------------------------------
    virtual Vertical vertical() const;
    virtual int horizontalTotal() const { return crtc_[0] + 2; }  // in characters
    virtual int64_t dotClock() const { return (misc_ >> 2 & 3) == 1 ? 16257000 : 14318181; }
    virtual bool doubleScan() const { return false; }
    virtual bool blanked() const { return !(attrIndex_ & 0x20); }  // the CPU owns the palette
    virtual bool cursorLine() const;
    virtual int fontOffset(bool second) const { return (second ? seq_[3] >> 2 & 3 : seq_[3] & 3) * 0x4000; }
    virtual bool doubleWords() const { return false; }  // four bytes to an address
    // What the monitor shows for a palette register's six lines.
    virtual uint8_t monitorColour(uint8_t palette) const;
    virtual bool eightBitPixels() const { return false; }
    virtual void writeCrtc(uint8_t v);
    virtual void splitStarts() {}
    virtual void lineDrawn() {}
    virtual void finishFrame();

    // Has to be called when anything that the picture depends on changes.
    void pictureChanged() { settled_ = 0; }
    bool frameSettled() const { return settled_ > kSettled; }

    uint16_t mapAddress(uint16_t counter, int rowScan, bool doubleWords) const;
    uint32_t windowOffset(uint32_t addr) const;
    // Which planes a processor access reaches, and where in them.
    virtual uint32_t readPlane(uint32_t at, int &plane) const;
    virtual uint32_t writePlanes(uint32_t at, int &planes) const;
    uint8_t readPlanes(uint32_t addr, std::array<uint8_t, 4> &latches) const;
    uint8_t readStatus();
    void nextLine();
    void renderLine();
    int characterDots() const { return seq_[1] & 1 ? 8 : 9; }
    int64_t characterCost() const;
    int columns() const { return crtc_[1] + 1; }

    std::vector<uint8_t> vram_;  // four planes, interleaved by byte
    std::array<uint8_t, 4> latch_{};

    std::array<uint8_t, 8> seq_{};
    std::array<uint8_t, 16> gfx_{};
    std::array<uint8_t, 32> crtc_{};
    std::array<uint8_t, 32> attr_{};
    uint8_t seqIndex_ = 0, gfxIndex_ = 0, crtcIndex_ = 0, attrIndex_ = 0;
    bool attrData_ = false;  // the next write to 3C0h is data, not an index
    uint8_t misc_ = 0, feature_ = 0;
    bool irq_ = false;

    int64_t phase_ = 0;
    int column_ = 0;         // character being scanned
    int line_ = 0;           // scan line within the field
    int rowScan_ = 0;        // line within the character row
    uint16_t rowStart_ = 0;  // address counter at the start of the row
    uint16_t startLatch_ = 0;
    bool active_ = false;    // the line is inside the displayed area
    bool secondScan_ = false;  // of two lines that show the same
    bool panning_ = true;    // off below a split screen, if the VGA is told so
    int syncLeft_ = 0;       // lines of vertical sync still to go
    unsigned fields_ = 0;
    // The fields since the last change. From the third on, all lines are what is in
    // the raster already, and one field later the frame is, too.
    static constexpr int kSettled = 3;
    int settled_ = 0;

    static constexpr int kMaxWidth = 1024, kMaxLines = 1024;
    std::vector<uint8_t> raster_;
    int width_ = 0, lines_ = 0;
};

} // namespace fb

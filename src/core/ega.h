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

class Ega final : public VideoCard {
public:
    Ega();

    void reset() override;
    void tick(int cpuClocks) override;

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

private:
    static constexpr uint32_t kPlaneSize = 0x10000;

    uint32_t windowOffset(uint32_t addr) const;
    uint8_t readPlanes(uint32_t addr, std::array<uint8_t, 4> &latches) const;
    void writeCrtc(uint8_t v);
    void nextLine();
    void renderLine();
    void finishFrame();
    uint16_t mapAddress(uint16_t counter, int rowScan) const;
    uint8_t monitorColour(uint8_t palette) const;
    int characterDots() const { return seq_[1] & 1 ? 8 : 9; }
    int columns() const { return crtc_[1] + 1; }
    // Nine-bit vertical registers keep their top bit in the overflow register.
    int vertical(int reg, int overflowBit) const { return crtc_[size_t(reg)] | (crtc_[7] >> overflowBit & 1) << 8; }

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
    int syncLeft_ = 0;       // lines of vertical sync still to go
    unsigned fields_ = 0;

    static constexpr int kMaxWidth = 1024, kMaxLines = 512;
    std::vector<uint8_t> raster_;
    int width_ = 0, lines_ = 0;
};

} // namespace fb

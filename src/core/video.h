// IBM Monochrome Display Adapter and Color/Graphics Adapter, plus a simple
// model of the attached monitor that assembles the beam into frames.
#pragma once

#include "crtc6845.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace fb {

// One completed field. CGA pixels are RGBI values (0-15); MDA pixels are
// intensity levels (0 off, 1 normal, 2 bright).
struct Frame {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels;
};

using FontRom = std::array<uint8_t, 8192>;  // IBM character ROM 5788005 layout

class VideoCard {
public:
    virtual ~VideoCard() = default;

    virtual void reset();
    void tick(int cpuClocks);

    virtual uint32_t memoryBase() const = 0;
    virtual uint8_t memRead(uint32_t offset) const = 0;
    virtual void memWrite(uint32_t offset, uint8_t v) = 0;
    virtual int memoryWaitStates() const { return 0; }

    virtual bool decodes(uint16_t port) const = 0;
    virtual uint8_t ioRead(uint16_t port) = 0;
    virtual void ioWrite(uint16_t port, uint8_t v) = 0;

    // Plain-text rendition of the text screen; empty in graphics modes.
    virtual std::vector<std::vector<uint8_t>> textScreen() const = 0;

    const Frame &frame() const { return frame_; }
    unsigned frameCount() const { return frameCount_; }

protected:
    // Raster window visible on the monitor, relative to hsync/vsync start.
    struct Window { int x, y, width, height; };
    VideoCard(Window window, int64_t dotClockHz);

    // Draws the character the CRTC is presenting; returns its width in dots.
    virtual int renderCharacter(uint8_t *out) = 0;
    virtual int characterDots() const = 0;

    uint8_t dotAtBeam() const { return lastDot_; }
    std::vector<std::vector<uint8_t>> readText(const uint8_t *vram, uint32_t mask, int columns) const;

    Crtc6845 crtc_;
    uint16_t startAddress_ = 0;

private:
    void finishFrame();

    static constexpr int kMaxWidth = 1024;
    static constexpr int kMaxLines = 400;

    Window window_;
    int64_t dotClock_;
    int64_t phase_ = 0;
    std::vector<uint8_t> raster_;
    int beamX_ = 0, beamY_ = 0;
    bool lastHsync_ = false, lastVsync_ = false;
    uint8_t lastDot_ = 0;
    Frame frame_;
    unsigned frameCount_ = 0;
};

class Mda final : public VideoCard {
public:
    explicit Mda(const FontRom &font);
    void reset() override;
    uint32_t memoryBase() const override { return 0xB0000; }
    uint8_t memRead(uint32_t offset) const override { return vram_[offset & 0xFFF]; }
    void memWrite(uint32_t offset, uint8_t v) override { vram_[offset & 0xFFF] = v; }
    bool decodes(uint16_t port) const override { return port >= 0x3B0 && port <= 0x3BF; }
    uint8_t ioRead(uint16_t port) override;
    void ioWrite(uint16_t port, uint8_t v) override;
    std::vector<std::vector<uint8_t>> textScreen() const override;

private:
    int renderCharacter(uint8_t *out) override;
    int characterDots() const override { return 9; }

    const FontRom &font_;
    std::array<uint8_t, 4096> vram_{};
    uint8_t mode_ = 0;
    uint8_t crtcStart_[2] = {};
    uint8_t crtcIndex_ = 0;
    uint8_t lptData_ = 0, lptControl_ = 0;  // the card's printer port
};

class Cga final : public VideoCard {
public:
    explicit Cga(const FontRom &font);
    void reset() override;
    uint32_t memoryBase() const override { return 0xB8000; }
    uint8_t memRead(uint32_t offset) const override { return vram_[offset & 0x3FFF]; }
    void memWrite(uint32_t offset, uint8_t v) override { vram_[offset & 0x3FFF] = v; }
    int memoryWaitStates() const override { return 4; }
    bool decodes(uint16_t port) const override { return port >= 0x3D0 && port <= 0x3DF; }
    uint8_t ioRead(uint16_t port) override;
    void ioWrite(uint16_t port, uint8_t v) override;
    std::vector<std::vector<uint8_t>> textScreen() const override;

private:
    int renderCharacter(uint8_t *out) override;
    int characterDots() const override { return mode_ & 0x01 ? 8 : 16; }

    const FontRom &font_;
    std::array<uint8_t, 16384> vram_{};
    uint8_t mode_ = 0, color_ = 0;
    uint8_t crtcStart_[2] = {};
    uint8_t crtcIndex_ = 0;
};

} // namespace fb

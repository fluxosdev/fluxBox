// The interface every display adapter implements, and IBM's two 6845 cards: the
// Monochrome Display Adapter and the Color/Graphics Adapter, plus a simple model
// of the attached monitor that assembles the beam into frames.
#pragma once

#include "crtc6845.h"
#include "quiet.h"

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace fb {

// One completed field. CGA pixels are RGBI values (0-15); MDA pixels are
// intensity levels (0 off, 1 normal, 2 bright); EGA pixels are the six colour
// lines of the monitor cable (rgbRGB, 0-63). A VGA's are in `rgb` instead, as
// 0xRRGGBB: its palette may change from line to line.
struct Frame {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels;
    std::vector<uint32_t> rgb;
};

using FontRom = std::array<uint8_t, 8192>;  // IBM character ROM 5788005 layout

// Eight dots at once: where `bits` has a 1, starting with bit 7, a byte of FFh.
inline uint64_t dotMask(unsigned bits)
{
    static constexpr std::array<uint64_t, 256> table = [] {
        std::array<uint64_t, 256> t{};
        for (unsigned v = 0; v < 256; ++v) {
            std::array<uint8_t, 8> dots{};
            for (unsigned i = 0; i < 8; ++i)
                dots[i] = v & (0x80u >> i) ? 0xFF : 0;
            t[v] = std::bit_cast<uint64_t>(dots);
        }
        return t;
    }();
    return table[bits & 0xFF];
}
constexpr uint64_t eightDots(uint8_t colour) { return colour * 0x0101010101010101u; }
inline void putDots(uint8_t *out, uint64_t dots) { std::memcpy(out, &dots, sizeof dots); }
inline void putDots(uint8_t *out, unsigned bits, uint8_t fg, uint8_t bg)
{
    const uint64_t mask = dotMask(bits);
    putDots(out, (eightDots(fg) & mask) | (eightDots(bg) & ~mask));
}

class VideoCard {
public:
    virtual ~VideoCard() = default;

    virtual void reset() = 0;
    virtual void tick(int cpuClocks) = 0;  // in 4.77 MHz system clocks
    virtual int quietClocks() const { return kQuiet; }  // see quiet.h

    // Addresses are physical; only ones that decodesMemory() accepts are passed on.
    virtual bool decodesMemory(uint32_t addr) const = 0;
    virtual uint8_t memRead(uint32_t addr) = 0;
    virtual uint8_t memPeek(uint32_t addr) const = 0;  // without side effects
    virtual void memWrite(uint32_t addr, uint8_t v) = 0;
    virtual int memoryWaitStates() const { return 0; }

    virtual bool decodes(uint16_t port) const = 0;
    virtual uint8_t ioRead(uint16_t port) = 0;
    virtual void ioWrite(uint16_t port, uint8_t v) = 0;
    virtual bool irq() const { return false; }

    // Plain-text rendition of the text screen; empty in graphics modes.
    virtual std::vector<std::vector<uint8_t>> textScreen() const = 0;

    const Frame &frame() const { return frame_; }
    unsigned frameCount() const { return frameCount_; }

protected:
    Frame frame_;
    unsigned frameCount_ = 0;
};

// An adapter built around the 6845.
class CrtcCard : public VideoCard {
public:
    void reset() override;
    uint8_t memRead(uint32_t addr) override { return memPeek(addr); }

protected:
    // Raster window visible on the monitor, relative to hsync/vsync start.
    struct Window { int x, y, width, height; };
    CrtcCard(Window window, int64_t dotClockHz);

    // The tick() of `card`, which has to have two functions: characterDots(), and
    // renderCharacter(out) to draw the character the CRTC is presenting that wide.
    template <typename Card> void scan(Card &card, int cpuClocks);

    // Has to be called when anything that the picture depends on changes.
    void pictureChanged() { settled_ = 0; }
    void store(uint8_t &cell, uint8_t v)
    {
        if (cell != v)
            pictureChanged();
        cell = v;
    }

    uint8_t dotAtBeam() const { return lastDot_; }
    std::vector<std::vector<uint8_t>> readText(const uint8_t *vram, uint32_t mask, int columns) const;

    Crtc6845 crtc_;
    uint16_t startAddress_ = 0;

private:
    void finishFrame(bool vsync);

    static constexpr int kMaxWidth = 1024;
    static constexpr int kMaxLines = 400;

    Window window_;
    int64_t dotClock_;
    int64_t phase_ = 0;
    std::vector<uint8_t> raster_;
    int beamX_ = 0, beamY_ = 0;
    bool lastHsync_ = false, lastVsync_ = false;
    uint8_t lastDot_ = 0;
    // The frames since the last change. A few later the CRTC repeats itself exactly,
    // and the raster already has what would be drawn.
    static constexpr int kSettled = 4;
    int settled_ = 0;
    unsigned blinkField_ = 0;
};

class Mda final : public CrtcCard {
public:
    explicit Mda(const FontRom &font);
    void reset() override;
    void tick(int cpuClocks) override;
    bool decodesMemory(uint32_t addr) const override { return (addr & 0xF8000) == 0xB0000; }
    uint8_t memPeek(uint32_t addr) const override { return vram_[addr & 0xFFF]; }
    void memWrite(uint32_t addr, uint8_t v) override { store(vram_[addr & 0xFFF], v); }
    bool decodes(uint16_t port) const override { return port >= 0x3B0 && port <= 0x3BF; }
    uint8_t ioRead(uint16_t port) override;
    void ioWrite(uint16_t port, uint8_t v) override;
    std::vector<std::vector<uint8_t>> textScreen() const override;

private:
    friend class CrtcCard;
    void renderCharacter(uint8_t *out);
    int characterDots() const { return 9; }

    const FontRom &font_;
    std::array<uint8_t, 4096> vram_{};
    uint8_t mode_ = 0;
    uint8_t crtcStart_[2] = {};
    uint8_t crtcIndex_ = 0;
    uint8_t lptData_ = 0, lptControl_ = 0;  // the card's printer port
};

class Cga final : public CrtcCard {
public:
    explicit Cga(const FontRom &font);
    void reset() override;
    void tick(int cpuClocks) override;
    bool decodesMemory(uint32_t addr) const override { return (addr & 0xF8000) == 0xB8000; }
    uint8_t memPeek(uint32_t addr) const override { return vram_[addr & 0x3FFF]; }
    void memWrite(uint32_t addr, uint8_t v) override { store(vram_[addr & 0x3FFF], v); }
    int memoryWaitStates() const override { return 4; }
    bool decodes(uint16_t port) const override { return port >= 0x3D0 && port <= 0x3DF; }
    uint8_t ioRead(uint16_t port) override;
    void ioWrite(uint16_t port, uint8_t v) override;
    std::vector<std::vector<uint8_t>> textScreen() const override;

private:
    friend class CrtcCard;
    void renderCharacter(uint8_t *out);
    int characterDots() const { return mode_ & 0x01 ? 8 : 16; }

    const FontRom &font_;
    std::array<uint8_t, 16384> vram_{};
    uint8_t mode_ = 0, color_ = 0;
    uint8_t crtcStart_[2] = {};
    uint8_t crtcIndex_ = 0;
};

} // namespace fb

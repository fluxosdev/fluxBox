#include "vga.h"

#include <algorithm>

namespace fb {

Vga::Vga() : rgb_(size_t(kMaxWidth) * kMaxLines)
{
    frame_.width = 720;
    frame_.height = 400;
    frame_.pixels.clear();
    frame_.rgb.assign(720 * 400, 0);
    reset();
}

void Vga::reset()
{
    Ega::reset();
    dac_ = {};
    colours_ = {};
    dacMask_ = 0xFF;
    dacIndex_ = 0;
    dacPart_ = 0;
    dacReading_ = false;
}

// ---------------------------------------------------------------------------
// Display memory
// ---------------------------------------------------------------------------

// "Chain 4" spreads consecutive bytes over the four planes, which makes the 256
// colour mode look like plain memory.
uint32_t Vga::readPlane(uint32_t at, int &plane) const
{
    if (!(seq_[4] & 0x08))
        return Ega::readPlane(at, plane);
    plane = int(at & 3);
    return at & ~3u;
}

uint32_t Vga::writePlanes(uint32_t at, int &planes) const
{
    if (!(seq_[4] & 0x08))
        return Ega::writePlanes(at, planes);
    planes &= 1 << (at & 3);
    return at & ~3u;
}

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------

uint8_t Vga::readDac()
{
    const uint8_t v = dac_[size_t(dacIndex_) * 3 + size_t(dacPart_)];
    if (++dacPart_ == 3) {
        dacPart_ = 0;
        ++dacIndex_;
    }
    return v;
}

void Vga::writeDac(uint8_t v)
{
    uint8_t *const entry = &dac_[size_t(dacIndex_) * 3];
    entry[dacPart_] = v & 0x3F;
    if (++dacPart_ < 3)
        return;
    uint32_t colour = 0;
    for (int i = 0; i < 3; ++i)
        colour = colour << 8 | uint32_t(entry[i] << 2 | entry[i] >> 4);
    colours_[dacIndex_++] = colour;
    dacPart_ = 0;
}

uint8_t Vga::ioRead(uint16_t port)
{
    switch (port) {
    case 0x3C0: return attrIndex_;
    case 0x3C1: return attr_[attrIndex_ & 0x1F];
    case 0x3C2: {
        // A comparator on the colour lines, which a connected monitor loads: only
        // a bright colour gets past it. That is how a BIOS finds the monitor.
        const bool bright = dac_[0] + dac_[1] + dac_[2] >= 0x4E;
        return uint8_t((bright ? 0 : 0x10) | (irq_ ? 0x80 : 0));
    }
    case 0x3C4: return seqIndex_;
    case 0x3C5: return seq_[seqIndex_];
    case 0x3C6: return dacMask_;
    case 0x3C7: return dacReading_ ? 3 : 0;
    case 0x3C8: return dacIndex_;
    case 0x3C9: return readDac();
    case 0x3CA: return feature_;
    case 0x3CC: return misc_;
    case 0x3CE: return gfxIndex_;
    case 0x3CF: return gfx_[gfxIndex_];
    }
    if (port >= 0x3C0 && port < 0x3D0)
        return 0xFF;
    const int reg = port & 0x0F;
    if (reg < 8)
        return reg & 1 ? crtc_[crtcIndex_] : crtcIndex_;
    return reg == 0x0A ? readStatus() : 0xFF;
}

void Vga::ioWrite(uint16_t port, uint8_t v)
{
    switch (port) {
    case 0x3C6: dacMask_ = v; return;
    case 0x3C7: case 0x3C8:
        dacReading_ = port == 0x3C7;
        dacIndex_ = v;
        dacPart_ = 0;
        return;
    case 0x3C9: writeDac(v); return;
    default: Ega::ioWrite(port, v);
    }
}

void Vga::writeCrtc(uint8_t v)
{
    // A lock keeps programs made for other monitors away from the timing; one bit
    // of the split screen's position is excepted.
    if (crtcIndex_ < 8 && (crtc_[0x11] & 0x80)) {
        if (crtcIndex_ == 7)
            crtc_[7] = uint8_t((crtc_[7] & ~0x10) | (v & 0x10));
        return;
    }
    Ega::writeCrtc(v);
}

// ---------------------------------------------------------------------------
// Scanning
// ---------------------------------------------------------------------------

Ega::Vertical Vga::vertical() const
{
    auto reg = [this](size_t r, int bit8, int bit9) {
        return crtc_[r] | (crtc_[7] >> bit8 & 1) << 8 | (crtc_[7] >> bit9 & 1) << 9;
    };
    const int split = crtc_[0x18] | (crtc_[7] >> 4 & 1) << 8 | (crtc_[9] >> 6 & 1) << 9;
    return {std::max(1, reg(0x06, 0, 5)) + 2, reg(0x12, 1, 6), reg(0x10, 2, 7),
            ((crtc_[0x11] - crtc_[0x10] - 1) & 0x0F) + 1, split};
}

bool Vga::cursorLine() const
{
    return !(crtc_[0x0A] & 0x20) && rowScan_ >= (crtc_[0x0A] & 0x1F) && rowScan_ <= (crtc_[0x0B] & 0x1F);
}

// Eight fonts: the four of the EGA, and one after each.
int Vga::fontOffset(bool second) const
{
    const int extra = seq_[3] >> (second ? 5 : 4) & 1;
    return Ega::fontOffset(second) + extra * 0x2000;
}

uint16_t Vga::mapAddress(uint16_t counter, int rowScan) const
{
    if (crtc_[0x14] & 0x40)
        return uint16_t(counter << 2 | counter >> 14);
    return Ega::mapAddress(counter, rowScan);
}

// An entry in the DAC, rather than a colour. The colour select register gives
// the top bits.
uint8_t Vga::monitorColour(uint8_t v) const
{
    const uint8_t select = attr_[0x14];
    if (attr_[0x10] & 0x80)
        v = uint8_t((v & 0x0F) | (select & 0x03) << 4);
    return uint8_t((v & 0x3F) | (select & 0x0C) << 4);
}

void Vga::lineDrawn()
{
    const size_t at = size_t(line_) * kMaxWidth;
    // "Screen off" reaches only the monitor: IBM's ROM tests the colour lines behind it.
    if (seq_[1] & 0x20) {
        std::fill_n(&rgb_[at], width_, 0u);
        return;
    }
    for (int x = 0; x < width_; ++x)
        rgb_[at + size_t(x)] = colours_[raster_[at + size_t(x)] & dacMask_];
}

void Vga::finishFrame()
{
    if (width_ > 0 && lines_ > 0) {
        frame_.width = width_;
        frame_.height = lines_;
        frame_.rgb.resize(size_t(width_) * size_t(lines_));
        for (int y = 0; y < lines_; ++y)
            std::copy_n(&rgb_[size_t(y) * kMaxWidth], width_, &frame_.rgb[size_t(y) * size_t(width_)]);
    }
    lines_ = 0;
    ++frameCount_;
}

} // namespace fb

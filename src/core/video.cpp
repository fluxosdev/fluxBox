#include "video.h"

#include <algorithm>

namespace fb {

namespace {
constexpr int64_t kCpuHz = 4772727;
}

// ---------------------------------------------------------------------------
// Common beam handling
// ---------------------------------------------------------------------------

CrtcCard::CrtcCard(Window window, int64_t dotClockHz)
    : window_(window), dotClock_(dotClockHz), raster_(size_t(kMaxWidth) * kMaxLines, 0)
{
    frame_.width = window.width;
    frame_.height = window.height;
    frame_.pixels.assign(size_t(window.width) * size_t(window.height), 0);
}

void CrtcCard::reset()
{
    crtc_.reset();
    std::fill(raster_.begin(), raster_.end(), uint8_t(0));
    beamX_ = beamY_ = 0;
    lastHsync_ = lastVsync_ = false;
    settled_ = 0;
}

template <typename Card> void CrtcCard::scan(Card &card, int cpuClocks)
{
    phase_ += cpuClocks * dotClock_;
    const int n = card.characterDots();
    const int64_t charCost = n * kCpuHz;
    uint8_t dots[16];
    bool skipped = false;
    while (phase_ >= charCost) {
        if (settled_ >= kSettled) {
            const int quiet = crtc_.quietCharacters();
            if (quiet > 0) {
                const int count = int(std::min<int64_t>(phase_ / charCost, quiet));
                phase_ -= count * charCost;
                crtc_.skip(count);
                beamX_ += std::min(count, (kMaxWidth - beamX_) / n) * n;
                skipped = true;
                continue;
            }
        }
        phase_ -= charCost;
        crtc_.tick();

        const bool hsync = crtc_.hsync(), vsync = crtc_.vsync();
        if (vsync && !lastVsync_)
            finishFrame(true);
        if ((crtc_.fieldCount() ^ blinkField_) & 0x18) {  // the cursor or text blinks
            blinkField_ = crtc_.fieldCount();
            settled_ = std::min(settled_, kSettled - 2);
        }
        if (hsync && !lastHsync_) {
            if (beamX_ < kMaxWidth && settled_ < kSettled)
                std::fill_n(&raster_[size_t(beamY_) * kMaxWidth + size_t(beamX_)],
                            kMaxWidth - beamX_, uint8_t(0));
            beamX_ = 0;
            if (++beamY_ >= kMaxLines)
                finishFrame(false);  // no vertical sync: free-running monitor
        }
        lastHsync_ = hsync;
        lastVsync_ = vsync;

        const bool room = beamX_ + n <= kMaxWidth;
        if (settled_ < kSettled) {
            uint8_t *const out = room ? &raster_[size_t(beamY_) * kMaxWidth + size_t(beamX_)] : dots;
            card.renderCharacter(out);
            lastDot_ = out[0];
            skipped = false;
        } else {
            skipped = true;
        }
        if (room)
            beamX_ += n;
    }
    if (skipped) {
        card.renderCharacter(dots);
        lastDot_ = dots[0];
    }
}

void Mda::tick(int cpuClocks) { scan(*this, cpuClocks); }
void Cga::tick(int cpuClocks) { scan(*this, cpuClocks); }

void CrtcCard::finishFrame(bool vsync)
{
    if (settled_ < kSettled)
        for (int y = 0; y < window_.height; ++y)
            std::copy_n(&raster_[size_t(y + window_.y) * kMaxWidth + size_t(window_.x)], window_.width,
                        &frame_.pixels[size_t(y) * size_t(window_.width)]);
    settled_ = vsync ? std::min(settled_ + 1, kSettled) : 0;
    beamY_ = 0;
    ++frameCount_;
}

std::vector<std::vector<uint8_t>> CrtcCard::readText(const uint8_t *vram, uint32_t mask,
                                                      int columns) const
{
    std::vector<std::vector<uint8_t>> rows(25);
    uint32_t addr = uint32_t(startAddress_) * 2;
    for (auto &row : rows)
        for (int x = 0; x < columns; ++x, addr += 2)
            row.push_back(vram[addr & mask]);
    return rows;
}

// ---------------------------------------------------------------------------
// MDA: 80x25 text, 9x14 characters, 16.257 MHz dot clock
// ---------------------------------------------------------------------------

Mda::Mda(const FontRom &font) : CrtcCard({144, 20, 720, 350}, 16257000), font_(font) {}

void Mda::reset()
{
    CrtcCard::reset();
    mode_ = 0;
    lptData_ = lptControl_ = 0;
}

uint8_t Mda::ioRead(uint16_t port)
{
    if (port < 0x3B8)
        return port & 1 ? crtc_.read() : 0xFF;
    switch (port) {
    case 0x3BA: return uint8_t(0xF0 | (crtc_.hsync() ? 0x01 : 0) | (dotAtBeam() ? 0x08 : 0));
    case 0x3BC: return lptData_;
    case 0x3BD: return 0x7F;  // no printer attached
    case 0x3BE: return uint8_t(0xE0 | lptControl_);
    }
    return 0xFF;
}

void Mda::ioWrite(uint16_t port, uint8_t v)
{
    pictureChanged();
    if (port < 0x3B8) {
        if (!(port & 1)) {
            crtcIndex_ = v & 0x1F;
            crtc_.select(v);
        } else {
            crtc_.write(v);
            if (crtcIndex_ == 12 || crtcIndex_ == 13) {
                crtcStart_[crtcIndex_ - 12] = v;
                startAddress_ = uint16_t(crtcStart_[0] << 8 | crtcStart_[1]);
            }
        }
        return;
    }
    switch (port) {
    case 0x3B8: mode_ = v; break;
    case 0x3BC: lptData_ = v; break;
    case 0x3BE: lptControl_ = v & 0x1F; break;
    }
}

inline void Mda::renderCharacter(uint8_t *out)
{
    if (!crtc_.displayEnable() || !(mode_ & 0x08)) {
        putDots(out, 0);
        out[8] = 0;
        return;
    }

    const uint32_t addr = uint32_t(crtc_.address()) * 2;
    const uint8_t ch = vram_[addr & 0xFFF];
    const uint8_t attr = vram_[(addr + 1) & 0xFFF];
    const int line = crtc_.rowScan();

    // Rows 0-7 of all glyphs come first in the ROM, then rows 8-13.
    unsigned bits = 0;
    if (line < 14)
        bits = font_[size_t((line & 8 ? 0x800 : 0) + ch * 8 + (line & 7))];
    bits <<= 1;
    if ((ch & 0xE0) == 0xC0)  // line-drawing characters extend into column 9
        bits |= (bits >> 1) & 1;

    uint8_t fg = attr & 0x08 ? 2 : 1, bg = 0;
    const bool blinkEnabled = mode_ & 0x20;
    if ((attr & 0x77) == 0) {
        fg = 0;
    } else if ((attr & 0x77) == 0x70) {
        fg = 0;
        bg = 1;
    }
    if (!blinkEnabled && (attr & 0x80))
        bg = bg ? 2 : 1;
    if ((attr & 0x07) == 1 && line == 12)
        bits = 0x1FF;
    if (blinkEnabled && (attr & 0x80) && (crtc_.fieldCount() & 0x10))
        bits = 0;
    if (crtc_.cursor() && (crtc_.fieldCount() & 0x08)) {
        bits = 0x1FF;
        if (!fg && !bg)
            fg = 1;
    }
    putDots(out, bits >> 1, fg, bg);
    out[8] = bits & 1 ? fg : bg;
}

std::vector<std::vector<uint8_t>> Mda::textScreen() const
{
    return readText(vram_.data(), 0xFFF, 80);
}

// ---------------------------------------------------------------------------
// CGA: 14.318 MHz dot clock, 640x200 plus overscan border
// ---------------------------------------------------------------------------

Cga::Cga(const FontRom &font)
    : CrtcCard({192 - 32, 38 - 20, 640 + 64, 200 + 40}, kCpuHz * 3), font_(font)
{
}

void Cga::reset()
{
    CrtcCard::reset();
    mode_ = color_ = 0;
}

uint8_t Cga::ioRead(uint16_t port)
{
    if (port < 0x3D8)
        return port & 1 ? crtc_.read() : 0xFF;
    if (port == 0x3DA)
        return uint8_t(0xF4 | (crtc_.displayEnable() ? 0 : 0x01) | (crtc_.vsync() ? 0x08 : 0));
    return 0xFF;
}

void Cga::ioWrite(uint16_t port, uint8_t v)
{
    pictureChanged();
    if (port < 0x3D8) {
        if (!(port & 1)) {
            crtcIndex_ = v & 0x1F;
            crtc_.select(v);
        } else {
            crtc_.write(v);
            if (crtcIndex_ == 12 || crtcIndex_ == 13) {
                crtcStart_[crtcIndex_ - 12] = v;
                startAddress_ = uint16_t(crtcStart_[0] << 8 | crtcStart_[1]);
            }
        }
    } else if (port == 0x3D8) {
        mode_ = v & 0x3F;
    } else if (port == 0x3D9) {
        color_ = v & 0x3F;
    }
}

inline void Cga::renderCharacter(uint8_t *out)
{
    const int dots = characterDots();
    const bool graphics = mode_ & 0x02, hires = mode_ & 0x10;
    auto fill = [out, dots](uint8_t colour) {
        putDots(out, eightDots(colour));
        if (dots == 16)
            putDots(out + 8, eightDots(colour));
    };

    if (!crtc_.displayEnable()) {
        const bool blank = crtc_.hsync() || crtc_.vsync() || (graphics && hires);
        fill(blank ? 0 : color_ & 0x0F);
        return;
    }
    if (!(mode_ & 0x08)) {
        fill(0);
        return;
    }

    const uint32_t base = uint32_t(crtc_.address()) * 2;
    const int line = crtc_.rowScan();

    if (!graphics) {
        const uint8_t ch = vram_[base & 0x3FFF];
        const uint8_t attr = vram_[(base + 1) & 0x3FFF];
        unsigned bits = font_[size_t(0x1800 + ch * 8 + (line & 7))];
        uint8_t fg = attr & 0x0F, bg = attr >> 4;
        if (mode_ & 0x20) {
            bg &= 7;
            if ((attr & 0x80) && (crtc_.fieldCount() & 0x10))
                bits = 0;
        }
        if (crtc_.cursor() && (crtc_.fieldCount() & 0x08))
            bits = 0xFF;
        if (dots == 8) {
            putDots(out, bits, fg, bg);
            return;
        }
        for (int i = 0; i < 16; ++i)
            out[i] = bits & (0x80u >> (i >> 1)) ? fg : bg;
        return;
    }

    const uint32_t addr = (base & 0x1FFF) | (line & 1 ? 0x2000u : 0u);
    const unsigned bits = unsigned(vram_[addr] << 8 | vram_[addr | 1]);
    if (hires) {
        const uint8_t fg = color_ & 0x0F;
        putDots(out, bits >> 8, fg, 0);
        if (dots == 16)
            putDots(out + 8, bits, fg, 0);
        return;
    }
    // Colours 1-3: green/red/brown, cyan/magenta/white, or (with the B/W bit
    // on an RGB monitor) cyan/red/white; bit 4 selects the bright versions.
    static const uint8_t palettes[3][4] = {{0, 2, 4, 6}, {0, 3, 5, 7}, {0, 3, 4, 7}};
    const uint8_t *palette = palettes[mode_ & 0x04 ? 2 : color_ & 0x20 ? 1 : 0];
    const uint8_t bright = color_ & 0x10 ? 8 : 0;
    for (int i = 0; i < dots; ++i) {
        const unsigned px = (bits >> (14 - (i & ~1))) & 3;
        out[i] = px ? uint8_t(palette[px] | bright) : uint8_t(color_ & 0x0F);
    }
}

std::vector<std::vector<uint8_t>> Cga::textScreen() const
{
    if (mode_ & 0x02)
        return {};
    return readText(vram_.data(), 0x3FFF, mode_ & 0x01 ? 80 : 40);
}

} // namespace fb

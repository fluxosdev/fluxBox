#include "ega.h"

#include <algorithm>
#include <bit>

namespace fb {

namespace {
constexpr int64_t kSystemHz = 4772727;

// Configuration switches: Enhanced Color Display as the primary monitor, with
// text drawn in the 350-line font. Read one at a time, most significant first.
constexpr uint8_t kSwitches = 0x09;
} // namespace

Ega::Ega() : vram_(kPlaneSize * 4), raster_(size_t(kMaxWidth) * kMaxLines)
{
    frame_.width = 640;
    frame_.height = 350;
    frame_.pixels.assign(640 * 350, 0);
    reset();
}

void Ega::reset()
{
    std::fill(vram_.begin(), vram_.end(), uint8_t(0));
    latch_ = {};
    seq_ = {};
    gfx_ = {};
    crtc_ = {};
    attr_ = {};
    seqIndex_ = gfxIndex_ = crtcIndex_ = attrIndex_ = 0;
    attrData_ = false;
    misc_ = feature_ = 0;
    irq_ = active_ = secondScan_ = false;
    panning_ = true;
    phase_ = 0;
    column_ = line_ = rowScan_ = syncLeft_ = width_ = lines_ = 0;
    rowStart_ = startLatch_ = 0;
    settled_ = 0;
}

// ---------------------------------------------------------------------------
// Display memory
// ---------------------------------------------------------------------------

bool Ega::decodesMemory(uint32_t addr) const
{
    if (!(misc_ & 0x02))
        return false;
    switch (gfx_[6] >> 2 & 3) {
    case 0: return addr >= 0xA0000 && addr < 0xC0000;
    case 1: return addr >= 0xA0000 && addr < 0xB0000;
    case 2: return addr >= 0xB0000 && addr < 0xB8000;
    default: return addr >= 0xB8000 && addr < 0xC0000;
    }
}

uint32_t Ega::windowOffset(uint32_t addr) const
{
    return (gfx_[6] >> 2 & 3) < 2 ? addr & 0xFFFF : addr & 0x7FFF;
}

uint32_t Ega::readPlane(uint32_t at, int &plane) const
{
    if (!(gfx_[5] & 0x10))
        return at;
    plane = (plane & 2) | int(at & 1);  // odd/even: the low address bit picks the plane
    return at & ~1u;
}

uint32_t Ega::writePlanes(uint32_t at, int &planes) const
{
    if (seq_[4] & 0x04)
        return at;
    planes &= at & 1 ? 0x0A : 0x05;
    return at & ~1u;
}

uint8_t Ega::readPlanes(uint32_t addr, std::array<uint8_t, 4> &latches) const
{
    int plane = gfx_[4] & 3;
    const uint32_t at = readPlane(windowOffset(addr), plane);
    std::copy_n(&vram_[at * 4], 4, latches.begin());
    if (!(gfx_[5] & 0x08))
        return latches[size_t(plane)];
    uint8_t differs = 0;
    for (size_t p = 0; p < 4; ++p)
        if (gfx_[7] >> p & 1)
            differs |= uint8_t(latches[p] ^ (gfx_[2] >> p & 1 ? 0xFF : 0));
    return uint8_t(~differs);
}

uint8_t Ega::memRead(uint32_t addr) { return readPlanes(addr, latch_); }

uint8_t Ega::memPeek(uint32_t addr) const
{
    std::array<uint8_t, 4> ignored;
    return readPlanes(addr, ignored);
}

void Ega::memWrite(uint32_t addr, uint8_t v)
{
    int planes = seq_[2] & 0x0F;
    const uint32_t at = writePlanes(windowOffset(addr), planes);
    const int mode = gfx_[5] & 3;
    const uint8_t rotated = std::rotr(v, gfx_[3] & 7);
    // Mode 3, which only the VGA has, turns the data into another mask.
    const uint8_t mask = mode == 3 ? gfx_[8] & rotated : gfx_[8];
    for (size_t p = 0; p < 4; ++p) {
        if (!(planes >> p & 1))
            continue;
        uint8_t &cell = vram_[at * 4 + p];
        const uint8_t before = cell;
        if (mode == 1) {
            cell = latch_[p];
            if (cell != before)
                pictureChanged();
            continue;
        }
        uint8_t data = rotated;
        if (mode == 2)
            data = v >> p & 1 ? 0xFF : 0;
        else if (mode == 3)
            data = gfx_[0] >> p & 1 ? 0xFF : 0;
        else if (gfx_[1] >> p & 1)
            data = gfx_[0] >> p & 1 ? 0xFF : 0;
        switch (gfx_[3] >> 3 & 3) {
        case 1: data &= latch_[p]; break;
        case 2: data |= latch_[p]; break;
        case 3: data ^= latch_[p]; break;
        }
        cell = uint8_t((data & mask) | (latch_[p] & ~mask));
        if (cell != before)
            pictureChanged();
    }
}

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------

bool Ega::decodes(uint16_t port) const
{
    if (port >= 0x3C0 && port <= 0x3CF)
        return true;
    // The CRT controller answers where a CGA's or an MDA's would.
    return misc_ & 0x01 ? port >= 0x3D0 && port <= 0x3DF : port >= 0x3B0 && port <= 0x3BB;
}

uint8_t Ega::ioRead(uint16_t port)
{
    if (port == 0x3C2) {
        const int sense = 3 - (misc_ >> 2 & 3);
        return uint8_t((kSwitches >> sense & 1 ? 0x10 : 0) | 0x60 | (irq_ ? 0x80 : 0));
    }
    if (port < 0x3D0 && port >= 0x3C0)
        return 0xFF;  // the other registers are write-only
    const int reg = port & 0x0F;
    if (reg < 8)
        return (reg & 1) && crtcIndex_ >= 0x0C && crtcIndex_ <= 0x0F ? crtc_[crtcIndex_] : 0xFF;
    return reg == 0x0A ? readStatus() : 0xFF;
}

uint8_t Ega::readStatus()
{
    attrData_ = false;
    const bool display = active_ && column_ < columns();
    // Two of the colour lines are fed back for the card's self-test.
    uint8_t dot = attr_[0x11] & 0x3F;
    if (display)
        dot = raster_[size_t(line_) * kMaxWidth + size_t(std::min(column_ * characterDots(), kMaxWidth - 1))];
    static const int lines[4][2] = {{0, 2}, {4, 5}, {1, 3}, {6, 7}};
    const int *pair = lines[attr_[0x12] >> 4 & 3];
    return uint8_t((display ? 0 : 0x01) | (syncLeft_ ? 0x08 : 0) | (dot >> pair[0] & 1) << 4 | (dot >> pair[1] & 1) << 5);
}

void Ega::ioWrite(uint16_t port, uint8_t v)
{
    pictureChanged();
    switch (port) {
    case 0x3C0: case 0x3C1:
        if (attrData_)
            attr_[attrIndex_ & 0x1F] = v;
        else
            attrIndex_ = v & 0x3F;
        attrData_ = !attrData_;
        return;
    case 0x3C2: misc_ = v; return;
    case 0x3C4: seqIndex_ = v & 0x07; return;
    case 0x3C5: seq_[seqIndex_] = v; return;
    case 0x3CE: gfxIndex_ = v & 0x0F; return;
    case 0x3CF: gfx_[gfxIndex_] = v; return;
    }
    if (port < 0x3D0 && port >= 0x3C0)
        return;
    const int reg = port & 0x0F;
    if (reg < 8) {
        if (reg & 1)
            writeCrtc(v);
        else
            crtcIndex_ = v & 0x1F;
    } else if (reg == 0x0A) {
        feature_ = v;
    }
}

void Ega::writeCrtc(uint8_t v)
{
    crtc_[crtcIndex_] = v;
    if (crtcIndex_ == 0x11 && !(v & 0x10))
        irq_ = false;
}

// ---------------------------------------------------------------------------
// Scanning
// ---------------------------------------------------------------------------

// What phase_ grows by during a character.
int64_t Ega::characterCost() const { return characterDots() * (seq_[1] & 0x08 ? 2 : 1) * kSystemHz; }

void Ega::tick(int clocks)
{
    phase_ += clocks * dotClock();
    const int64_t cost = characterCost();
    if (phase_ < cost)
        return;
    int64_t characters = phase_ / cost;
    phase_ %= cost;
    const int total = horizontalTotal();
    while (characters > 0) {
        const int left = std::max(1, total - column_);  // on this line
        if (characters < left) {
            column_ += int(characters);
            return;
        }
        characters -= left;
        column_ = 0;
        nextLine();
    }
}

int Ega::quietClocks() const
{
    if (irq_ || (crtc_[0x11] & 0x30) != 0x10)
        return kQuiet;
    // The interrupt comes at the start of a line. It is enough to look at every one.
    const int64_t left = std::max(1, horizontalTotal() - column_) * characterCost() - phase_;
    return quietFor(left / dotClock());
}

Ega::Vertical Ega::vertical() const
{
    // Nine-bit registers keep their top bit in the overflow register.
    auto reg = [this](size_t r, int overflowBit) { return crtc_[r] | (crtc_[7] >> overflowBit & 1) << 8; };
    return {std::max(1, reg(0x06, 0)) + 2, reg(0x12, 1), reg(0x10, 2), ((crtc_[0x11] - crtc_[0x10]) & 0x0F) + 1, reg(0x18, 4)};
}

void Ega::nextLine()
{
    const Vertical v = vertical();
    if (syncLeft_ > 0)
        --syncLeft_;

    if (line_ == v.split) {  // split screen: the rest comes from address 0
        rowStart_ = 0;
        rowScan_ = 0;
        secondScan_ = false;
        splitStarts();
    } else if (doubleScan() && !secondScan_) {
        secondScan_ = true;
    } else if (rowScan_ == (crtc_[9] & 0x1F)) {
        rowScan_ = 0;
        rowStart_ = uint16_t(rowStart_ + crtc_[0x13] * 2);
        secondScan_ = false;
    } else {
        rowScan_ = (rowScan_ + 1) & 0x1F;
        secondScan_ = false;
    }

    if (++line_ >= v.total) {
        line_ = 0;
        ++fields_;
        settled_ = std::min(settled_ + 1, kSettled + 1);
        if ((fields_ ^ (fields_ - 1)) & 0x18)  // the cursor or text blinks
            settled_ = std::min(settled_, kSettled - 1);
        secondScan_ = false;
        panning_ = true;
        rowScan_ = crtc_[8] & 0x1F;
        rowStart_ = startLatch_;
    }
    if (line_ == v.sync) {
        startLatch_ = uint16_t(crtc_[0x0C] << 8 | crtc_[0x0D]);
        syncLeft_ = v.syncLines;
        if ((crtc_[0x11] & 0x30) == 0x10)
            irq_ = true;
        finishFrame();
    }
    active_ = line_ <= v.displayEnd && line_ < kMaxLines;
    if (active_ && settled_ < kSettled)
        renderLine();
    else if (active_)
        lines_ = std::max(lines_, line_ + 1);
}

inline uint16_t Ega::mapAddress(uint16_t counter, int rowScan, bool doubleWords) const
{
    if (doubleWords)
        return uint16_t(counter << 2 | counter >> 14);
    const uint8_t mode = crtc_[0x17];
    unsigned a = counter;
    if (!(mode & 0x40))  // word mode: the counter's top bit wraps round to bit 0
        a = a << 1 | (a >> (mode & 0x20 ? 15 : 13) & 1);
    if (!(mode & 0x01))  // CGA-style banks for alternate scan lines
        a = (a & ~0x2000u) | unsigned(rowScan & 1) << 13;
    if (!(mode & 0x02))
        a = (a & ~0x4000u) | unsigned(rowScan & 2) << 13;
    return uint16_t(a);
}

uint8_t Ega::monitorColour(uint8_t v) const
{
    v &= 0x3F;
    if (misc_ & 0x80)
        return v;
    // 200-line modes: the display falls back to a CGA monitor's four lines, with
    // intensity on what is otherwise secondary green.
    if ((v & 0x17) == 0x06)
        return 0x14;  // brown
    return uint8_t((v & 7) | (v & 0x10 ? 0x38 : 0));
}

bool Ega::cursorLine() const
{
    const int start = crtc_[0x0A] & 0x1F, end = crtc_[0x0B] & 0x1F;
    return start <= end ? rowScan_ >= start && rowScan_ <= end : rowScan_ >= start || rowScan_ <= end;
}

void Ega::renderLine()
{
    uint8_t *const row = &raster_[size_t(line_) * kMaxWidth];
    const int dots = characterDots();
    const int count = std::min(columns(), kMaxWidth / dots - 1);
    const bool eightBit = eightBitPixels();
    width_ = eightBit ? count * 4 : count * dots;
    lines_ = std::max(lines_, line_ + 1);
    if (blanked()) {
        std::fill_n(row, width_, monitorColour(attr_[0x11]));
        lineDrawn();
        return;
    }

    uint8_t palette[16];
    for (size_t i = 0; i < 16; ++i)
        palette[i] = monitorColour(attr_[i & attr_[0x12] & 0x0F]);

    const uint8_t mode = attr_[0x10];
    const bool graphics = mode & 0x01, blinkEnabled = mode & 0x08;
    const bool blinkOff = fields_ & 0x10, cursorOn = fields_ & 0x08;
    const uint16_t cursorAt = uint16_t(crtc_[0x0E] << 8 | crtc_[0x0F]);
    const bool cursorHere = cursorOn && cursorLine();
    const int fonts[2] = {fontOffset(false), fontOffset(true)};
    // With nine dots to a character the register counts from 8, then 0 to 7.
    int pan = panning_ ? attr_[0x13] & 0x0F : dots == 9 ? 8 : 0;
    pan = dots == 9 ? pan >= 8 ? 0 : pan + 1 : pan & 7;
    if (eightBit)
        pan /= 2;
    const bool wide = doubleWords();

    // One extra character is needed when the line is panned.
    uint8_t line[kMaxWidth + 16];
    uint8_t *out = line;
    for (int x = 0; x < count + (pan ? 1 : 0); ++x) {
        const uint16_t counter = uint16_t(rowStart_ + x);
        const uint8_t *cell = &vram_[size_t(mapAddress(counter, rowScan_, wide)) * 4];
        if (!graphics) {
            const uint8_t ch = cell[0], attr = cell[1];
            const size_t glyph = size_t(fonts[attr >> 3 & 1]) + ch * 32u + unsigned(rowScan_);
            unsigned bits = unsigned(vram_[glyph * 4 + 2]) << 1;
            if ((mode & 0x04) && (ch & 0xE0) == 0xC0)
                bits |= bits >> 1 & 1;  // line-drawing characters reach the ninth dot
            uint8_t fg = attr & 0x0F, bg = attr >> 4;
            if (blinkEnabled) {
                bg &= 7;
                if ((attr & 0x80) && blinkOff)
                    bits = 0;
            }
            if ((mode & 0x02) && (attr & 0x07) == 1 && rowScan_ == (crtc_[0x14] & 0x1F))
                bits = 0x1FF;
            if (cursorHere && counter == cursorAt)
                bits = 0x1FF;
            putDots(out, bits >> 1, palette[fg], palette[bg]);
            out[8] = palette[bits & 1 ? fg : bg];
            out += dots;
        } else if (eightBit) {  // a byte per pixel, from each plane in turn
            out = std::copy_n(cell, 4, out);
        } else if (gfx_[5] & 0x20) {  // two bits per pixel, as on the CGA
            for (int i = 0; i < 8; ++i) {
                const int shift = 6 - (i & 3) * 2;
                const size_t odd = i < 4 ? 0 : 1;
                *out++ = palette[(cell[odd] >> shift & 3) | (cell[2 + odd] >> shift & 3) << 2];
            }
        } else {
            putDots(out, (dotMask(cell[0]) & eightDots(1)) | (dotMask(cell[1]) & eightDots(2))
                             | (dotMask(cell[2]) & eightDots(4)) | (dotMask(cell[3]) & eightDots(8)));
            for (int i = 0; i < 8; ++i)
                out[i] = palette[out[i]];
            out += 8;
        }
    }
    std::copy_n(line + pan, width_, row);
    lineDrawn();
}

void Ega::finishFrame()
{
    if (width_ > 0 && lines_ > 0 && !frameSettled()) {
        frame_.width = width_;
        frame_.height = lines_;
        frame_.pixels.resize(size_t(width_) * size_t(lines_));
        for (int y = 0; y < lines_; ++y)
            std::copy_n(&raster_[size_t(y) * kMaxWidth], width_, &frame_.pixels[size_t(y) * size_t(width_)]);
    }
    lines_ = 0;
    ++frameCount_;
}

std::vector<std::vector<uint8_t>> Ega::textScreen() const
{
    if ((attr_[0x10] & 0x01) || !(misc_ & 0x02))
        return {};
    const int height = ((crtc_[9] & 0x1F) + 1) * (doubleScan() ? 2 : 1);
    const int rows = std::min((vertical().displayEnd + 1) / height, 60);
    std::vector<std::vector<uint8_t>> out(size_t(std::max(rows, 0)));
    uint16_t at = startLatch_;
    for (auto &row : out) {
        for (int x = 0; x < columns(); ++x)
            row.push_back(vram_[size_t(mapAddress(uint16_t(at + x), 0, doubleWords())) * 4]);
        at = uint16_t(at + crtc_[0x13] * 2);
    }
    return out;
}

} // namespace fb

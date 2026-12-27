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
    irq_ = active_ = false;
    phase_ = 0;
    column_ = line_ = rowScan_ = syncLeft_ = width_ = lines_ = 0;
    rowStart_ = startLatch_ = 0;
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

uint8_t Ega::readPlanes(uint32_t addr, std::array<uint8_t, 4> &latches) const
{
    uint32_t at = windowOffset(addr);
    int plane = gfx_[4] & 3;
    if (gfx_[5] & 0x10) {  // odd/even: the low address bit picks the plane
        plane = (plane & 2) | int(at & 1);
        at &= ~1u;
    }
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
    uint32_t at = windowOffset(addr);
    int planes = seq_[2] & 0x0F;
    if (!(seq_[4] & 0x04)) {
        planes &= at & 1 ? 0x0A : 0x05;
        at &= ~1u;
    }
    const int mode = gfx_[5] & 3;
    const uint8_t rotated = std::rotr(v, gfx_[3] & 7);
    const uint8_t mask = gfx_[8];
    for (size_t p = 0; p < 4; ++p) {
        if (!(planes >> p & 1))
            continue;
        uint8_t &cell = vram_[at * 4 + p];
        if (mode == 1) {
            cell = latch_[p];
            continue;
        }
        uint8_t data = rotated;
        if (mode == 2)
            data = v >> p & 1 ? 0xFF : 0;
        else if (gfx_[1] >> p & 1)
            data = gfx_[0] >> p & 1 ? 0xFF : 0;
        switch (gfx_[3] >> 3 & 3) {
        case 1: data &= latch_[p]; break;
        case 2: data |= latch_[p]; break;
        case 3: data ^= latch_[p]; break;
        }
        cell = uint8_t((data & mask) | (latch_[p] & ~mask));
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
    if (reg != 0x0A)
        return 0xFF;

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

void Ega::tick(int clocks)
{
    static const int64_t dotClocks[4] = {14318181, 16257000, 14318181, 14318181};
    phase_ += clocks * dotClocks[misc_ >> 2 & 3];
    const int64_t cost = characterDots() * (seq_[1] & 0x08 ? 2 : 1) * kSystemHz;
    while (phase_ >= cost) {
        phase_ -= cost;
        if (++column_ > crtc_[0] + 1) {
            column_ = 0;
            nextLine();
        }
    }
}

void Ega::nextLine()
{
    if (syncLeft_ > 0)
        --syncLeft_;

    if (line_ == vertical(0x18, 4)) {  // split screen: the rest comes from address 0
        rowStart_ = 0;
        rowScan_ = 0;
    } else if (rowScan_ == (crtc_[9] & 0x1F)) {
        rowScan_ = 0;
        rowStart_ = uint16_t(rowStart_ + crtc_[0x13] * 2);
    } else {
        rowScan_ = (rowScan_ + 1) & 0x1F;
    }

    if (++line_ > std::max(1, vertical(0x06, 0)) + 1 || line_ >= kMaxLines) {
        line_ = 0;
        ++fields_;
        rowScan_ = crtc_[8] & 0x1F;
        rowStart_ = startLatch_;
    }
    if (line_ == vertical(0x10, 2)) {
        startLatch_ = uint16_t(crtc_[0x0C] << 8 | crtc_[0x0D]);
        syncLeft_ = ((crtc_[0x11] - crtc_[0x10]) & 0x0F) + 1;
        if ((crtc_[0x11] & 0x30) == 0x10)
            irq_ = true;
        finishFrame();
    }
    active_ = line_ <= vertical(0x12, 1);
    if (active_)
        renderLine();
}

uint16_t Ega::mapAddress(uint16_t counter, int rowScan) const
{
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

// What the monitor shows for a palette register's six lines.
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

void Ega::renderLine()
{
    uint8_t *const row = &raster_[size_t(line_) * kMaxWidth];
    const int dots = characterDots();
    const int count = std::min(columns(), kMaxWidth / dots - 1);
    width_ = count * dots;
    lines_ = std::max(lines_, line_ + 1);
    if (!(attrIndex_ & 0x20)) {  // the CPU owns the palette
        std::fill_n(row, width_, monitorColour(attr_[0x11]));
        return;
    }

    uint8_t palette[16];
    for (size_t i = 0; i < 16; ++i)
        palette[i] = monitorColour(attr_[i & attr_[0x12] & 0x0F]);

    const uint8_t mode = attr_[0x10];
    const bool graphics = mode & 0x01, blinkEnabled = mode & 0x08;
    const bool blinkOff = fields_ & 0x10, cursorOn = fields_ & 0x08;
    const uint16_t cursorAt = uint16_t(crtc_[0x0E] << 8 | crtc_[0x0F]);
    const int cursorStart = crtc_[0x0A] & 0x1F, cursorEnd = crtc_[0x0B] & 0x1F;
    const bool cursorLine = cursorStart <= cursorEnd ? rowScan_ >= cursorStart && rowScan_ <= cursorEnd
                                                     : rowScan_ >= cursorStart || rowScan_ <= cursorEnd;
    const int pan = (attr_[0x13] & 0x0F) % dots;

    // One extra character is needed when the line is panned.
    uint8_t line[kMaxWidth + 16];
    uint8_t *out = line;
    for (int x = 0; x < count + (pan ? 1 : 0); ++x) {
        const uint16_t counter = uint16_t(rowStart_ + x);
        const uint8_t *cell = &vram_[size_t(mapAddress(counter, rowScan_)) * 4];
        if (!graphics) {
            const uint8_t ch = cell[0], attr = cell[1];
            const int map = attr & 0x08 ? seq_[3] >> 2 & 3 : seq_[3] & 3;
            unsigned bits = unsigned(vram_[(size_t(map) * 0x4000 + ch * 32u + unsigned(rowScan_)) * 4 + 2]) << 1;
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
            if (cursorLine && cursorOn && counter == cursorAt)
                bits = 0x1FF;
            for (int i = 0; i < dots; ++i)
                *out++ = palette[bits & (0x100u >> i) ? fg : bg];
        } else if (gfx_[5] & 0x20) {  // two bits per pixel, as on the CGA
            for (int i = 0; i < 8; ++i) {
                const int shift = 6 - (i & 3) * 2;
                const size_t odd = i < 4 ? 0 : 1;
                *out++ = palette[(cell[odd] >> shift & 3) | (cell[2 + odd] >> shift & 3) << 2];
            }
        } else {
            for (int i = 7; i >= 0; --i)
                *out++ = palette[(cell[0] >> i & 1) | (cell[1] >> i & 1) << 1 | (cell[2] >> i & 1) << 2
                                 | (cell[3] >> i & 1) << 3];
        }
    }
    std::copy_n(line + pan, width_, row);
}

void Ega::finishFrame()
{
    if (width_ > 0 && lines_ > 0) {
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
    const int height = (crtc_[9] & 0x1F) + 1;
    const int rows = std::min((vertical(0x12, 1) + 1) / height, 60);
    std::vector<std::vector<uint8_t>> out(size_t(std::max(rows, 0)));
    uint16_t at = startLatch_;
    for (auto &row : out) {
        for (int x = 0; x < columns(); ++x)
            row.push_back(vram_[size_t(mapAddress(uint16_t(at + x), 0)) * 4]);
        at = uint16_t(at + crtc_[0x13] * 2);
    }
    return out;
}

} // namespace fb

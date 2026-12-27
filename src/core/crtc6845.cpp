#include "crtc6845.h"

namespace fb {

uint8_t Crtc6845::read() const
{
    return index_ >= 14 && index_ < 18 ? reg_[index_] : 0;
}

void Crtc6845::write(uint8_t v)
{
    static const uint8_t mask[16] = {0xFF, 0xFF, 0xFF, 0x0F, 0x7F, 0x1F, 0x7F, 0x7F,
                                     0x03, 0x1F, 0x7F, 0x1F, 0x3F, 0xFF, 0x3F, 0xFF};
    if (index_ < 16)
        reg_[index_] = v & mask[index_];
}

bool Crtc6845::cursor() const
{
    if (address() != uint16_t((reg_[14] << 8 | reg_[15]) & 0x3FFF))
        return false;
    // R10 bits 5-6: 01 hides the cursor. The PC's cards add their own blink.
    if ((reg_[10] & 0x60) == 0x20)
        return false;
    const int start = reg_[10] & 0x1F, end = reg_[11];
    return start <= end ? ra_ >= start && ra_ <= end : ra_ >= start || ra_ <= end;
}

void Crtc6845::startField()
{
    vcc_ = 0;
    ra_ = 0;
    adjustLine_ = -1;
    rowStart_ = uint16_t((reg_[12] << 8 | reg_[13]) & 0x3FFF);
    vde_ = true;
    ++fields_;
    enterRow();
}

void Crtc6845::enterRow()
{
    if (vcc_ == reg_[6])
        vde_ = false;
    if (vcc_ == reg_[7] && vsyncLeft_ == 0)
        vsyncLeft_ = 16;
}

void Crtc6845::nextLine()
{
    if (vsyncLeft_ > 0)
        --vsyncLeft_;

    if (adjustLine_ >= 0) {
        ra_ = (ra_ + 1) & 0x1F;
        if (++adjustLine_ >= reg_[5])
            startField();
        return;
    }
    if (ra_ != reg_[9]) {
        ra_ = (ra_ + 1) & 0x1F;
        return;
    }
    ra_ = 0;
    rowStart_ = uint16_t((rowStart_ + reg_[1]) & 0x3FFF);
    const bool lastRow = vcc_ == reg_[4];
    if (lastRow && reg_[5] == 0) {
        startField();
        return;
    }
    if (lastRow)
        adjustLine_ = 0;
    vcc_ = (vcc_ + 1) & 0x7F;
    enterRow();
}

void Crtc6845::tick()
{
    if (hsyncLeft_ > 0)
        --hsyncLeft_;
    if (hcc_ == reg_[0]) {
        hcc_ = 0;
        hde_ = true;
        nextLine();
    } else {
        ++hcc_;
    }
    if (hcc_ == reg_[1])
        hde_ = false;
    if (hcc_ == reg_[2] && hsyncLeft_ == 0)
        hsyncLeft_ = reg_[3] & 0x0F;
}

} // namespace fb

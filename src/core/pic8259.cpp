#include "pic8259.h"

namespace fb {

void Pic8259::setLine(int irq, bool level)
{
    const uint8_t bit = uint8_t(1 << irq);
    if (level && !(lines_ & bit))
        irr_ |= bit;
    else if (!level)
        irr_ &= uint8_t(~bit);  // request withdrawn before INTA
    lines_ = uint8_t(level ? lines_ | bit : lines_ & ~bit);
}

int Pic8259::highestInService() const
{
    for (int p = 0; p < 8; ++p) {
        const int irq = (lowest_ + 1 + p) & 7;
        if (isr_ & (1 << irq))
            return irq;
    }
    return -1;
}

int Pic8259::highestPending() const
{
    if (!ready_)
        return -1;
    const uint8_t candidates = irr_ & uint8_t(~imr_);
    if (!candidates)
        return -1;
    for (int p = 0; p < 8; ++p) {
        const int irq = (lowest_ + 1 + p) & 7;
        const uint8_t bit = uint8_t(1 << irq);
        if (isr_ & bit) {
            if (!specialMask_)
                return -1;  // equal or lower priority than one in service
            continue;
        }
        if (candidates & bit)
            return irq;
    }
    return -1;
}

uint8_t Pic8259::acknowledge()
{
    const int irq = highestPending();
    if (irq < 0)
        return uint8_t(vectorBase_ | 7);  // spurious
    const uint8_t bit = uint8_t(1 << irq);
    irr_ &= uint8_t(~bit);
    if (!autoEoi_)
        isr_ |= bit;
    else if (rotateOnAeoi_)
        lowest_ = irq;
    return uint8_t(vectorBase_ | irq);
}

void Pic8259::endOfInterrupt(int irq, bool rotate)
{
    if (irq < 0)
        return;
    isr_ &= uint8_t(~(1 << irq));
    if (rotate)
        lowest_ = irq;
}

uint8_t Pic8259::read(int a0) const
{
    if (a0)
        return imr_;
    return readIsr_ ? isr_ : irr_;
}

void Pic8259::write(int a0, uint8_t v)
{
    if (!a0) {
        if (v & 0x10) {  // ICW1
            irr_ = isr_ = imr_ = 0;
            lowest_ = 7;
            single_ = v & 0x02;
            needIcw4_ = v & 0x01;
            autoEoi_ = rotateOnAeoi_ = readIsr_ = specialMask_ = false;
            ready_ = false;
            initStep_ = 2;
        } else if (v & 0x08) {  // OCW3
            if (v & 0x02)
                readIsr_ = v & 0x01;
            if (v & 0x40)
                specialMask_ = v & 0x20;
        } else {  // OCW2
            const int level = v & 7;
            switch (v >> 5) {
            case 0: rotateOnAeoi_ = false; break;
            case 1: endOfInterrupt(highestInService(), false); break;
            case 3: endOfInterrupt(level, false); break;
            case 4: rotateOnAeoi_ = true; break;
            case 5: endOfInterrupt(highestInService(), true); break;
            case 6: lowest_ = level; break;
            case 7: endOfInterrupt(level, true); break;
            }
        }
        return;
    }

    switch (initStep_) {
    case 2:
        vectorBase_ = v & 0xF8;
        initStep_ = !single_ ? 3 : needIcw4_ ? 4 : 0;
        break;
    case 3:
        initStep_ = needIcw4_ ? 4 : 0;
        break;
    case 4:
        autoEoi_ = v & 0x02;
        initStep_ = 0;
        break;
    default:
        imr_ = v;
        return;
    }
    ready_ = initStep_ == 0;
}

} // namespace fb

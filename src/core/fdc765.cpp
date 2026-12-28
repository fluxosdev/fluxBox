#include "fdc765.h"

#include "dma8237.h"
#include "quiet.h"

#include <algorithm>

namespace fb {

namespace {
constexpr int64_t kClocksPerMs = Fdc765::kClockHz / 1000;

enum Op : uint8_t {
    ReadTrack = 0x02, Specify = 0x03, SenseDrive = 0x04, WriteData = 0x05, ReadData = 0x06,
    Recalibrate = 0x07, SenseInterrupt = 0x08, WriteDeleted = 0x09, ReadId = 0x0A,
    ReadDeleted = 0x0C, FormatTrack = 0x0D, Seek = 0x0F,
};
} // namespace

void Fdc765::reset()
{
    dor_ = 0;
    rate_ = 2;
    for (Drive &d : drive_) {
        d.cylinder = 0;
        d.active = false;
        d.changed = true;
    }
    controllerReset();
}

void Fdc765::controllerReset()
{
    phase_ = Phase::Command;
    cmdPos_ = cmdLen_ = resultLen_ = resultPos_ = 0;
    commandIrq_ = seekIrq_ = false;
    units_.fill(Unit());
}

int Fdc765::commandLength(uint8_t op)
{
    switch (op & 0x1F) {
    case ReadTrack: case WriteData: case ReadData: case WriteDeleted: case ReadDeleted:
        return 9;
    case FormatTrack: return 6;
    case Specify: case Seek: return 3;
    case SenseDrive: case Recalibrate: case ReadId: return 2;
    default: return 1;
    }
}

uint8_t Fdc765::read(int port)
{
    if (port == 4) {
        if (!(dor_ & 0x04))
            return 0;
        uint8_t msr = 0;
        for (int i = 0; i < kDrives; ++i)
            if (units_[size_t(i)].seeking)
                msr |= uint8_t(1 << i);
        switch (phase_) {
        case Phase::Command: msr |= cmdPos_ ? 0x90 : 0x80; break;
        case Phase::Execute: msr |= 0x10; break;
        case Phase::Result: msr |= 0xD0; break;
        }
        return msr;
    }
    if (port == 5 && phase_ == Phase::Result) {
        commandIrq_ = false;
        const uint8_t v = result_[size_t(resultPos_++)];
        if (resultPos_ >= resultLen_) {
            phase_ = Phase::Command;
            cmdPos_ = 0;
        }
        return v;
    }
    if (port == 7 && highDensity_) {
        const int selected = selectedDrive();
        // A 360K drive has no disk change line.
        const bool changed = selected >= 0 && drive_[size_t(selected)].type != FloppyType::K360
                             && drive_[size_t(selected)].changed;
        return changed ? 0xFF : 0x7F;
    }
    return 0xFF;
}

void Fdc765::write(int port, uint8_t v)
{
    if (port == 2) {
        const uint8_t old = dor_;
        dor_ = v;
        if (!(v & 0x04)) {
            controllerReset();
        } else if (!(old & 0x04)) {
            // Leaving reset, the 765 polls all four drives and reports each as
            // a ready-line change.
            for (int i = 0; i < kDrives; ++i) {
                units_[size_t(i)].interrupt = true;
                units_[size_t(i)].st0 = uint8_t(0xC0 | i);
            }
            seekIrq_ = true;
        }
        return;
    }
    if (port == 7 && highDensity_) {
        rate_ = v & 3;
        return;
    }
    if (port != 5 || !(dor_ & 0x04) || phase_ != Phase::Command)
        return;
    if (cmdPos_ == 0)
        cmdLen_ = commandLength(v);
    cmd_[size_t(cmdPos_++)] = v;
    if (cmdPos_ == cmdLen_) {
        cmdPos_ = 0;
        beginCommand();
    }
}

void Fdc765::enterResult(std::initializer_list<uint8_t> bytes)
{
    std::copy(bytes.begin(), bytes.end(), result_.begin());
    resultLen_ = int(bytes.size());
    resultPos_ = 0;
    phase_ = Phase::Result;
}

void Fdc765::beginCommand()
{
    unit_ = cmd_[1] & 3;
    head_ = (cmd_[1] >> 2) & 1;

    switch (cmd_[0] & 0x1F) {
    case Specify:
        stepRate_ = cmd_[1] >> 4;
        break;
    case SenseDrive: {
        const int selected = selectedDrive();
        uint8_t st3 = uint8_t((cmd_[1] & 7) | 0x20);  // READY is tied active
        if (selected >= 0) {
            const Drive &d = drive_[size_t(selected)];
            st3 |= 0x08;  // two-sided
            if (d.cylinder == 0)
                st3 |= 0x10;
            if (d.image && d.image->writeProtected())
                st3 |= 0x40;
        }
        enterResult({st3});
        break;
    }
    case Recalibrate:
        startSeek(0, true);
        break;
    case Seek:
        startSeek(cmd_[2], false);
        break;
    case SenseInterrupt: {
        for (Unit &x : units_) {
            if (!x.interrupt)
                continue;
            x.interrupt = false;
            enterResult({x.st0, x.pcn});
            seekIrq_ = std::any_of(units_.begin(), units_.end(),
                                   [](const Unit &y) { return y.interrupt && (y.st0 & 0x20); });
            return;
        }
        seekIrq_ = false;
        enterResult({0x80});
        break;
    }
    case ReadTrack: case WriteData: case ReadData: case WriteDeleted: case ReadDeleted:
    case ReadId: case FormatTrack:
        beginExecution();
        break;
    default:
        enterResult({0x80});
        break;
    }
}

int Fdc765::selectedDrive() const
{
    const int n = dor_ & 3;
    return n < driveCount_ && motorOn(n) ? n : -1;
}

void Fdc765::startSeek(int target, bool recalibrate)
{
    Unit &u = units_[size_t(unit_)];
    const int selected = selectedDrive();
    Drive *d = selected >= 0 ? &drive_[size_t(selected)] : nullptr;
    const int steps = recalibrate ? (d ? d->cylinder : 77) : std::abs(target - u.pcn);

    u.seeking = true;
    // The step rate counts milliseconds at 500 kbit/s. The controller's clock, and with it the
    // step rate, slows down with the data rate.
    u.seekClocks = kClocksPerMs + int64_t(steps) * (16 - stepRate_) * kClocksPerMs * 500 / dataRate();
    u.st0 = uint8_t(0x20 | unit_ | (recalibrate ? 0 : head_ << 2));
    if (recalibrate) {
        if (d)
            d->cylinder = 0;
        else
            u.st0 |= 0x50;  // track 0 never seen: equipment check
    } else if (d) {
        // A 360K drive's head hits a stop just past track 40; the 1986 BIOS
        // relies on that to tell it from an 80-track drive.
        const bool eightyTrack = d->type == FloppyType::DoubleDensity
                                     ? d->image && d->image->geometry().cylinders > 42
                                     : d->type != FloppyType::K360;
        d->cylinder = std::clamp(d->cylinder + target - u.pcn, 0, eightyTrack ? 82 : 41);
    }
    u.pcn = uint8_t(target);
    if (d && d->image && steps)
        d->changed = false;
}

bool Fdc765::driveReady() const { return selectedDrive() == mediaDrive_ && media().image; }

// Whether the selected data rate is the one the disk was recorded at.
bool Fdc765::rateMatches() const
{
    const Drive &d = media();
    if (!highDensity_ || d.type == FloppyType::DoubleDensity)
        return true;
    if (d.image->geometry().sectors > 9)
        return rate_ == 0;
    return rate_ == (d.type == FloppyType::M1_2 ? 1 : 2);  // that drive spins faster
}

// The track on the disk under the heads: a 1.2M drive takes two steps per
// track of a 40-track disk.
int Fdc765::mediaCylinder() const
{
    const Drive &d = media();
    return d.type == FloppyType::M1_2 && d.image->geometry().cylinders == 40 ? d.cylinder / 2 : d.cylinder;
}

int64_t Fdc765::rotation() const { return kClockHz / (media().type == FloppyType::M1_2 ? 6 : 5); }

int Fdc765::dataRate() const
{
    static const int kbits[4] = {500, 300, 250, 250};
    return kbits[highDensity_ ? rate_ : 2];
}

int64_t Fdc765::clocksPerByte() const
{
    return int64_t(kClockHz) * 8 / (dataRate() * 1000);
}

void Fdc765::beginExecution()
{
    phase_ = Phase::Execute;
    mediaDrive_ = dor_ & 3;
    c_ = cmd_[2];
    h_ = cmd_[3];
    r_ = cmd_[4];
    n_ = cmd_[5];
    eot_ = cmd_[6];
    if ((cmd_[0] & 0x1F) == ReadTrack)
        r_ = 1;
    terminal_ = deletedMismatch_ = false;
    step_ = Step::WaitDisk;
    delay_ = 0;
}

int64_t Fdc765::clocksUntilIndex() const { return rotation() - now_ % rotation(); }

int64_t Fdc765::clocksUntilSector(int sector) const
{
    const int spt = media().image->geometry().sectors;
    const int64_t slot = rotation() / spt;
    const int64_t start = ((sector - 1) % spt) * slot + slot / 8;
    return (start - now_ % rotation() + rotation()) % rotation();
}

void Fdc765::startSector()
{
    const Drive &d = media();
    step_ = Step::WaitSector;
    if (rateMatches() && d.image->contains(c_, head_, r_) && c_ == mediaCylinder())
        delay_ = clocksUntilSector(r_);
    else
        delay_ = clocksUntilIndex() + rotation();  // gives up at the second index hole
}

void Fdc765::finishTransfer(uint8_t st0Code, uint8_t st1, uint8_t st2)
{
    enterResult({uint8_t(st0Code | head_ << 2 | unit_), st1, st2, c_, h_, r_, n_});
    commandIrq_ = true;
}

// Steps to the next sector ID; false when the command must end here.
bool Fdc765::advanceSector()
{
    const bool multiTrack = cmd_[0] & 0x80;
    if (r_ != eot_) {
        ++r_;
        return true;
    }
    r_ = 1;
    if (multiTrack && head_ == 0) {
        head_ = 1;
        h_ ^= 1;
        return true;
    }
    if (multiTrack)
        h_ ^= 1;
    ++c_;
    return false;
}

void Fdc765::sectorReached()
{
    Drive &d = media();
    const DiskGeometry &g = d.image->geometry();
    const int op = cmd_[0] & 0x1F, cylinder = mediaCylinder();

    if (op == ReadId) {
        if (head_ >= g.heads || cylinder >= g.cylinders || !rateMatches()) {
            finishTransfer(0x40, 0x01, 0);
            return;
        }
        const int64_t slot = rotation() / g.sectors;
        c_ = uint8_t(cylinder);
        h_ = uint8_t(head_);
        r_ = uint8_t(std::min<int64_t>(now_ % rotation() / slot, g.sectors - 1) + 1);
        n_ = 2;
        finishTransfer(0, 0, 0);
        return;
    }

    const bool writes = op == WriteData || op == WriteDeleted || op == FormatTrack;
    if (writes && d.image->writeProtected()) {
        finishTransfer(0x40, 0x02, 0);
        return;
    }
    if (op == FormatTrack) {
        bufferPos_ = 0;
        formatLeft_ = cmd_[3];
        n_ = cmd_[2];
        if (!formatLeft_) {
            finishTransfer(0, 0, 0);
            return;
        }
        step_ = Step::Transfer;
        delay_ = clocksPerByte();
        return;
    }

    if (head_ >= g.heads || cylinder >= g.cylinders || !rateMatches()) {
        finishTransfer(0x40, 0x01, 0);  // unformatted: no address marks at all
        return;
    }
    if (c_ != cylinder || h_ != head_ || n_ != 2 || !d.image->contains(c_, head_, r_)) {
        finishTransfer(0x40, 0x04, c_ != cylinder ? 0x10 : 0);
        return;
    }
    if (!writes) {
        if (!d.image->read(c_, head_, r_, buffer_.data())) {
            finishTransfer(0x40, 0x20, 0x20);
            return;
        }
        // Raw images hold no deleted-data marks.
        deletedMismatch_ = op == ReadDeleted;
    }
    d.active = true;
    bufferPos_ = 0;
    step_ = Step::Transfer;
    delay_ = clocksPerByte();
}

void Fdc765::transferByte()
{
    const int op = cmd_[0] & 0x1F;
    const bool writes = op == WriteData || op == WriteDeleted || op == FormatTrack;
    delay_ += clocksPerByte();

    if (op == FormatTrack) {
        bool tc = false;
        if (!dma_.memoryToDevice(2, buffer_[size_t(bufferPos_)], tc)) {
            finishTransfer(0x40, 0x10, 0);
            return;
        }
        if (++bufferPos_ < 4)
            return;
        bufferPos_ = 0;
        Drive &d = media();
        c_ = buffer_[0];
        h_ = buffer_[1];
        r_ = buffer_[2];
        if (buffer_[3] == 2 && rateMatches() && c_ == mediaCylinder() && h_ == head_ && d.image->contains(c_, head_, r_)) {
            std::array<uint8_t, kSectorSize> fill;
            fill.fill(cmd_[5]);
            d.image->write(c_, head_, r_, fill.data());
        }
        d.active = true;
        if (--formatLeft_ == 0)
            finishTransfer(0, 0, 0);
        else
            delay_ = rotation() / std::max<int>(1, cmd_[3]) - 3 * clocksPerByte();
        return;
    }

    // After terminal count the rest of the sector passes without DMA; writes
    // are padded with zeros.
    if (!terminal_) {
        uint8_t &b = buffer_[size_t(bufferPos_)];
        const bool ok = writes ? dma_.memoryToDevice(2, b, terminal_)
                               : dma_.deviceToMemory(2, b, terminal_);
        if (!ok) {
            finishTransfer(0x40, 0x10, 0);  // overrun
            return;
        }
    } else if (writes) {
        buffer_[size_t(bufferPos_)] = 0;
    }
    if (++bufferPos_ == kSectorSize)
        sectorDone();
}

void Fdc765::sectorDone()
{
    const int op = cmd_[0] & 0x1F;
    if (op == WriteData || op == WriteDeleted) {
        if (!media().image->write(c_, head_, r_, buffer_.data())) {
            finishTransfer(0x40, 0x20, 0x20);
            return;
        }
    }
    const uint8_t st2 = deletedMismatch_ ? 0x40 : 0;
    const int startedHead = head_;
    const bool more = advanceSector();
    if (terminal_) {
        // Result IDs point at the next sector, but ST0 names the head used.
        head_ = startedHead;
        finishTransfer(0, 0, st2);
    } else if (!more) {
        head_ = startedHead;
        finishTransfer(0x40, 0x80, st2);  // ran past EOT without TC
    } else {
        startSector();
    }
}

int Fdc765::quietClocks() const
{
    if (!(dor_ & 0x04))
        return kQuiet;
    int quiet = phase_ == Phase::Execute ? quietFor(delay_) : kQuiet;
    for (const Unit &u : units_)
        if (u.seeking)
            quiet = std::min(quiet, quietFor(u.seekClocks));
    return quiet;
}

void Fdc765::tick(int clocks)
{
    now_ += clocks;
    if (!(dor_ & 0x04))
        return;

    for (Unit &u : units_) {
        if (!u.seeking || (u.seekClocks -= clocks) > 0)
            continue;
        u.seeking = false;
        u.interrupt = true;
        seekIrq_ = true;
    }

    if (phase_ != Phase::Execute)
        return;
    delay_ -= clocks;
    while (phase_ == Phase::Execute && delay_ <= 0) {
        if (!driveReady()) {
            // No index pulses without a spinning disk: like the real adapter,
            // hang until the BIOS times out and resets the controller.
            step_ = Step::WaitDisk;
            delay_ = kClocksPerMs;
            return;
        }
        switch (step_) {
        case Step::WaitDisk: {
            const int op = cmd_[0] & 0x1F;
            if (op == ReadId) {
                step_ = Step::WaitSector;
                delay_ = rotation() / media().image->geometry().sectors;
            } else if (op == FormatTrack) {
                step_ = Step::WaitSector;
                delay_ = clocksUntilIndex();
            } else {
                startSector();
            }
            break;
        }
        case Step::WaitSector: sectorReached(); break;
        case Step::Transfer: transferByte(); break;
        case Step::Finish: return;
        }
    }
}

} // namespace fb

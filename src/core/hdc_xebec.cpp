#include "hdc_xebec.h"

#include "dma8237.h"
#include "quiet.h"

#include <algorithm>
#include <cstdlib>

namespace fb {

namespace {

enum Status : uint8_t { Req = 0x01, ToHost = 0x02, CommandData = 0x04, Busy = 0x08, Drq = 0x10, Int = 0x20 };

enum Op : uint8_t {
    TestReady = 0x00, Recalibrate = 0x01, RequestSense = 0x03, FormatDrive = 0x04,
    Verify = 0x05, FormatTrack = 0x06, FormatBadTrack = 0x07, Read = 0x08, Write = 0x0A,
    Seek = 0x0B, SetCharacteristics = 0x0C, ReadEccLength = 0x0D, ReadBuffer = 0x0E,
    WriteBuffer = 0x0F, RamDiagnostic = 0xE0, DriveDiagnostic = 0xE3,
    ControllerDiagnostic = 0xE4, ReadLong = 0xE5, WriteLong = 0xE6,
};

enum Error : uint8_t {
    NoError = 0x00, WriteFault = 0x03, NotReady = 0x04, UncorrectableData = 0x11,
    SectorNotFound = 0x14, InvalidCommand = 0x20, IllegalAddress = 0x21,
};

constexpr int64_t kClocksPerMs = 4773;
constexpr int64_t kSectorClocks = 4000;   // ~0.8 ms: one sector passing the head
constexpr int64_t kByteClocks = 10;
constexpr int64_t kStepClocks = 600;      // buffered seek, per cylinder

} // namespace

void HdcXebec::reset()
{
    controllerReset();
    armCylinder_.fill(0);
    active_ = false;
}

void HdcXebec::controllerReset()
{
    phase_ = Phase::Idle;
    mask_ = 0;
    irq_ = false;
    cmdPos_ = 0;
    sense_.fill(0);
    completion_ = 0;
}

uint8_t HdcXebec::read(int port)
{
    switch (port) {
    case 0:
        if (phase_ == Phase::Status) {
            irq_ = false;
            phase_ = Phase::Idle;
            return completion_;
        }
        if (phase_ == Phase::DataIn && pos_ < length_) {
            const uint8_t v = buffer_[size_t(pos_++)];
            if (pos_ == length_)
                dataInDone();
            return v;
        }
        return 0;
    case 1: {
        uint8_t s = irq_ ? Int : 0;
        switch (phase_) {
        case Phase::Idle: break;
        case Phase::Command: s |= Busy | CommandData | Req; break;
        case Phase::Busy: s |= Busy; break;
        case Phase::DataIn: s |= Busy | ToHost | Req | (mask_ & 1 ? Drq : 0); break;
        case Phase::DataOut: s |= Busy | Req | (mask_ & 1 ? Drq : 0); break;
        case Phase::Status: s |= Busy | CommandData | ToHost | Req; break;
        }
        return s;
    }
    case 2: return switches_;
    }
    return 0xFF;
}

void HdcXebec::write(int port, uint8_t v)
{
    switch (port) {
    case 0:
        if (phase_ == Phase::Command) {
            cmd_[size_t(cmdPos_++)] = v;
            if (cmdPos_ == int(cmd_.size()))
                beginCommand();
        } else if (phase_ == Phase::DataOut) {
            pushByte(v);
        }
        break;
    case 1: controllerReset(); break;
    case 2:
        if (phase_ == Phase::Idle) {
            phase_ = Phase::Command;
            cmdPos_ = 0;
        }
        break;
    case 3:
        mask_ = v;
        if (!(v & 2))
            irq_ = false;
        break;
    }
}

void HdcXebec::pushByte(uint8_t v)
{
    buffer_[size_t(pos_++)] = v;
    if (pos_ == length_)
        dataOutDone();
}

bool HdcXebec::addressValid() const
{
    const DiskImage *d = drive_[size_t(unit_)].get();
    return d && d->contains(cylinder_, head_, sector_ + 1);
}

bool HdcXebec::nextSector()
{
    if (--blocks_ == 0)
        return false;
    const DiskGeometry &g = drive_[size_t(unit_)]->geometry();
    if (++sector_ >= g.sectors) {
        sector_ = 0;
        if (++head_ >= g.heads) {
            head_ = 0;
            ++cylinder_;
        }
    }
    return true;
}

void HdcXebec::beginCommand()
{
    unit_ = (cmd_[1] >> 5) & 1;
    head_ = cmd_[1] & 0x1F;
    sector_ = cmd_[2] & 0x3F;
    cylinder_ = (cmd_[2] & 0xC0) << 2 | cmd_[3];
    blocks_ = cmd_[4] ? cmd_[4] : 256;
    phase_ = Phase::Busy;
    delay_ = kClocksPerMs / 4;

    // Commands that move the arm take time proportional to the distance.
    switch (cmd_[0]) {
    case Recalibrate:
        delay_ += armCylinder_[size_t(unit_)] * kStepClocks;
        armCylinder_[size_t(unit_)] = 0;
        break;
    case Verify: case FormatTrack: case FormatBadTrack: case Read: case Write: case Seek:
    case ReadLong: case WriteLong: {
        const int distance = std::abs(cylinder_ - armCylinder_[size_t(unit_)]);
        delay_ += distance ? 3 * kClocksPerMs + distance * kStepClocks : 0;
        armCylinder_[size_t(unit_)] = cylinder_;
        break;
    }
    }
    if (cmd_[0] == Read || cmd_[0] == ReadLong)
        delay_ += kSectorClocks;
}

void HdcXebec::beginDataIn(int length)
{
    phase_ = Phase::DataIn;
    length_ = length;
    pos_ = 0;
    delay_ = kByteClocks;
}

void HdcXebec::beginDataOut(int length)
{
    phase_ = Phase::DataOut;
    length_ = length;
    pos_ = 0;
    delay_ = kByteClocks;
}

void HdcXebec::complete(uint8_t error)
{
    if (cmd_[0] != RequestSense) {
        sense_ = {error, uint8_t(unit_ << 5 | (head_ & 0x1F)),
                  uint8_t(((cylinder_ >> 2) & 0xC0) | (sector_ & 0x3F)), uint8_t(cylinder_)};
        if (error == SectorNotFound || error == IllegalAddress || error == UncorrectableData)
            sense_[0] |= 0x80;  // address bytes are meaningful
    }
    completion_ = uint8_t(unit_ << 5 | (error ? 0x02 : 0));
    phase_ = Phase::Status;
    irq_ = mask_ & 2;
}

void HdcXebec::formatTracks(bool wholeDrive)
{
    DiskImage *d = drive_[size_t(unit_)].get();
    const DiskGeometry g = d->geometry();
    std::array<uint8_t, kSectorSize> fill;
    fill.fill(0x6C);
    for (;;) {
        for (int s = 1; s <= g.sectors; ++s) {
            if (!d->write(cylinder_, head_, s, fill.data())) {
                complete(WriteFault);
                return;
            }
        }
        if (!wholeDrive)
            break;
        if (++head_ >= g.heads) {
            head_ = 0;
            if (++cylinder_ >= g.cylinders)
                break;
        }
    }
    complete(NoError);
}

void HdcXebec::busyDone()
{
    DiskImage *d = drive_[size_t(unit_)].get();
    switch (cmd_[0]) {
    case TestReady: case Recalibrate: case DriveDiagnostic:
        complete(d ? NoError : NotReady);
        return;
    case RequestSense:
        std::copy(sense_.begin(), sense_.end(), buffer_.begin());
        beginDataIn(4);
        return;
    case ReadEccLength:
        buffer_[0] = 0;
        beginDataIn(1);
        return;
    case ReadBuffer: beginDataIn(kSectorSize); return;
    case WriteBuffer: beginDataOut(kSectorSize); return;
    case SetCharacteristics: beginDataOut(8); return;
    case RamDiagnostic: case ControllerDiagnostic: complete(NoError); return;
    case FormatDrive: case Verify: case FormatTrack: case FormatBadTrack: case Read:
    case Write: case Seek: case ReadLong: case WriteLong:
        break;
    default: complete(InvalidCommand); return;
    }

    if (!d) {
        complete(NotReady);
        return;
    }
    active_ = true;
    if (cmd_[0] == Seek) {
        complete(cylinder_ < d->geometry().cylinders ? NoError : IllegalAddress);
        return;
    }
    if (cmd_[0] == FormatDrive || cmd_[0] == FormatTrack || cmd_[0] == FormatBadTrack)
        sector_ = 0;
    if (!addressValid()) {
        complete(sector_ >= d->geometry().sectors ? SectorNotFound : IllegalAddress);
        return;
    }
    switch (cmd_[0]) {
    case FormatDrive: formatTracks(true); break;
    case FormatTrack: case FormatBadTrack: formatTracks(false); break;
    case Verify:
        if (nextSector())
            delay_ = kSectorClocks;
        else
            complete(NoError);
        break;
    case Read: case ReadLong:
        if (!d->read(cylinder_, head_, sector_ + 1, buffer_.data())) {
            complete(UncorrectableData);
            break;
        }
        std::fill_n(buffer_.begin() + kSectorSize, 4, uint8_t(0));  // ECC bytes
        beginDataIn(cmd_[0] == Read ? kSectorSize : kSectorSize + 4);
        break;
    case Write: beginDataOut(kSectorSize); break;
    case WriteLong: beginDataOut(kSectorSize + 4); break;
    }
}

void HdcXebec::dataInDone()
{
    if ((cmd_[0] == Read || cmd_[0] == ReadLong) && nextSector()) {
        phase_ = Phase::Busy;
        delay_ = kSectorClocks;
        return;
    }
    complete(NoError);
}

void HdcXebec::dataOutDone()
{
    if (cmd_[0] == Write || cmd_[0] == WriteLong) {
        if (!drive_[size_t(unit_)]->write(cylinder_, head_, sector_ + 1, buffer_.data())) {
            complete(WriteFault);
            return;
        }
        if (nextSector()) {
            phase_ = Phase::Busy;
            delay_ = kSectorClocks;
            return;
        }
    }
    complete(NoError);
}

int HdcXebec::quietClocks() const
{
    const bool working = phase_ == Phase::Busy || phase_ == Phase::DataIn || phase_ == Phase::DataOut;
    return working ? quietFor(delay_) : kQuiet;
}

void HdcXebec::tick(int clocks)
{
    if (phase_ != Phase::Busy && phase_ != Phase::DataIn && phase_ != Phase::DataOut)
        return;
    delay_ -= clocks;
    while (delay_ <= 0) {
        if (phase_ == Phase::Busy) {
            busyDone();
            continue;
        }
        if (phase_ != Phase::DataIn && phase_ != Phase::DataOut)
            return;
        delay_ += kByteClocks;
        if (!(mask_ & 1)) {
            delay_ = 0;
            return;  // programmed I/O: the CPU moves the bytes
        }
        bool terminal = false;
        if (phase_ == Phase::DataIn) {
            if (!dma_.deviceToMemory(3, buffer_[size_t(pos_)], terminal)) {
                delay_ = 0;
                return;
            }
            if (++pos_ == length_)
                dataInDone();
        } else {
            uint8_t v = 0;
            if (!dma_.memoryToDevice(3, v, terminal)) {
                delay_ = 0;
                return;
            }
            pushByte(v);
        }
    }
}

} // namespace fb

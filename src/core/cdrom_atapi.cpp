#include "cdrom_atapi.h"

#include "speaker.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace fb {

namespace {
constexpr int64_t kClocksPerUs = 5;  // 4.77 MHz, near enough for mechanics
// The bus runs at four times the timer's clock, so this keeps step with the speaker.
constexpr int kBusHz = 4 * Speaker::kPitRate;
constexpr int kSpeed = 8;
constexpr int kSectorUs = 1000000 / (kCdSecond * kSpeed);
constexpr int kKilobytes = kSpeed * kCdSecond * kCdRawSize / 1000;  // a second

enum AtaCommand : uint8_t {
    DeviceReset = 0x08, ReadAta = 0x20, Diagnose = 0x90, Packet = 0xA0, IdentifyPacket = 0xA1, StandbyNow = 0xE0,
    IdleNow = 0xE1, StandbyTimer = 0xE2, IdleTimer = 0xE3, CheckPower = 0xE5, Sleep = 0xE6, IdentifyAta = 0xEC,
    SetFeatures = 0xEF,
};
enum PacketCommand : uint8_t {
    TestUnitReady = 0x00, RequestSense = 0x03, Inquiry = 0x12, StartStop = 0x1B, PreventRemoval = 0x1E,
    ReadCapacity = 0x25, Read10 = 0x28, Seek = 0x2B, ReadSubChannel = 0x42, ReadToc = 0x43, ReadHeader = 0x44,
    PlayAudio10 = 0x45, PlayAudioTime = 0x47, PauseResume = 0x4B, StopPlay = 0x4E, ModeSelect = 0x55,
    ModeSense = 0x5A, PlayAudio12 = 0xA5, Read12 = 0xA8, ReadCdTime = 0xB9, SetSpeed = 0xBB, MechanismStatus = 0xBD,
    ReadCd = 0xBE,
};
enum SenseKey : uint8_t { NotReady = 2, MediumError = 3, IllegalRequest = 5, UnitAttention = 6 };
// Additional sense codes.
enum : uint8_t {
    UnrecoveredError = 0x11, InvalidCommand = 0x20, OutOfRange = 0x21, InvalidField = 0x24, InvalidParameter = 0x26,
    MediumChanged = 0x28, SequenceError = 0x2C, SavingNotSupported = 0x39, NoMedium = 0x3A, RemovalPrevented = 0x53,
    WrongTrackMode = 0x64,
};
enum ModePage : uint8_t { ErrorRecovery = 0x01, CdromParameters = 0x0D, AudioControl = 0x0E, Capabilities = 0x2A, AllPages = 0x3F };

bool needsDisc(uint8_t command)
{
    switch (command) {
    case RequestSense: case Inquiry: case StartStop: case PreventRemoval: case ModeSelect: case ModeSense:
    case SetSpeed: case MechanismStatus:
        return false;
    default:
        return true;
    }
}
} // namespace

// ---------------------------------------------------------------------------
// The disc
// ---------------------------------------------------------------------------

void CdromAtapi::reset()
{
    control_ = 0;
    resetInterface();
    status_ = 0;
    delay_ = 0;
    next_ = Next::Nothing;
    sense_ = {};
    trayOpen_ = locked_ = changed_ = false;
    head_ = 0;
    stopAudio();
    ports_ = {1, 0xFF, 2, 0xFF};
}

void CdromAtapi::insert(std::unique_ptr<CdImage> disc)
{
    eject();
    disc_ = std::move(disc);
    trayOpen_ = false;
    changed_ = true;
}

void CdromAtapi::eject()
{
    stopAudio();
    disc_.reset();
    changed_ = false;
    head_ = 0;
}

// ---------------------------------------------------------------------------
// The interface
// ---------------------------------------------------------------------------

void CdromAtapi::setDelay(int microseconds, Next next)
{
    delay_ = microseconds * kClocksPerUs;
    next_ = next;
    transfer_ = Transfer::None;
    status_ = Busy;
}

// How programs tell the drive from a hard disk.
void CdromAtapi::sign()
{
    reason_ = sector_ = 1;
    cylinderLow_ = 0x14;
    cylinderHigh_ = 0xEB;
}

void CdromAtapi::resetInterface()
{
    sign();
    error_ = 1;  // diagnostic code: no error
    driveHead_ = 0xA0;
    irq_ = false;
    left_ = 0;
    setDelay(2000, Next::EndReset);
}

void CdromAtapi::writeControl(uint8_t v)
{
    const uint8_t old = control_;
    control_ = v;
    if (v & 0x04) {
        resetInterface();
        delay_ = 0;  // held until the bit is cleared
    } else if (old & 0x04) {
        setDelay(2000, Next::EndReset);
    }
}

uint8_t CdromAtapi::read(int reg)
{
    switch (reg) {
    case 1: return error_;
    case 2: return reason_;
    case 3: return sector_;
    case 4: return cylinderLow_;
    case 5: return cylinderHigh_;
    case 6: return driveHead_;
    case 7:
        if (selected())
            irq_ = false;
        return alternateStatus();
    }
    return 0xFF;
}

void CdromAtapi::write(int reg, uint8_t v)
{
    if (reg == 7 && v == DeviceReset && selected() && !(control_ & 0x04)) {  // works at any time
        resetInterface();
        return;
    }
    if (status_ & Busy)
        return;
    switch (reg) {
    case 2: reason_ = v; break;
    case 3: sector_ = v; break;
    case 4: cylinderLow_ = v; break;
    case 5: cylinderHigh_ = v; break;
    case 6: driveHead_ = uint8_t(v | 0xA0); break;
    case 7:
        if (v == Diagnose)  // for both drives
            driveHead_ = 0xA0;
        if (!selected())
            break;
        irq_ = false;
        error_ = 0;
        command_ = v;
        if (v != Packet) {
            setDelay(400, Next::AtaCommand);
            break;
        }
        limit_ = size_t(cylinderHigh_ << 8 | cylinderLow_);
        if (limit_ == 0 || limit_ == 0xFFFF)
            limit_ = 0xFFFE;
        reason_ = IsCommand;
        pos_ = 0;
        blockEnd_ = packet_.size();
        transfer_ = Transfer::Packet;
        status_ = Ready | DataRequest;
        break;
    }
}

uint16_t CdromAtapi::readData()
{
    if (transfer_ != Transfer::In || !selected())
        return 0xFFFF;
    const uint16_t v = uint16_t(buffer_[pos_] | (pos_ + 1 < blockEnd_ ? buffer_[pos_ + 1] << 8 : 0));
    pos_ = std::min(pos_ + 2, blockEnd_);
    if (pos_ == blockEnd_) {
        if (command_ != Packet) {  // no more to say
            transfer_ = Transfer::None;
            status_ = Ready | SeekDone;
        } else if (pos_ < buffer_.size()) {
            setDelay(20, Next::Block);
        } else if (left_) {
            scheduleSectors();
        } else {
            setDelay(20, Next::Complete);
        }
    }
    return v;
}

void CdromAtapi::writeData(uint16_t v)
{
    if ((transfer_ != Transfer::Packet && transfer_ != Transfer::Out) || !selected())
        return;
    uint8_t *const to = transfer_ == Transfer::Packet ? packet_.data() : buffer_.data();
    to[pos_++] = uint8_t(v);
    if (pos_ < blockEnd_)
        to[pos_++] = uint8_t(v >> 8);
    if (pos_ == blockEnd_)
        setDelay(transfer_ == Transfer::Packet ? 100 : 20, transfer_ == Transfer::Packet ? Next::PacketCommand
                                                           : pos_ < buffer_.size()       ? Next::Block
                                                                                         : Next::ModeSelect);
}

void CdromAtapi::tick(int clocks)
{
    if (delay_ > 0 && (delay_ -= clocks) <= 0) {
        delay_ = 0;
        delayOver();
    }
    phase_ += int64_t(clocks) * kSampleRate;
    for (; phase_ >= kBusHz; phase_ -= kBusHz)
        finishSample();
}

void CdromAtapi::delayOver()
{
    switch (std::exchange(next_, Next::Nothing)) {
    case Next::Nothing: break;
    case Next::EndReset: status_ = 0; break;  // not ready until the first command, unlike a hard disk
    case Next::AtaCommand: ataCommand(); break;
    case Next::PacketCommand: packetCommand(); break;
    case Next::Block: requestBlock(); break;
    case Next::Sectors: readSectors(); break;
    case Next::ModeSelect: modeSelect(); break;
    case Next::Complete: complete(); break;
    }
}

// Asks the host to move the next part of the buffer. A packet command's direction is in packet_.
void CdromAtapi::requestBlock()
{
    size_t size = buffer_.size() - pos_;
    if (size > limit_)
        size = std::max<size_t>(limit_ & ~size_t(1), 2);
    blockEnd_ = pos_ + size;
    const bool out = command_ == Packet && packet_[0] == ModeSelect;
    transfer_ = out ? Transfer::Out : Transfer::In;
    reason_ = out ? 0 : ToHost;
    cylinderLow_ = uint8_t(size);
    cylinderHigh_ = uint8_t(size >> 8);
    status_ = Ready | SeekDone | DataRequest;
    irq_ = true;
}

void CdromAtapi::finish(uint8_t error)
{
    error_ = error;
    status_ = uint8_t(Ready | SeekDone | (error ? Check : 0));
    transfer_ = Transfer::None;
    irq_ = true;
}

void CdromAtapi::ataCommand()
{
    constexpr uint8_t aborted = 0x04;
    switch (command_) {
    case IdentifyPacket: identify(); break;
    case Diagnose:
        sign();
        finish(1);  // the code for no error
        status_ = 0;
        break;
    case CheckPower:
        reason_ = 0xFF;  // active
        finish(0);
        break;
    case StandbyNow: case IdleNow: case StandbyTimer: case IdleTimer: case Sleep: finish(0); break;
    case SetFeatures: finish(reason_ >= 0x10 ? aborted : 0); break;  // the modes for DMA
    case ReadAta: case IdentifyAta:
        sign();
        [[fallthrough]];
    default: finish(aborted); break;
    }
}

void CdromAtapi::identify()
{
    buffer_.assign(512, 0);
    auto word = [this](size_t at, int v) {
        buffer_[at * 2] = uint8_t(v);
        buffer_[at * 2 + 1] = uint8_t(v >> 8);
    };
    auto text = [this](size_t at, size_t words, const char *s) {
        const size_t n = std::strlen(s);
        for (size_t i = 0; i < words * 2; ++i)
            buffer_[at * 2 + (i ^ 1)] = uint8_t(i < n ? s[i] : ' ');
    };
    word(0, 0x85C0);  // a CD-ROM drive that takes 12-byte packets, at once and without an interrupt
    text(10, 10, "FB0000003");
    text(23, 4, "1.0");
    text(27, 20, "fluxBox CD-ROM");
    word(49, 0x0200);  // LBA, no DMA
    word(51, 0x0200);
    pos_ = 0;
    limit_ = buffer_.size();
    requestBlock();
}

// ---------------------------------------------------------------------------
// Packet commands
// ---------------------------------------------------------------------------

uint32_t CdromAtapi::field(size_t at, size_t bytes) const
{
    uint32_t v = 0;
    for (size_t i = at; i < at + bytes; ++i)
        v = v << 8 | packet_[i];
    return v;
}

// The sector at a time of minutes, seconds and frames.
int CdromAtapi::fieldTime(size_t at) const
{
    return (packet_[at] * 60 + packet_[at + 1]) * kCdSecond + packet_[at + 2] - kCdTimeOffset;
}

void CdromAtapi::complete()
{
    reason_ = IsCommand | ToHost;
    finish(0);
}

void CdromAtapi::fail(uint8_t key, uint8_t code, uint8_t qualifier)
{
    sense_ = {key, code, qualifier};
    left_ = 0;
    reason_ = IsCommand | ToHost;
    finish(uint8_t(key << 4 | 0x04));
}

// Sends what is in the buffer, as far as the program has made room for it.
void CdromAtapi::reply(size_t allocated)
{
    buffer_.resize(std::min(buffer_.size(), allocated));
    pos_ = 0;
    if (buffer_.empty())
        complete();
    else
        requestBlock();
}

// A place on the disc, as a number or as a time.
void CdromAtapi::putAddress(int sector, bool time, int offset)
{
    if (time) {
        const int t = sector + offset;
        buffer_.insert(buffer_.end(), {0, uint8_t(t / kCdSecond / 60), uint8_t(t / kCdSecond % 60), uint8_t(t % kCdSecond)});
    } else {
        buffer_.insert(buffer_.end(), {uint8_t(sector >> 24), uint8_t(sector >> 16), uint8_t(sector >> 8), uint8_t(sector)});
    }
}

void CdromAtapi::packetCommand()
{
    const uint8_t command = packet_[0];
    const bool time = packet_[1] & 0x02;
    if (command == RequestSense) {
        if (!sense_.key && std::exchange(changed_, false))
            sense_ = {UnitAttention, MediumChanged, 0};
        buffer_ = {0x70, 0, sense_.key, 0, 0, 0, 0, 10, 0, 0, 0, 0, sense_.code, sense_.qualifier, 0, 0, 0, 0};
        sense_ = {};
        reply(packet_[4]);
        return;
    }
    if (command != Inquiry && std::exchange(changed_, false)) {
        fail(UnitAttention, MediumChanged);
        return;
    }
    sense_ = {};
    if (needsDisc(command) && !loaded()) {
        fail(NotReady, NoMedium);
        return;
    }

    buffer_.clear();
    switch (command) {
    case TestUnitReady: case SetSpeed: complete(); break;
    case Inquiry: {
        if (packet_[1] & 0x01) {  // other pages than the standard one
            fail(IllegalRequest, InvalidField);
            break;
        }
        const char *const names = "fluxBox CD-ROM          1.0 ";
        buffer_ = {0x05, 0x80, 0x00, 0x21, 31, 0, 0, 0};  // a CD-ROM drive with removable media
        buffer_.insert(buffer_.end(), names, names + 28);
        reply(packet_[4]);
        break;
    }
    case StartStop:
        if ((packet_[4] & 0x02) && !(packet_[4] & 0x01) && locked_) {
            fail(IllegalRequest, RemovalPrevented, 2);
            break;
        }
        if (!(packet_[4] & 0x01))
            stopAudio();
        // The disc stays in the open tray, and is back as soon as a program or the user closes it.
        if (packet_[4] & 0x02) {
            const bool open = !(packet_[4] & 0x01);
            if (trayOpen_ && !open && disc_)
                changed_ = true;
            trayOpen_ = open;
        }
        complete();
        break;
    case PreventRemoval:
        locked_ = packet_[4] & 0x01;
        complete();
        break;
    case ReadCapacity:
        putAddress(disc_->sectors() - 1, false);
        putAddress(kCdDataSize, false);
        reply(buffer_.size());
        break;
    case Read10: startReading(field(2, 4), field(7, 2), false); break;
    case Read12: startReading(field(2, 4), field(6, 4), false); break;
    case ReadCd: startReading(field(2, 4), field(6, 3), true); break;
    case ReadCdTime: startReading(fieldTime(3), int64_t(fieldTime(6)) - fieldTime(3), true); break;
    case Seek:
        if (field(2, 4) >= uint32_t(disc_->sectors())) {
            fail(IllegalRequest, OutOfRange);
            break;
        }
        stopAudio();
        head_ = int(field(2, 4));
        complete();
        break;
    case ReadSubChannel: readSubChannel(); break;
    case ReadToc: readToc(); break;
    case ReadHeader: {
        const uint32_t sector = field(2, 4);
        std::array<uint8_t, kCdRawSize> raw;
        if (sector >= uint32_t(disc_->sectors())) {
            fail(IllegalRequest, OutOfRange);
            break;
        }
        const auto kind = disc_->readRaw(int(sector), raw.data());
        if (!kind || kind == CdSector::Audio) {
            fail(kind ? IllegalRequest : MediumError, kind ? WrongTrackMode : UnrecoveredError);
            break;
        }
        buffer_ = {raw[15], 0, 0, 0};
        putAddress(int(sector), time);
        reply(field(7, 2));
        break;
    }
    case PlayAudio10: case PlayAudio12: {
        // FFFFFFFFh is where the drive is now.
        const int64_t from = field(2, 4) == 0xFFFFFFFF ? head_ : int64_t(field(2, 4));
        playAudio(from, from + (command == PlayAudio10 ? field(7, 2) : field(6, 4)));
        break;
    }
    case PlayAudioTime: playAudio(field(3, 3) == 0xFFFFFF ? head_ : fieldTime(3), fieldTime(6)); break;
    case PauseResume:
        if (audio_ != Audio::Playing && audio_ != Audio::Paused) {
            fail(IllegalRequest, SequenceError);
            break;
        }
        audio_ = packet_[8] & 0x01 ? Audio::Playing : Audio::Paused;
        complete();
        break;
    case StopPlay:
        stopAudio();
        complete();
        break;
    case ModeSense: modeSense(); break;
    case ModeSelect:
        buffer_.resize(field(7, 2));
        pos_ = 0;
        if (buffer_.empty())
            complete();
        else
            requestBlock();
        break;
    case MechanismStatus:
        buffer_ = {0, uint8_t((audio_ == Audio::Playing ? 0x20 : 0) | (trayOpen_ ? 0x10 : 0)), uint8_t(head_ >> 16),
                   uint8_t(head_ >> 8), uint8_t(head_), 0, 0, 0};
        reply(field(8, 2));
        break;
    default: fail(IllegalRequest, InvalidCommand); break;
    }
}

void CdromAtapi::readToc()
{
    const bool time = packet_[1] & 0x02;
    // The format has moved since the first drives.
    const int format = packet_[2] & 0x0F ? packet_[2] & 0x0F : packet_[9] >> 6;
    const std::vector<CdTrack> &tracks = disc_->tracks();
    auto kind = [](const CdTrack &t) { return uint8_t(t.audio ? 0x10 : 0x14); };
    const uint8_t first = uint8_t(tracks.front().number), last = uint8_t(tracks.back().number);

    if (format == 0) {
        const int from = packet_[6];
        if (from > last && from != 0xAA) {
            fail(IllegalRequest, InvalidField);
            return;
        }
        buffer_ = {0, 0, first, last};
        for (const CdTrack &t : tracks) {
            if (t.number < from)
                continue;
            buffer_.insert(buffer_.end(), {0, kind(t), uint8_t(t.number), 0});
            putAddress(t.start, time);
        }
        buffer_.insert(buffer_.end(), {0, kind(tracks.back()), 0xAA, 0});
        putAddress(disc_->sectors(), time);
    } else if (format == 1) {  // where the last session starts; there is one
        buffer_ = {0, 0, 1, 1, 0, kind(tracks.front()), first, 0};
        putAddress(tracks.front().start, time);
    } else if (format == 2) {  // as it is in the lead-in, with numbers for the first track, the last and the end
        buffer_ = {0, 0, 1, 1};
        auto point = [&](uint8_t number, uint8_t control) {
            buffer_.insert(buffer_.end(), {1, control, 0, number, 0, 0, 0});
        };
        point(0xA0, kind(tracks.front()));
        buffer_.insert(buffer_.end(), {0, first, 0, 0});
        point(0xA1, kind(tracks.back()));
        buffer_.insert(buffer_.end(), {0, last, 0, 0});
        point(0xA2, kind(tracks.back()));
        putAddress(disc_->sectors(), true);
        for (const CdTrack &t : tracks) {
            point(uint8_t(t.number), kind(t));
            putAddress(t.start, true);
        }
    } else {
        fail(IllegalRequest, InvalidField);
        return;
    }
    const size_t length = buffer_.size() - 2;
    buffer_[0] = uint8_t(length >> 8);
    buffer_[1] = uint8_t(length);
    reply(field(7, 2));
}

void CdromAtapi::readSubChannel()
{
    const bool time = packet_[1] & 0x02;
    const uint8_t format = packet_[3];
    const bool wanted = packet_[2] & 0x40;
    if (wanted && (format < 1 || format > 3)) {
        fail(IllegalRequest, InvalidField);
        return;
    }
    buffer_ = {0, uint8_t(audio_), 0, 0};
    if (audio_ == Audio::Completed || audio_ == Audio::Failed)
        audio_ = Audio::None;  // it says so once
    if (wanted) {
        const int sector = std::min(head_, disc_->sectors() - 1);
        const CdTrack &t = disc_->trackAt(sector);
        const uint8_t kind = t.audio ? 0x10 : 0x14;
        if (format == 1) {  // the position; time runs backwards in the pause before a track
            buffer_.insert(buffer_.end(), {1, kind, uint8_t(t.number), uint8_t(sector < t.start ? 0 : 1)});
            putAddress(sector, time);
            putAddress(time ? std::abs(sector - t.start) : sector - t.start, time, 0);
        } else {  // the disc's and the track's catalogue numbers; there are none
            buffer_.insert(buffer_.end(), {format, uint8_t(format == 3 ? kind : 0), uint8_t(format == 3 ? t.number : 0), 0});
            buffer_.resize(buffer_.size() + 16);
        }
        buffer_[3] = uint8_t(buffer_.size() - 4);
    }
    reply(field(7, 2));
}

// `control` is 0 for the current values, 1 for a mask of those that can be changed and 2 for the defaults.
std::vector<uint8_t> CdromAtapi::modePage(int page, int control) const
{
    const bool mask = control == 1;
    std::vector<uint8_t> v;
    switch (page) {
    case ErrorRecovery: v = {ErrorRecovery, 6, 0, 5, 0, 0, 0, 0}; break;
    case CdromParameters: v = {CdromParameters, 6, 0, 0, 0, 60, 0, kCdSecond}; break;
    case AudioControl: {
        const std::array<uint8_t, 4> ports = mask           ? std::array<uint8_t, 4>{0x0F, 0xFF, 0x0F, 0xFF}
                                             : control == 2 ? std::array<uint8_t, 4>{1, 0xFF, 2, 0xFF}
                                                            : ports_;
        v = {AudioControl, 14, 0x04, 0, 0, 0, 0, kCdSecond, ports[0], ports[1], ports[2], ports[3], 0, 0, 0, 0};
        if (mask)
            v[2] = v[7] = 0;
        return v;
    }
    case Capabilities:
        // Plays sound, reads mode 2 and sound; a tray that can be locked and opened; a volume of
        // 256 steps for each channel; the greatest and current speed, and the size of the buffer.
        v = {Capabilities, 18, 0, 0, 0x31, 0x03, uint8_t(0x29 | (locked_ ? 0x02 : 0)), 0x03,
             uint8_t(kKilobytes >> 8), uint8_t(kKilobytes & 0xFF), 1, 0, 0, 128,
             uint8_t(kKilobytes >> 8), uint8_t(kKilobytes & 0xFF), 0, 0, 0, 0};
        break;
    default: return v;
    }
    if (mask)
        std::fill(v.begin() + 2, v.end(), uint8_t(0));
    return v;
}

void CdromAtapi::modeSense()
{
    const int page = packet_[2] & 0x3F, control = packet_[2] >> 6;
    if (control == 3) {
        fail(IllegalRequest, SavingNotSupported);
        return;
    }
    uint8_t medium = trayOpen_ ? 0x71 : 0x70;  // no disc
    if (loaded()) {
        const std::vector<CdTrack> &tracks = disc_->tracks();
        const bool sound = std::any_of(tracks.begin(), tracks.end(), [](const CdTrack &t) { return t.audio; });
        const bool data = std::any_of(tracks.begin(), tracks.end(), [](const CdTrack &t) { return !t.audio; });
        medium = sound && data ? 0x03 : sound ? 0x02 : 0x01;
    }
    buffer_ = {0, 0, medium, 0, 0, 0, 0, 0};
    for (int p : {ErrorRecovery, CdromParameters, AudioControl, Capabilities})
        if (page == p || page == AllPages) {
            const std::vector<uint8_t> v = modePage(p, control);
            buffer_.insert(buffer_.end(), v.begin(), v.end());
        }
    if (buffer_.size() == 8) {
        fail(IllegalRequest, InvalidField);
        return;
    }
    buffer_[1] = uint8_t(buffer_.size() - 2);
    reply(field(7, 2));
}

// The volume is all that programs can set. The other pages are accepted, but change nothing.
void CdromAtapi::modeSelect()
{
    size_t at = buffer_.size() < 8 ? buffer_.size() : 8 + size_t(buffer_[6] << 8 | buffer_[7]);
    std::array<uint8_t, 4> ports = ports_;
    while (at + 2 <= buffer_.size()) {
        const int page = buffer_[at] & 0x3F;
        const size_t length = buffer_[at + 1];
        if (modePage(page, 0).empty() || at + 2 + length > buffer_.size() || (page == AudioControl && length < 10)) {
            fail(IllegalRequest, InvalidParameter);
            return;
        }
        if (page == AudioControl)
            std::copy_n(&buffer_[at + 8], ports.size(), ports.begin());
        at += 2 + length;
    }
    ports_ = ports;
    complete();
}

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

void CdromAtapi::startReading(int64_t sector, int64_t count, bool whole)
{
    if (whole && ((packet_[9] & 0x06) || (packet_[10] & 0x07))) {  // error flags and subchannels
        fail(IllegalRequest, InvalidField);
        return;
    }
    if (sector < 0 || count < 0 || sector + count > disc_->sectors()) {
        fail(IllegalRequest, OutOfRange);
        return;
    }
    if (count == 0 || (whole && !(packet_[9] & 0xF8))) {
        complete();
        return;
    }
    stopAudio();
    at_ = int(sector);
    left_ = int(count);
    whole_ = whole;
    scheduleSectors();
}

// The next sectors, as many as fit into a block, are there after the time it takes to find and read them.
void CdromAtapi::scheduleSectors()
{
    batch_ = std::clamp(int(limit_) / (whole_ ? kCdRawSize : kCdDataSize), 1, left_);
    const int distance = std::abs(at_ - head_);
    const int seek = std::min<int>(distance * kSectorUs, 20000 + distance * 3 / 10);
    setDelay(seek + batch_ * kSectorUs, Next::Sectors);
}

void CdromAtapi::readSectors()
{
    if (!loaded() || changed_) {  // somebody took the disc out
        const bool other = std::exchange(changed_, false);
        fail(other ? UnitAttention : NotReady, other ? MediumChanged : NoMedium);
        return;
    }
    active_ = true;
    buffer_.clear();
    for (int i = 0; i < batch_; ++i) {
        const Sense before = sense_;
        if (!appendSector(at_)) {
            if (i == 0) {
                fail(sense_.key, sense_.code);
                return;
            }
            sense_ = before;  // first the ones before it
            break;
        }
        ++at_;
        --left_;
    }
    head_ = at_;
    pos_ = 0;
    requestBlock();
}

// Adds what the command wants of a sector to the buffer, or says in sense_ why that is not possible.
bool CdromAtapi::appendSector(int sector)
{
    std::array<uint8_t, kCdRawSize> raw;
    const size_t end = buffer_.size();
    if (!whole_) {
        if (disc_->trackAt(sector).audio) {
            sense_ = {IllegalRequest, WrongTrackMode, 0};
            return false;
        }
        buffer_.resize(end + kCdDataSize);
        if (disc_->read(sector, &buffer_[end]))
            return true;
        buffer_.resize(end);
        sense_ = {MediumError, UnrecoveredError, 0};
        return false;
    }

    const auto kind = disc_->readRaw(sector, raw.data());
    const int expected = packet_[1] >> 2 & 7;
    if (!kind || (expected && expected != int(*kind))) {
        sense_ = {uint8_t(kind ? IllegalRequest : MediumError), uint8_t(kind ? WrongTrackMode : UnrecoveredError), 0};
        return false;
    }
    if (kind == CdSector::Audio) {
        buffer_.insert(buffer_.end(), raw.begin(), raw.end());
        return true;
    }
    // Synchronization, header, subheader, data, error correction: where each of them ends.
    const bool form1 = kind == CdSector::Mode2Form1, form2 = kind == CdSector::Mode2Form2;
    const int data = form1 || form2 ? 24 : 16;
    const int ends[] = {12, 16, data, kind == CdSector::Mode2 ? kCdRawSize : form2 ? 2348 : data + kCdDataSize, kCdRawSize};
    const int flags[] = {0x80, 0x20, 0x40, 0x10, 0x08};
    for (int i = 0, from = 0; i < 5; from = ends[i++])
        if (packet_[9] & flags[i])
            buffer_.insert(buffer_.end(), raw.begin() + from, raw.begin() + ends[i]);
    return true;
}

// ---------------------------------------------------------------------------
// Sound
// ---------------------------------------------------------------------------

void CdromAtapi::playAudio(int64_t from, int64_t to)
{
    if (from < 0 || from >= disc_->sectors()) {
        fail(IllegalRequest, OutOfRange);
        return;
    }
    if (to < from) {
        fail(IllegalRequest, InvalidField);
        return;
    }
    if (to > from && disc_->trackAt(int(from)).audio == false) {
        fail(IllegalRequest, WrongTrackMode);
        return;
    }
    stopAudio();
    head_ = int(from);
    if (to > from) {
        playEnd_ = int(std::min<int64_t>(to, disc_->sectors()));
        audio_ = Audio::Playing;
        loadSound();
    }
    complete();
}

void CdromAtapi::stopAudio()
{
    audio_ = Audio::None;
    soundPos_ = 0;
}

void CdromAtapi::loadSound()
{
    soundPos_ = 0;
    if (disc_->readRaw(head_, sound_.data()) != CdSector::Audio)
        audio_ = Audio::Failed;
}

// The next sample of the disc, of both channels together.
int CdromAtapi::soundSample()
{
    if (audio_ != Audio::Playing)
        return 0;
    active_ = true;
    if (soundPos_ == sound_.size()) {
        if (++head_ >= playEnd_) {
            audio_ = Audio::Completed;
            soundPos_ = 0;
            return 0;
        }
        loadSound();
        if (audio_ != Audio::Playing)
            return 0;
    }
    const uint8_t *const s = &sound_[soundPos_];
    soundPos_ += 4;
    const int channel[] = {int16_t(s[0] | s[1] << 8), int16_t(s[2] | s[3] << 8)};
    int sum = 0;
    for (size_t p = 0; p < ports_.size(); p += 2)
        for (int c = 0; c < 2; ++c)
            if (ports_[p] >> c & 1)
                sum += channel[c] * ports_[p + 1] / 0xFF;
    return sum / 2;
}

// Makes 160 samples for the host out of 147 of the disc.
void CdromAtapi::finishSample()
{
    constexpr int per = kSampleRate / 300, of = 44100 / 300;
    const int v = (before_ * (per - step_) + after_ * step_) / per;
    if (samples_.size() < size_t(kSampleRate))
        samples_.push_back(int16_t(std::clamp(v / 2, -32768, 32767)));  // music is louder than the speaker's beeps
    step_ += of;
    if (step_ >= per) {
        step_ -= per;
        before_ = after_;
        after_ = soundSample();
    }
}

} // namespace fb

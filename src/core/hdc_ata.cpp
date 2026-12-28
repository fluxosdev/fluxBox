#include "hdc_ata.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace fb {

namespace {
constexpr int64_t kClocksPerUs = 5;  // 4.77 MHz, near enough for mechanics

enum Command : uint8_t {
    Recalibrate = 0x10, Read = 0x20, Write = 0x30, Verify = 0x40, Format = 0x50, Seek = 0x70,
    Diagnose = 0x90, SetParameters = 0x91, ReadMultiple = 0xC4, WriteMultiple = 0xC5, SetMultiple = 0xC6,
    FlushCache = 0xE7, Identify = 0xEC, SetFeatures = 0xEF,
};
constexpr uint8_t kLong = 0x02;  // READ/WRITE LONG: the ECC bytes follow the data
} // namespace

void HdcAta::attach(int n, std::unique_ptr<DiskImage> image)
{
    Drive &d = drive_[size_t(n)];
    d.image = std::move(image);
    d.heads = d.image->geometry().heads;
    d.sectors = d.image->geometry().sectors;
}

void HdcAta::reset()
{
    control_ = 0;
    for (Drive &d : drive_)
        d.cylinder = 0;
    softReset();
    status_ = Ready | SeekDone;
    resetting_ = false;
    delay_ = 0;
}

void HdcAta::softReset()
{
    for (Drive &d : drive_) {
        if (d.image) {
            d.heads = d.image->geometry().heads;
            d.sectors = d.image->geometry().sectors;
        }
        d.multiple = 0;
    }
    status_ = Busy;
    error_ = 1;  // diagnostic code: no error
    count_ = sector_ = 1;
    cylinderLow_ = cylinderHigh_ = 0;
    driveHead_ = 0xA0;
    transfer_ = Transfer::None;
    irq_ = false;
    resetting_ = true;
    setDelay(2000);
}

void HdcAta::setDelay(int microseconds) { delay_ = microseconds * kClocksPerUs; }

void HdcAta::writeControl(uint8_t v)
{
    const uint8_t old = control_;
    control_ = v;
    if (v & 0x04) {
        softReset();
        delay_ = 0;  // held until the bit is cleared
    } else if (old & 0x04) {
        setDelay(2000);
    }
}

uint8_t HdcAta::status() const
{
    if (!selected())
        return 0;
    // The other drive has nothing to do with a block that is being transferred.
    return transfer_ != Transfer::None && !commanded() ? Ready | SeekDone : status_;
}

uint8_t HdcAta::read(int reg)
{
    // The registers are on the adapter and answer without a drive, which is how
    // IBM's BIOS recognises it. Only the status then comes up empty.
    switch (reg) {
    case 1: return error_;
    case 2: return count_;
    case 3: return sector_;
    case 4: return cylinderLow_;
    case 5: return cylinderHigh_;
    case 6: return driveHead_;
    case 7: irq_ = false; return status();
    }
    return 0xFF;
}

void HdcAta::write(int reg, uint8_t v)
{
    if (status_ & Busy)
        return;
    switch (reg) {
    case 1: features_ = v; break;
    case 2: count_ = v; break;
    case 3: sector_ = v; break;
    case 4: cylinderLow_ = v; break;
    case 5: cylinderHigh_ = v; break;
    case 6: driveHead_ = uint8_t(v | 0xA0); break;
    case 7: beginCommand(v); break;
    }
}

int64_t HdcAta::address() const
{
    const Drive &d = drive();
    int64_t lba;
    if (driveHead_ & 0x40) {
        lba = int64_t(driveHead_ & 0x0F) << 24 | cylinderHigh_ << 16 | cylinderLow_ << 8 | sector_;
    } else {
        const int head = driveHead_ & 0x0F;
        if (sector_ < 1 || sector_ > d.sectors || head >= d.heads)
            return -1;
        lba = (int64_t(cylinderHigh_ << 8 | cylinderLow_) * d.heads + head) * d.sectors + sector_ - 1;
    }
    return lba < d.image->geometry().totalSectors() ? lba : -1;
}

void HdcAta::advance()
{
    const Drive &d = drive();
    if (driveHead_ & 0x40) {
        if (++sector_ == 0 && ++cylinderLow_ == 0 && ++cylinderHigh_ == 0)
            driveHead_ = uint8_t((driveHead_ & 0xF0) | ((driveHead_ + 1) & 0x0F));
        return;
    }
    if (sector_++ < d.sectors)
        return;
    sector_ = 1;
    const int head = (driveHead_ & 0x0F) + 1;
    if (head < d.heads) {
        driveHead_ = uint8_t((driveHead_ & 0xF0) | head);
        return;
    }
    driveHead_ &= 0xF0;
    if (++cylinderLow_ == 0)
        ++cylinderHigh_;
}

int HdcAta::blockSize() const
{
    const bool multiple = command_ == ReadMultiple || command_ == WriteMultiple;
    return multiple ? std::min(left_, drive().multiple) : 1;
}

void HdcAta::beginCommand(uint8_t v)
{
    irq_ = false;
    error_ = 0;
    if (v == Diagnose)
        driveHead_ = 0xA0;
    Drive &d = drive();
    if (!d.image)
        return;
    transfer_ = Transfer::None;
    unit_ = driveHead_ >> 4 & 1;
    // The low bits of these are step rates and retry options.
    command_ = (v & 0xF0) == Recalibrate || (v & 0xF0) == Seek ? uint8_t(v & 0xF0)
               : (v >= Read && v < Read + 4) || (v >= Write && v < Write + 4) || (v & 0xFE) == Verify
                   ? uint8_t(v & 0xFE)
                   : v;
    left_ = count_ ? count_ : 256;
    status_ = Busy;

    int cylinder = cylinderHigh_ << 8 | cylinderLow_;
    if (driveHead_ & 0x40)
        cylinder = int(std::max<int64_t>(0, address()) / (int64_t(d.heads) * d.sectors));
    switch (command_) {
    case Recalibrate: cylinder = 0; break;
    case Read: case Read | kLong: case Write: case Write | kLong: case Verify: case Seek: case Format:
    case ReadMultiple: case WriteMultiple:
        break;
    default: cylinder = d.cylinder; break;
    }
    const int distance = std::abs(cylinder - d.cylinder);
    d.cylinder = cylinder;
    setDelay(400 + (distance ? 3000 + distance * 20 : 0));

    // Writes ask for their first block at once.
    if (command_ == Write || command_ == (Write | kLong) || command_ == WriteMultiple || command_ == Format) {
        if (command_ == WriteMultiple && !d.multiple)
            return;  // refused when the delay is over
        delay_ = 0;
        block_ = blockSize();
        length_ = block_ * kSectorSize + (command_ == (Write | kLong) ? 4 : 0);
        pos_ = 0;
        transfer_ = Transfer::Out;
        status_ = Ready | SeekDone | DataRequest;
    }
}

void HdcAta::complete(uint8_t error)
{
    error_ = error;
    status_ = uint8_t(Ready | SeekDone | (error ? Error : 0));
    transfer_ = Transfer::None;
    irq_ = true;
}

bool HdcAta::loadBlock()
{
    block_ = blockSize();
    for (int i = 0; i < block_; ++i) {
        const int64_t lba = address();
        if (lba < 0 || !drive().image->readSector(lba, &buffer_[size_t(i) * kSectorSize])) {
            complete(lba < 0 ? IdNotFound : BadBlock);
            return false;
        }
        if (--left_)
            advance();
        --count_;
    }
    active_ = true;
    length_ = block_ * kSectorSize;
    if (command_ == (Read | kLong)) {
        std::fill_n(&buffer_[size_t(length_)], 4, uint8_t(0));
        length_ += 4;
    }
    pos_ = 0;
    transfer_ = Transfer::In;
    status_ = Ready | SeekDone | DataRequest;
    irq_ = true;
    return true;
}

bool HdcAta::storeBlock()
{
    for (int i = 0; i < block_; ++i) {
        const int64_t lba = address();
        if (lba < 0 || !drive().image->writeSector(lba, &buffer_[size_t(i) * kSectorSize])) {
            complete(lba < 0 ? IdNotFound : BadBlock);
            return false;
        }
        if (--left_)
            advance();
        --count_;
    }
    active_ = true;
    return true;
}

void HdcAta::identify()
{
    const DiskGeometry &g = drive().image->geometry();
    std::array<uint16_t, 256> w{};
    auto text = [&w](size_t at, size_t words, const char *s) {
        const size_t n = std::strlen(s);
        for (size_t i = 0; i < words * 2; ++i) {
            const uint8_t c = uint8_t(i < n ? s[i] : ' ');
            w[at + i / 2] = uint16_t(w[at + i / 2] | c << (i & 1 ? 0 : 8));
        }
    };
    const uint32_t total = uint32_t(g.totalSectors());
    w[0] = 0x0040;  // fixed drive
    w[1] = uint16_t(std::min(g.cylinders, 16383));
    w[3] = uint16_t(g.heads);
    w[4] = uint16_t(g.sectors * kSectorSize);
    w[5] = kSectorSize;
    w[6] = uint16_t(g.sectors);
    text(10, 10, &drive() == &drive_[0] ? "FB0000001" : "FB0000002");
    w[20] = 1;
    w[21] = 1;
    w[22] = 4;
    text(23, 4, "1.0");
    text(27, 20, &drive() == &drive_[0] ? "fluxBox HARD DISK 0" : "fluxBox HARD DISK 1");
    w[47] = 0x8010;  // up to 16 sectors per interrupt
    w[49] = 0x0200;  // LBA
    w[51] = 0x0200;
    w[53] = 1;
    w[54] = uint16_t(std::min<int64_t>(total / uint32_t(drive().heads * drive().sectors), 16383));
    w[55] = uint16_t(drive().heads);
    w[56] = uint16_t(drive().sectors);
    const uint32_t current = uint32_t(w[54]) * w[55] * w[56];
    w[57] = uint16_t(current);
    w[58] = uint16_t(current >> 16);
    w[59] = uint16_t(drive().multiple ? 0x100 | drive().multiple : 0);
    w[60] = uint16_t(total);
    w[61] = uint16_t(total >> 16);
    for (size_t i = 0; i < 256; ++i) {
        buffer_[i * 2] = uint8_t(w[i]);
        buffer_[i * 2 + 1] = uint8_t(w[i] >> 8);
    }
    left_ = 0;
    length_ = kSectorSize;
    pos_ = 0;
    transfer_ = Transfer::In;
    status_ = Ready | SeekDone | DataRequest;
    irq_ = true;
}

// The mechanical part of a command is over.
void HdcAta::busyDone()
{
    if (resetting_) {
        resetting_ = false;
        status_ = Ready | SeekDone;
        return;
    }
    Drive &d = drive();
    if (transfer_ == Transfer::Out) {  // a block has arrived
        if (command_ == Format) {      // the interleave table; raw images need no marks
            complete(NoError);
            return;
        }
        if (!storeBlock())
            return;
        if (!left_) {
            complete(NoError);
            return;
        }
        block_ = blockSize();
        length_ = block_ * kSectorSize + (command_ == (Write | kLong) ? 4 : 0);
        pos_ = 0;
        status_ = Ready | SeekDone | DataRequest;
        irq_ = true;
        return;
    }

    switch (command_) {
    case ReadMultiple:
        if (!d.multiple) {
            complete(Aborted);
            break;
        }
        [[fallthrough]];
    case Read: case Read | kLong: loadBlock(); break;
    case Verify:
        for (; left_; --left_, --count_) {
            if (address() < 0) {
                complete(IdNotFound);
                return;
            }
            if (left_ > 1)
                advance();
        }
        complete(NoError);
        break;
    case Recalibrate: case FlushCache: case SetFeatures: complete(NoError); break;
    case Seek:
        complete(d.cylinder < d.image->geometry().totalSectors() / (int64_t(d.heads) * d.sectors) ? NoError : IdNotFound);
        break;
    case Diagnose:
        complete(NoError);
        error_ = 1;
        break;
    case SetParameters:
        if (count_) {
            d.sectors = count_;
            d.heads = (driveHead_ & 0x0F) + 1;
        }
        complete(NoError);
        break;
    case SetMultiple:
        if (count_ > 16 || (count_ & (count_ - 1))) {
            complete(Aborted);
        } else {
            d.multiple = count_;
            complete(NoError);
        }
        break;
    case Identify: identify(); break;
    default: complete(Aborted); break;
    }
}

uint16_t HdcAta::readData()
{
    if (transfer_ != Transfer::In || !(status_ & DataRequest) || !commanded())
        return 0xFFFF;
    const uint16_t v = uint16_t(buffer_[size_t(pos_)] | buffer_[size_t(pos_) + 1] << 8);
    pos_ += pos_ >= kSectorSize && command_ == (Read | kLong) ? 1 : 2;  // ECC comes a byte at a time
    if (pos_ >= length_) {
        transfer_ = Transfer::None;
        if (left_) {
            status_ = Busy;
            setDelay(250);
        } else {
            status_ = Ready | SeekDone;
        }
    }
    return v;
}

void HdcAta::writeData(uint16_t v)
{
    if (transfer_ != Transfer::Out || !(status_ & DataRequest) || !commanded())
        return;
    buffer_[size_t(pos_)] = uint8_t(v);
    buffer_[size_t(pos_) + 1] = uint8_t(v >> 8);
    pos_ += pos_ >= kSectorSize && command_ == (Write | kLong) ? 1 : 2;
    if (pos_ >= length_) {
        status_ = Busy;
        setDelay(250);
    }
}

void HdcAta::tick(int clocks)
{
    if (delay_ > 0 && (delay_ -= clocks) <= 0) {
        delay_ = 0;
        busyDone();
    }
}

} // namespace fb

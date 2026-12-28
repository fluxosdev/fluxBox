// AT fixed disk controller: the WD1003 register set that IBM's AT adapter
// introduced, with the ATA additions (IDENTIFY, LBA, multiple sectors) that let
// newer BIOSes find the drives by themselves.
#pragma once

#include "disk_image.h"
#include "quiet.h"

#include <array>
#include <cstdint>
#include <memory>

namespace fb {

class HdcAta {
public:
    static constexpr int kDrives = 2;

    void reset();
    void attach(int drive, std::unique_ptr<DiskImage> image);
    const DiskImage *image(int drive) const { return drive_[size_t(drive)].image.get(); }

    void tick(int clocks);
    int quietClocks() const { return delay_ > 0 ? quietFor(delay_) : kQuiet; }  // see quiet.h
    bool irq() const { return irq_ && !(control_ & 0x02); }

    uint8_t read(int reg);              // 1F1h-1F7h
    void write(int reg, uint8_t v);
    uint16_t readData();                // 1F0h
    void writeData(uint16_t v);
    uint8_t alternateStatus() const { return status(); }  // 3F6h
    void writeControl(uint8_t v);

    bool takeActivity() { const bool a = active_; active_ = false; return a; }

private:
    enum : uint8_t { Error = 0x01, DataRequest = 0x08, SeekDone = 0x10, Ready = 0x40, Busy = 0x80 };
    enum : uint8_t { NoError = 0, BadBlock = 0x80, IdNotFound = 0x10, Aborted = 0x04, Track0 = 0x02 };
    enum class Transfer { None, In, Out };

    struct Drive {
        std::unique_ptr<DiskImage> image;
        int heads = 0, sectors = 0;     // translation set by INITIALIZE DRIVE PARAMETERS
        int cylinder = 0;               // where the arm is
        int multiple = 0;               // sectors per interrupt for the MULTIPLE commands
    };

    Drive &drive() { return drive_[size_t(driveHead_ >> 4 & 1)]; }
    const Drive &drive() const { return drive_[size_t(driveHead_ >> 4 & 1)]; }
    const DiskImage *selected() const { return drive().image.get(); }
    // Programs can select the other drive in the middle of a transfer. Until they come
    // back, it stands still, so this is always true while a command is busy.
    bool commanded() const { return (driveHead_ >> 4 & 1) == unit_; }
    uint8_t status() const;
    void softReset();
    void beginCommand(uint8_t v);
    void busyDone();
    void complete(uint8_t error);
    int64_t address() const;            // -1 if outside the drive
    void advance();
    bool loadBlock();
    bool storeBlock();
    void identify();
    void setDelay(int microseconds);
    int blockSize() const;

    std::array<Drive, kDrives> drive_;
    uint8_t status_ = Ready | SeekDone, error_ = 1, control_ = 0;
    uint8_t features_ = 0, count_ = 1, sector_ = 1, cylinderLow_ = 0, cylinderHigh_ = 0, driveHead_ = 0xA0;
    uint8_t command_ = 0;
    int unit_ = 0;                      // the drive that got the command
    int left_ = 0;                      // sectors still to transfer
    int block_ = 1;                     // sectors in the current data block
    Transfer transfer_ = Transfer::None;
    std::array<uint8_t, kSectorSize * 128 + 4> buffer_{};
    int length_ = 0, pos_ = 0;
    int64_t delay_ = 0;
    bool irq_ = false, active_ = false, resetting_ = false;
};

} // namespace fb

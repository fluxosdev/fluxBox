// IBM Diskette Drive Adapter: NEC uPD765 controller plus the DOR latch, and on the
// AT the data rate register and disk change line that high-density drives need.
#pragma once

#include "disk_image.h"

#include <array>
#include <cstdint>
#include <memory>

namespace fb {

class Dma8237;

class Fdc765 {
public:
    static constexpr int kClockHz = 4772727;
    static constexpr int kDrives = 4;

    explicit Fdc765(Dma8237 &dma) : dma_(dma) {}

    void reset();
    void setDriveCount(int n) { driveCount_ = n; }
    void setDriveType(int drive, FloppyType type) { drive_[drive].type = type; }
    // The AT's adapter answers at 3F7h; the PC's always runs at 250 kbit/s.
    void setHighDensity(bool on) { highDensity_ = on; }
    void insert(int drive, std::unique_ptr<DiskImage> image)
    {
        drive_[drive].image = std::move(image);
        drive_[drive].changed = true;
    }
    void eject(int drive)
    {
        drive_[drive].image.reset();
        drive_[drive].changed = true;
    }
    const DiskImage *image(int drive) const { return drive_[drive].image.get(); }

    void tick(int clocks);
    int quietClocks() const;  // see quiet.h
    bool irq() const { return (dor_ & 0x08) && (commandIrq_ || seekIrq_); }

    uint8_t read(int port);               // port & 7
    void write(int port, uint8_t v);

    bool motorOn(int drive) const { return dor_ & (0x10 << drive); }
    // True if the drive transferred data since the last call.
    bool takeActivity(int drive) { const bool a = drive_[drive].active; drive_[drive].active = false; return a; }

private:
    enum class Phase { Command, Execute, Result };
    enum class Step { WaitDisk, WaitSector, Transfer, Finish };

    // A physical drive, and the controller's bookkeeping for one unit number.
    // They are separate because IBM left the 765's unit-select pins
    // unconnected: the DOR alone decides which drive is on the cable.
    struct Drive {
        std::unique_ptr<DiskImage> image;
        FloppyType type = FloppyType::DoubleDensity;
        int cylinder = 0;
        bool active = false;
        bool changed = true;    // until the heads step with a disk in place
    };
    struct Unit {
        uint8_t pcn = 0;        // present cylinder number
        int64_t seekClocks = 0;
        bool seeking = false;
        bool interrupt = false; // a Sense Interrupt result is waiting
        uint8_t st0 = 0;
    };

    void controllerReset();
    void beginCommand();
    void beginExecution();
    void startSeek(int target, bool recalibrate);
    int selectedDrive() const;  // -1 if none is selected with its motor on
    Drive &media() { return drive_[size_t(mediaDrive_)]; }
    const Drive &media() const { return drive_[size_t(mediaDrive_)]; }
    void enterResult(std::initializer_list<uint8_t> bytes);
    void finishTransfer(uint8_t st0Code, uint8_t st1, uint8_t st2);
    bool driveReady() const;
    bool rateMatches() const;
    int mediaCylinder() const;
    int64_t rotation() const;
    int dataRate() const;  // in kbit/s
    int64_t clocksPerByte() const;
    int64_t clocksUntilSector(int sector) const;
    int64_t clocksUntilIndex() const;
    void startSector();
    void sectorReached();
    void transferByte();
    void sectorDone();
    bool advanceSector();
    static int commandLength(uint8_t op);

    Dma8237 &dma_;
    std::array<Drive, kDrives> drive_;
    std::array<Unit, kDrives> units_;
    int driveCount_ = 2;
    bool highDensity_ = false;
    uint8_t rate_ = 2;                   // 0 = 500, 1 = 300, 2 = 250 kbit/s

    uint8_t dor_ = 0;
    Phase phase_ = Phase::Command;
    std::array<uint8_t, 9> cmd_{};
    int cmdLen_ = 0, cmdPos_ = 0;
    std::array<uint8_t, 7> result_{};
    int resultLen_ = 0, resultPos_ = 0;
    bool commandIrq_ = false, seekIrq_ = false;
    uint8_t stepRate_ = 0xC;

    // Execution state.
    Step step_ = Step::Finish;
    int64_t delay_ = 0;
    int64_t now_ = 0;                    // free-running clock, for rotation
    std::array<uint8_t, kSectorSize> buffer_{};
    int bufferPos_ = 0;
    int unit_ = 0, head_ = 0;
    int mediaDrive_ = 0;                 // drive a data command is working on
    uint8_t c_ = 0, h_ = 0, r_ = 0, n_ = 0, eot_ = 0;
    int formatLeft_ = 0;
    bool terminal_ = false;
    bool deletedMismatch_ = false;
};

} // namespace fb

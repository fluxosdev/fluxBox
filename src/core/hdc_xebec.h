// IBM Fixed Disk Adapter (Xebec) with up to two ST-506 drives.
#pragma once

#include "disk_image.h"

#include <array>
#include <cstdint>
#include <memory>

namespace fb {

class Dma8237;

class HdcXebec {
public:
    static constexpr int kDrives = 2;

    explicit HdcXebec(Dma8237 &dma) : dma_(dma) {}

    void reset();
    void attach(int drive, std::unique_ptr<DiskImage> image) { drive_[size_t(drive)] = std::move(image); }
    const DiskImage *image(int drive) const { return drive_[size_t(drive)].get(); }
    void setSwitches(uint8_t v) { switches_ = v; }

    void tick(int clocks);
    int quietClocks() const;  // see quiet.h
    bool irq() const { return irq_; }

    uint8_t read(int port);  // port & 3
    void write(int port, uint8_t v);

    bool takeActivity() { const bool a = active_; active_ = false; return a; }

private:
    enum class Phase { Idle, Command, Busy, DataIn, DataOut, Status };

    void controllerReset();
    void beginCommand();
    void busyDone();
    void complete(uint8_t error);
    void beginDataIn(int length);
    void beginDataOut(int length);
    void dataInDone();
    void dataOutDone();
    bool addressValid() const;
    bool nextSector();
    void formatTracks(bool wholeDrive);
    void pushByte(uint8_t v);

    Dma8237 &dma_;
    std::array<std::unique_ptr<DiskImage>, kDrives> drive_;
    uint8_t switches_ = 0xFF;

    Phase phase_ = Phase::Idle;
    uint8_t mask_ = 0;  // bit 0 DMA enable, bit 1 IRQ enable
    bool irq_ = false;
    bool active_ = false;
    std::array<uint8_t, 6> cmd_{};
    int cmdPos_ = 0;
    int unit_ = 0, head_ = 0, cylinder_ = 0, sector_ = 0, blocks_ = 0;
    std::array<int, kDrives> armCylinder_{};
    std::array<uint8_t, kSectorSize + 4> buffer_{};
    int length_ = 0, pos_ = 0;
    int64_t delay_ = 0;
    std::array<uint8_t, 4> sense_{};
    uint8_t completion_ = 0;
};

} // namespace fb

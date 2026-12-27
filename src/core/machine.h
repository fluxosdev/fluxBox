// The complete PC or PC/XT: system board, adapters and their wiring.
#pragma once

#include "config.h"
#include "cpu8088.h"
#include "dma8237.h"
#include "fdc765.h"
#include "hdc_xebec.h"
#include "keyboard.h"
#include "pic8259.h"
#include "pit8253.h"
#include "roms.h"
#include "speaker.h"
#include "video.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace fb {

class Machine final : private CpuBus {
public:
    static constexpr int kClockHz = 4772727;

    // `roms` must satisfy ok(). Disk images named in the config are opened
    // here; ones that fail are left out and described in diskErrors().
    Machine(const MachineConfig &config, SystemRoms roms);

    void reset();                 // power cycle
    void run(int64_t clocks);     // advance by at least this many CPU clocks
    int64_t clock() const { return clock_; }

    void key(uint8_t scancode, bool pressed) { keyboard_.keyEvent(scancode, pressed); }

    bool insertFloppy(int drive, const std::filesystem::path &image, bool writeProtect,
                      std::string &error);
    void ejectFloppy(int drive) { fdc_.eject(drive); }
    const DiskImage *floppy(int drive) const { return fdc_.image(drive); }
    const DiskImage *hardDisk(int drive) const { return hdc_.image(drive); }
    const std::vector<std::string> &diskErrors() const { return diskErrors_; }

    const VideoCard &video() const { return *video_; }
    std::vector<int16_t> takeAudio() { return speaker_.take(); }
    bool takeFloppyActivity(int drive) { return fdc_.takeActivity(drive); }
    bool takeHardDiskActivity() { return hdc_.takeActivity(); }

    uint8_t peek(uint32_t address) const;  // side-effect free
    const Cpu8088 &cpu() const { return cpu_; }

private:
    uint8_t memRead(uint32_t addr) override;
    void memWrite(uint32_t addr, uint8_t value) override;
    uint8_t ioRead(uint16_t port) override;
    void ioWrite(uint16_t port, uint8_t value) override;
    bool interruptPending() override { return pic_.pending(); }
    uint8_t interruptAcknowledge() override { return pic_.acknowledge(); }

    void attachHardDisks();
    void tickDevices(int clocks);
    void updateIrqs();
    uint8_t readPortA() const;
    uint8_t readPortC() const;
    void writePortB(uint8_t v);

    MachineConfig config_;
    SystemRoms roms_;
    std::vector<uint8_t> ram_;

    Cpu8088 cpu_;
    Pic8259 pic_;
    Pit8253 pit_;
    Dma8237 dma_;
    Keyboard keyboard_;
    Speaker speaker_;
    Fdc765 fdc_;
    HdcXebec hdc_;
    std::unique_ptr<VideoCard> video_;
    std::vector<std::string> diskErrors_;

    uint8_t portB_ = 0;
    uint8_t ppiControl_ = 0x9B;
    uint8_t switches1_ = 0, switches2_ = 0;
    bool timer1Out_ = false;
    int pitPhase_ = 0;
    int waitStates_ = 0;
    int64_t clock_ = 0;
};

} // namespace fb

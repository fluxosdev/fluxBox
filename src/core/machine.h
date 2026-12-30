// The complete PC, PC/XT, PC/AT or 386 or 486 clone: system board, adapters and their wiring.
#pragma once

#include "config.h"
#include "cdrom_atapi.h"
#include "cmos_rtc.h"
#include "cpu286.h"
#include "cpu386.h"
#include "cpu8088.h"
#include "dma8237.h"
#include "fdc765.h"
#include "fpu8087.h"
#include "hdc_ata.h"
#include "hdc_xebec.h"
#include "kbc8042.h"
#include "keyboard.h"
#include "ne2000.h"
#include "pic8259.h"
#include "pit8253.h"
#include "roms.h"
#include "serial_devices.h"
#include "sound_blaster.h"
#include "speaker.h"
#include "uart8250.h"
#include "video.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace fb {

class Machine final : private CpuBus {
public:
    // Time is counted in clocks of the 4.77 MHz system bus on every machine; an
    // AT's faster processor is converted to it.
    static constexpr int kClockHz = 4772727;

    // `roms` must satisfy ok(). Disk images named in the config are opened
    // here; ones that fail are left out and described in diskErrors().
    Machine(const MachineConfig &config, SystemRoms roms);
    ~Machine();  // stores the CMOS memory
    Machine(const Machine &) = delete;
    Machine &operator=(const Machine &) = delete;

    // Where the CMOS memory will be stored from now on.
    void setCmosFile(const std::filesystem::path &file) { config_.cmosFile = file; }
    void reset();                 // power cycle
    void run(int64_t clocks);     // advance by at least this many bus clocks
    int64_t clock() const { return clock_; }

    // Scancodes of the XT, and Kbc8042::kExtended for the keys that came later.
    void key(uint16_t scancode, bool pressed);
    // Relative motion of the mouse; button bit 0 is left, bit 1 right, bit 2 the middle.
    void moveMouse(int dx, int dy, int buttons);
    bool hasMouse() const { return mouse_ || kbc_.hasMouse(); }

    bool insertFloppy(int drive, const std::filesystem::path &image, bool writeProtect,
                      std::string &error);
    void ejectFloppy(int drive) { fdc_.eject(drive); }
    const DiskImage *floppy(int drive) const { return fdc_.image(drive); }
    const DiskImage *hardDisk(int drive) const { return at_ ? ata_.image(drive) : hdc_.image(drive); }
    // These need the CD-ROM drive to be there; cd() is null without it, too.
    bool insertCd(const std::filesystem::path &image, std::string &error);
    void ejectCd() { cdrom_->eject(); }
    const CdImage *cd() const { return cdrom_ ? cdrom_->disc() : nullptr; }
    // Disk images and serial output files that could not be opened, and other parts of
    // the configuration the host does not allow.
    const std::vector<std::string> &diskErrors() const { return diskErrors_; }

    const VideoCard &video() const { return *video_; }
    std::vector<int16_t> takeAudio();
    bool takeFloppyActivity(int drive) { return fdc_.takeActivity(drive); }
    bool takeHardDiskActivity() { return at_ ? ata_.takeActivity() : hdc_.takeActivity(); }
    bool takeCdActivity() { return cdrom_ && cdrom_->takeActivity(); }

    uint8_t peek(uint32_t address) const;  // side-effect free
    uint16_t codeSegment() const;
    uint32_t instructionPointer() const { return cpu32_ ? cpu386_.s.eip : at_ ? cpu286_.s.ip : cpu_.ip; }
    uint8_t postCode() const { return pages_[0]; }  // last value an AT BIOS wrote to port 80h

private:
    uint8_t memRead(uint32_t addr) override;
    void memWrite(uint32_t addr, uint8_t value) override;
    uint8_t ioRead(uint16_t port) override;
    void ioWrite(uint16_t port, uint8_t value) override;
    uint16_t ioRead16(uint16_t port) override;
    void ioWrite16(uint16_t port, uint16_t value) override;
    bool interruptPending() override { return pic_.pending(); }
    uint8_t interruptAcknowledge() override;
    uint8_t *directPage(uint32_t addr, bool write) override;
    int takeWaitClocks() override;

    // An AT holds the 21st address line low until software opens the gate.
    bool a20() const { return kbc_.a20() || (port92_ & 0x02); }
    // On Compaq's board that only concerns the second megabyte: the BIOS of 01/28/88 uses its
    // copy below 16 MB with the gate closed.
    uint32_t gated(uint32_t addr) const
    {
        return at_ && !a20() && (!compaq_ || addr >> 20 == 1) ? addr & ~0x100000u : addr;
    }
    void resetProcessor();
    void holdBusy(bool on);

    // Where an address is in ram_, or kNoRam.
    static constexpr size_t kNoRam = SIZE_MAX;
    size_t ramAt(uint32_t addr, bool write) const;
    // IBM's board repeats the timer up to port 5Fh. Compaq's has another one from 48h on, which
    // slows the processor down for old games and is not emulated.
    bool ownTimer(uint16_t port) const { return !compaq_ || port < 0x44; }
    uint8_t readCompaqRegister(uint32_t addr) const;
    void writeCompaqRegister(uint32_t addr, uint8_t value);

    // The bus itself, as DMA sees it: no A20 gate.
    uint8_t busRead(uint32_t addr);
    void busWrite(uint32_t addr, uint8_t value);
    void attachSerialPorts();
    void attachHardDisks();
    void attachAtHardDisks();
    void loadCmos();
    void setSwitches();
    void wait(int busClocks);
    void tickDevices(int clocks, int videoClocks);
    void tickTimer(int ticks);
    void tickVideo();
    void catchUp();
    void beforePortAccess();
    bool halted() const { return cpu32_ ? cpu386_.halted() : at_ ? cpu286_.halted() : cpu_.halted(); }
    void skipIdle(int stepClocks, int64_t end);
    int quietClocks() const;
    void updateIrqs();
    void updateFpu(int cpuClocks);
    uint8_t readPortA() const;
    uint8_t readPortC() const;
    void writePortB(uint8_t v);
    uint8_t readAtBoard(uint16_t port);
    void writeAtBoard(uint16_t port, uint8_t v);
    uint8_t readXtBoard(uint16_t port);
    void writeXtBoard(uint16_t port, uint8_t v);
    uint8_t readCard(uint16_t port);
    void writeCard(uint16_t port, uint8_t v);
    bool ownsFm(uint16_t port) const { return sound_ && (port & 0x3FE) == 0x388; }
    bool ownsSound(uint16_t port) const { return sound_ && (port & 0x3F0) == config_.soundBlaster.port; }
    bool ownsNetwork(uint16_t port) const { return network_ && (port & 0x3E0) == config_.network.port; }
    // The ports that move a whole word at once.
    bool isDiskData(uint16_t port) const { return at_ && (port & 0x3FF) == 0x1F0; }
    bool isCdData(uint16_t port) const { return cdrom_ && (port & 0x3FF) == 0x170; }
    bool isNetworkData(uint16_t port) const
    {
        return at_ && ownsNetwork(port) && network_->takesWords(port % Ne2000::kPorts);
    }

    MachineConfig config_;
    SystemRoms roms_;
    const bool at_;               // an 80286, 80386 or 80486 machine with the AT's board
    const bool cpu32_;
    bool recompiling_ = false;
    std::vector<uint8_t> ram_;    // base memory, then extended memory
    size_t baseBytes_ = 0;
    const bool compaq_;           // with the memory controller of the Deskpro 386
    size_t extendedAt_ = 0;       // where in ram_ the memory from 1 MB up starts
    uint8_t compaqRelocation_ = 0xFF, compaqSetup_ = 0;
    std::vector<uint8_t> shadow_; // RAM at C8000-FFFFF in place of the ROMs; empty if not used

    Cpu8088 cpu_;
    Cpu286 cpu286_;
    Cpu386 cpu386_;
    std::unique_ptr<Fpu> fpu_;    // null: an empty socket
    Pic8259 pic_, pic2_;
    Pit8253 pit_;
    Dma8237 dma_, dma2_;
    Keyboard keyboard_;
    Kbc8042 kbc_;
    CmosRtc cmos_;
    Speaker speaker_;
    std::unique_ptr<SoundBlaster> sound_;       // null if there is none
    std::vector<int16_t> beeps_, music_, cdMusic_;  // not mixed yet
    std::unique_ptr<Ne2000> network_;           // null if there is none
    Fdc765 fdc_;
    HdcXebec hdc_;
    HdcAta ata_;
    std::unique_ptr<CdromAtapi> cdrom_;         // null if there is none
    std::array<Uart8250, 2> uart_;
    SerialMouse *mouse_ = nullptr;  // owned by its serial port
    std::unique_ptr<VideoCard> video_;
    std::vector<std::string> diskErrors_;

    bool fpuInterrupt_ = false;   // the coprocessor's error output, to find its edges
    bool fpuLatch_ = false;       // the AT keeps the processor waiting and IRQ 13 active
    bool nmiEnabled_ = false;     // port A0h of the PC and XT
    uint8_t portB_ = 0;
    uint8_t port92_ = 0;          // the PS/2's fast A20 gate and reset, on 386 and 486 boards
    bool gateOpen_ = false;       // a20(), as the processor last saw it
    uint8_t ppiControl_ = 0x9B;
    uint8_t switches1_ = 0, switches2_ = 0;
    bool timer0Out_ = false, timer1Out_ = false;  // as the board last saw them
    bool refreshToggle_ = false;
    std::array<uint8_t, 16> pages_{};  // the AT's page registers, readable and all 8 bits
    int cpuHz_ = kClockHz;
    int batch_ = 0;                    // CPU clocks the recompiler may run between looks at the devices
    int64_t cpuPhase_ = 0;             // CPU clocks not yet converted, times kClockHz
    int pitPhase_ = 0;
    int ioWait_ = 1;                   // CPU clocks the board adds to an I/O cycle
    int waitStates_ = 0;               // in CPU clocks
    int64_t clock_ = 0;
    // The devices are not brought up to date after every instruction, but when one of
    // them has something to do or is accessed.
    int owed_ = 0;                     // bus clocks that they have not seen yet
    int videoSeen_ = 0;                // the part of them that the video card has seen
    int quiet_ = 0;                    // they need attention when owed_ gets here
};

} // namespace fb

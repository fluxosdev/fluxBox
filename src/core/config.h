// Machine configuration. Plain data: loading and saving lives in the UI layer.
#pragma once

#include "disk_image.h"

#include <array>
#include <filesystem>
#include <string>
#include <vector>

namespace fb {

enum class MachineType { Pc5150, Xt5160, XtClone, At5170, Generic286, Generic386, Generic486 };  // clones share the IBM hardware
enum class VideoType { Mda, Cga, Ega, Vga };

enum class BiosVersion {
    Pc1981Apr,  // 04/24/81, 5150 rev 1
    Pc1981Oct,  // 10/19/81, 5150 rev 2
    Pc1982Oct,  // 10/27/82, 5150 rev 3: first PC BIOS that scans for adapter ROMs
    Xt1982Nov,  // 11/08/82, 5160 as sold in 1983
    Xt1986Jan,  // 01/10/86
    Xt1986May,  // 05/09/86
    GlaPc,      // GLaBIOS, open source, shipped with fluxBox
    GlaXt,
    GlaClone,   // GLaBIOS for clone boards
    At1984Jan,  // 01/10/84, 5170 at 6 MHz
    At1985Jun,  // 06/10/85, 5170 at 6 MHz, adds 720 KB drives
    At1985Nov,  // 11/15/85, 5170 at 8 MHz, adds 1.44 MB drives
    AtlasAt,    // Atlas 286, open source, shipped with fluxBox: build for the 5170
    Atlas286,   // Atlas 286 for 286 clone boards
    SeaBios,    // SeaBIOS, open source, shipped with fluxBox; needs a 386 or 486
    Compaq1986Sep,  // 09/04/86, Compaq Deskpro 386; these come with that machine's memory board
    Compaq1988Jan,  // 01/28/88
    Compaq1988May,  // 05/10/88
    Compaq1989Apr,  // 04/14/89
};

struct FloppyConfig {
    std::filesystem::path image;
    bool writeProtect = false;
    FloppyType type = FloppyType::M1_2;  // of the drive; only AT-class machines have a choice
};

struct HardDiskConfig {
    std::filesystem::path image;
    int cylinders = 0;  // 0 = detect from the image
    int heads = 0;
    int sectors = 0;    // 0 = 17, the only choice outside AT-class machines
};

// An IDE CD-ROM drive on the secondary channel: ports 170h-177h and 376h, IRQ 15.
struct CdromConfig {
    bool fitted = false;
    std::filesystem::path image;  // the disc in it; may be empty
};

enum class SerialType { None, Open, Mouse, File };  // Open: a port with nothing plugged in

struct SerialConfig {
    SerialType type = SerialType::None;
    std::filesystem::path file;  // receives what the machine sends, for SerialType::File
};

// A Sound Blaster 1.0. Its jumpers choose the ports and the interrupt; it always uses DMA channel 1.
struct SoundBlasterConfig {
    bool fitted = false;
    int port = 0x220;  // 210h to 260h
    int irq = 7;       // 2, 3, 5 or 7
};

// An NE2000, or an NE1000 in the 8-bit slots of the PC and XT. Its jumpers choose the ports and the interrupt.
struct NetworkCardConfig {
    bool fitted = false;
    int port = 0x300;       // 280h, 300h, 320h, 340h or 360h
    int irq = 3;            // see networkIrqs()
    bool connected = true;  // to the outside, by SLiRP
};

struct MachineConfig {
    MachineType machine = MachineType::Xt5160;
    BiosVersion bios = BiosVersion::Xt1982Nov;
    std::filesystem::path customBios;  // overrides `bios` when set
    int cpuMhz = 0;                    // 0 = what the machine and BIOS were made for
    bool fpu = false;                  // a math coprocessor to go with the processor; an 80486 without one is an SX
    bool recompiler = false;           // translate a 386's or 486's programs into host code; other machines ignore it
    int ramKb = 256;
    VideoType video = VideoType::Cga;
    std::filesystem::path customVideoBios;  // overrides the EGA's or VGA's own ROM when set
    int floppyDrives = 1;
    std::array<FloppyConfig, 2> floppies;
    std::array<HardDiskConfig, 2> hardDisks;
    CdromConfig cdrom;                      // ignored by machines without 16-bit slots
    std::array<SerialConfig, 2> serial;     // COM1, COM2
    bool ps2Mouse = false;                  // ignored by boards without hasMousePort()
    SoundBlasterConfig soundBlaster;
    NetworkCardConfig network;
    std::filesystem::path romDirectory;
    std::filesystem::path cmosFile;         // keeps the AT's battery-backed memory; may be empty

    bool hasHardDisk() const { return !hardDisks[0].image.empty() || !hardDisks[1].image.empty(); }
    // Built like an AT: an 80286 or later with the AT's board.
    bool isAt() const { return machine == MachineType::At5170 || machine == MachineType::Generic286 || is32Bit(); }
    bool is32Bit() const { return machine == MachineType::Generic386 || is486(); }
    bool is486() const { return machine == MachineType::Generic486; }
    // Compaq's BIOS drives the memory controller of the Deskpro 386, so the board gets one.
    bool hasCompaqBoard() const;
    // Has a connector for a PS/2 mouse next to the keyboard's.
    bool hasMousePort() const { return is32Bit() && !hasCompaqBoard(); }
    bool hasPs2Mouse() const { return ps2Mouse && hasMousePort(); }
    bool hasCdrom() const { return cdrom.fitted && isAt(); }
    const char *fpuName() const { return is486() ? "80486DX" : is32Bit() ? "80387" : isAt() ? "80287" : "8087"; }
    // The clock of an 80286 or later in MHz, with the default filled in.
    int clockMhz() const;
    FloppyType floppyType(int drive) const
    {
        return isAt() ? floppies[size_t(drive)].type : FloppyType::DoubleDensity;
    }
};

struct BiosInfo {
    BiosVersion version;
    MachineType machine;
    const char *key;   // stable identifier used in config files
    const char *name;
    int minRamKb, maxRamKb;
    int ramStepKb;
    bool adapterRoms;  // initialises adapter ROMs, needed for hard disks, EGA and VGA
    int mhz = 0;       // the clock an AT BIOS was made for
    int maxMhz = 0;    // IBM's stop with an error on a faster processor; 0 = no limit

    // IBM's AT BIOSes also run on a compatible 286 board, Atlas 286 on a 386 and SeaBIOS on a 486.
    bool fits(MachineType m) const;
};

const std::vector<BiosInfo> &biosList();
const BiosInfo &biosInfo(BiosVersion v);
BiosVersion defaultBios(MachineType machine);
bool isAtlas(BiosVersion v);
bool isCompaq(BiosVersion v);

// RAM sizes the machine's switches and BIOS can represent. On an AT, sizes above
// 640 KB are 640 KB of base memory plus the rest from 1 MB up.
std::vector<int> ramSizes(BiosVersion bios);
// Clock choices in MHz that the BIOS accepts; empty if the machine only comes in
// one speed. `maxMhz` is BiosInfo::maxMhz, or 0 for a custom BIOS.
std::vector<int> cpuSpeeds(MachineType machine, int maxMhz);

// The interrupts that a network card can use. The slots of an AT have more of them.
std::vector<int> networkIrqs(bool at);

struct ConfigIssue {
    bool fatal;
    std::string message;
};
std::vector<ConfigIssue> validate(const MachineConfig &config);

// False if a running machine has to be restarted to turn `a` into `b`. Other
// diskettes and CDs do not take that.
bool sameHardware(const MachineConfig &a, const MachineConfig &b);

} // namespace fb

#include "config.h"

#include <algorithm>

namespace fb {

const std::vector<BiosInfo> &biosList()
{
    static const std::vector<BiosInfo> list = {
        {BiosVersion::Pc1981Apr, MachineType::Pc5150, "pc-1981-04-24", "04/24/81 (first release)", 16, 544, 32, false},
        {BiosVersion::Pc1981Oct, MachineType::Pc5150, "pc-1981-10-19", "10/19/81", 16, 544, 32, false},
        {BiosVersion::Pc1982Oct, MachineType::Pc5150, "pc-1982-10-27", "10/27/82 (hard disk support)", 16, 640, 32, true},
        {BiosVersion::Xt1982Nov, MachineType::Xt5160, "xt-1982-11-08", "11/08/82 (original)", 64, 640, 64, true},
        {BiosVersion::Xt1986Jan, MachineType::Xt5160, "xt-1986-01-10", "01/10/86", 256, 640, 64, true},
        {BiosVersion::Xt1986May, MachineType::Xt5160, "xt-1986-05-09", "05/09/86", 256, 640, 64, true},
        {BiosVersion::GlaPc, MachineType::Pc5150, "glabios-pc", "GLaBIOS 0.8.0 (open source)", 16, 640, 32, true},
        {BiosVersion::GlaXt, MachineType::Xt5160, "glabios-xt", "GLaBIOS 0.8.0 (open source)", 64, 640, 64, true},
        {BiosVersion::GlaClone, MachineType::XtClone, "glabios-clone", "GLaBIOS 0.8.0 (open source)", 64, 640, 64, true},
        {BiosVersion::At1984Jan, MachineType::At5170, "at-1984-01-10", "01/10/84 (original)", 256, 8192, 0, true, 6, 10},
        {BiosVersion::At1985Jun, MachineType::At5170, "at-1985-06-10", "06/10/85", 256, 8192, 0, true, 6, 6},
        {BiosVersion::At1985Nov, MachineType::At5170, "at-1985-11-15", "11/15/85 (8 MHz model)", 256, 8192, 0, true, 8, 8},
        {BiosVersion::AtlasAt, MachineType::At5170, "atlas-at", "Atlas 286 0.91 (open source)", 256, 8192, 0, true, 8},
        {BiosVersion::Atlas286, MachineType::Generic286, "atlas-286", "Atlas 286 0.91 (open source)", 640, 8192, 0, true, 12},
        {BiosVersion::SeaBios, MachineType::Generic386, "seabios", "SeaBIOS 1.16.3 (open source)", 1024, 65536, 0, true, 33},
        {BiosVersion::Compaq1986Sep, MachineType::Generic386, "compaq-1986-09-04", "Compaq Deskpro 386, 09/04/86 (experimental)", 1024, 8192, 0, true, 16},
        {BiosVersion::Compaq1988Jan, MachineType::Generic386, "compaq-1988-01-28", "Compaq Deskpro 386, 01/28/88 (experimental)", 1024, 8192, 0, true, 16},
        {BiosVersion::Compaq1988May, MachineType::Generic386, "compaq-1988-05-10", "Compaq Deskpro 386, 05/10/88 (experimental)", 1024, 8192, 0, true, 16},
        {BiosVersion::Compaq1989Apr, MachineType::Generic386, "compaq-1989-04-14", "Compaq Deskpro 386, 04/14/89 (experimental)", 1024, 8192, 0, true, 16},
    };
    return list;
}

const BiosInfo &biosInfo(BiosVersion v)
{
    const auto &list = biosList();
    return *std::find_if(list.begin(), list.end(), [v](const BiosInfo &b) { return b.version == v; });
}

bool BiosInfo::fits(MachineType m) const
{
    return m == machine || (m == MachineType::Generic286 && machine == MachineType::At5170 && !isAtlas(version))
           || (m == MachineType::Generic386 && version == BiosVersion::Atlas286)
           || (m == MachineType::Generic486 && version == BiosVersion::SeaBios);
}

bool isAtlas(BiosVersion v) { return v == BiosVersion::AtlasAt || v == BiosVersion::Atlas286; }

bool isCompaq(BiosVersion v)
{
    return v == BiosVersion::Compaq1986Sep || v == BiosVersion::Compaq1988Jan || v == BiosVersion::Compaq1988May
           || v == BiosVersion::Compaq1989Apr;
}

bool MachineConfig::hasCompaqBoard() const
{
    return machine == MachineType::Generic386 && customBios.empty() && isCompaq(bios);
}

int MachineConfig::clockMhz() const
{
    if (cpuMhz)
        return cpuMhz;
    if (is486())
        return 66;
    return biosInfo(is32Bit() && !isCompaq(bios) ? BiosVersion::SeaBios : bios).mhz;
}

BiosVersion defaultBios(MachineType machine)
{
    switch (machine) {
    case MachineType::Pc5150: return BiosVersion::Pc1981Oct;
    case MachineType::Xt5160: return BiosVersion::Xt1982Nov;
    case MachineType::XtClone: return BiosVersion::GlaClone;
    case MachineType::At5170: return BiosVersion::At1985Nov;
    case MachineType::Generic286: return BiosVersion::Atlas286;
    case MachineType::Generic386: case MachineType::Generic486: break;
    }
    return BiosVersion::SeaBios;
}

std::vector<int> ramSizes(BiosVersion bios)
{
    const BiosInfo &info = biosInfo(bios);
    std::vector<int> sizes;
    if (info.mhz) {
        for (int kb : {256, 512, 640, 1024, 2048, 3072, 4096, 8192, 16384, 32768, 65536})
            if (kb >= info.minRamKb && kb <= info.maxRamKb)
                sizes.push_back(kb);
        return sizes;
    }
    for (int kb = 16; kb < 64; kb += 16)  // the PC's 16 KB chip banks
        if (kb >= info.minRamKb)
            sizes.push_back(kb);
    for (int kb = 64; kb <= info.maxRamKb; kb += info.ramStepKb)
        if (kb >= info.minRamKb)
            sizes.push_back(kb);
    return sizes;
}

std::vector<int> cpuSpeeds(MachineType machine, int maxMhz)
{
    std::vector<int> speeds;
    if (machine == MachineType::At5170)
        speeds = {6, 8};
    else if (machine == MachineType::Generic286)
        speeds = {6, 8, 10, 12, 16, 20, 25};
    else if (machine == MachineType::Generic386)
        speeds = {16, 20, 25, 33, 40};
    else if (machine == MachineType::Generic486)
        speeds = {25, 33, 50, 66, 100};
    std::erase_if(speeds, [maxMhz](int mhz) { return maxMhz && mhz > maxMhz; });
    return speeds;
}

std::vector<int> networkIrqs(bool at)
{
    if (at)
        return {2, 3, 4, 5, 7, 10, 11, 12, 15};
    return {2, 3, 4, 5, 7};
}

namespace {
// The part of the machine other than its sound and network cards that uses an interrupt, or null.
const char *irqUser(const MachineConfig &c, int irq)
{
    if (irq == 4 && c.serial[0].type != SerialType::None)
        return "COM1";
    if (irq == 3 && c.serial[1].type != SerialType::None)
        return "COM2";
    if (irq == 5 && !c.isAt() && c.hasHardDisk())
        return "the hard disk adapter";
    if (irq == 2 && (c.video == VideoType::Ega || c.video == VideoType::Vga))
        return "the display adapter";
    if (irq == 12 && c.hasPs2Mouse())
        return "the PS/2 mouse";
    if (irq == 15 && c.hasCdrom())
        return "the CD-ROM drive";
    return nullptr;
}
} // namespace

std::vector<ConfigIssue> validate(const MachineConfig &c)
{
    std::vector<ConfigIssue> issues;
    const BiosInfo &bios = biosInfo(c.bios);

    if (c.customBios.empty() && !bios.fits(c.machine))
        issues.push_back({true, "The selected BIOS belongs to another machine."});

    const std::vector<int> sizes = ramSizes(c.bios);
    if (std::find(sizes.begin(), sizes.end(), c.ramKb) == sizes.end())
        issues.push_back({true, std::to_string(c.ramKb) + " KB of RAM is not possible on this machine. "
                                "With this BIOS it takes " + std::to_string(sizes.front()) + " to "
                                + std::to_string(sizes.back()) + " KB."});

    if (c.isAt()) {
        const std::vector<int> speeds = cpuSpeeds(c.machine, c.customBios.empty() ? bios.maxMhz : 0);
        // No speed suits a BIOS for much slower machines, but that it does not fit is reported above.
        if (!speeds.empty() && std::find(speeds.begin(), speeds.end(), c.clockMhz()) == speeds.end())
            issues.push_back({true, "The processor cannot run at " + std::to_string(c.clockMhz())
                                        + " MHz: with this machine and BIOS it takes " + std::to_string(speeds.front())
                                        + " to " + std::to_string(speeds.back()) + " MHz."});
    }

    if (c.floppyDrives < 0 || c.floppyDrives > 2)
        issues.push_back({true, "The machine can have 0, 1 or 2 floppy drives."});
    if (c.floppyDrives == 0 && (c.machine == MachineType::Xt5160 || c.machine == MachineType::XtClone))
        issues.push_back({true, "An XT needs at least one floppy drive: its power-on test "
                                "always checks the diskette adapter."});
    if (c.floppyDrives == 0 && bios.machine == MachineType::At5170 && c.customBios.empty() && !isAtlas(c.bios))
        issues.push_back({true, "IBM's AT BIOS needs at least one floppy drive. Atlas can start without."});
    for (int i = 0; c.isAt() && c.customBios.empty() && i < std::min(c.floppyDrives, 2); ++i) {
        const FloppyType type = c.floppies[size_t(i)].type;
        const bool small = type == FloppyType::K720 || type == FloppyType::M1_44;
        if ((c.bios == BiosVersion::At1984Jan && small)
            || (c.bios == BiosVersion::At1985Jun && type == FloppyType::M1_44))
            issues.push_back({false, std::string("This BIOS is older than ") + floppyTypeName(type)
                                         + " drives. Choose the 11/15/85 BIOS or Atlas to use one."});
    }

    for (int i = 0; c.hasCompaqBoard() && c.bios == BiosVersion::Compaq1986Sep && i < std::min(c.floppyDrives, 2); ++i)
        if (c.floppies[size_t(i)].type == FloppyType::M1_44)
            issues.push_back({false, "This BIOS is older than 1.44M drives and cannot start from them. Choose a later one "
                                     "or a 1.2M drive."});

    for (size_t i = 0; i < c.hardDisks.size(); ++i) {
        const HardDiskConfig &d = c.hardDisks[i];
        if (d.image.empty())
            continue;
        const bool automatic = d.cylinders == 0 && d.heads == 0;
        const bool sectorsFit = c.isAt() ? d.sectors >= 0 && d.sectors <= 63 : d.sectors == 0 || d.sectors == 17;
        if (!automatic && (d.cylinders < 1 || d.cylinders > 1024 || d.heads < 1 || d.heads > 16 || !sectorsFit))
            issues.push_back({true, "Hard disk " + std::to_string(i + 1) + ": geometry must be 1-1024 cylinders, "
                                        "1-16 heads and " + (c.isAt() ? "1-63" : "17") + " sectors per track."});
    }
    if (c.hardDisks[0].image.empty() && !c.hardDisks[1].image.empty())
        issues.push_back({true, "Hard disk 2 needs a hard disk 1: the BIOS only looks "
                                "for a second drive after finding the first."});
    if (c.customBios.empty() && !bios.adapterRoms) {
        if (c.hasHardDisk())
            issues.push_back({false, "The 1981 PC BIOS revisions do not initialise adapter ROMs, so the "
                                     "hard disk will not be visible. Choose the 10/27/82 BIOS to use it."});
        if (c.video == VideoType::Ega || c.video == VideoType::Vga)
            issues.push_back({true, "The 1981 PC BIOS revisions do not initialise adapter ROMs, which the EGA and "
                                    "VGA need to show a picture. Choose the 10/27/82 BIOS to use it."});
    }

    if (c.customBios.empty() && c.bios == BiosVersion::SeaBios && c.video != VideoType::Ega && c.video != VideoType::Vga)
        issues.push_back({true, "SeaBIOS leaves the screen to the BIOS on the video card, which MDA and CGA do not have. "
                                "Choose VGA, EGA or another BIOS."});

    if (c.serial[0].type == SerialType::Mouse && c.serial[1].type == SerialType::Mouse)
        issues.push_back({true, "Only one serial port can have the mouse."});
    else if (c.hasPs2Mouse() && (c.serial[0].type == SerialType::Mouse || c.serial[1].type == SerialType::Mouse))
        issues.push_back({true, "The machine can have a PS/2 mouse or a serial mouse, but not both."});
    for (size_t i = 0; i < c.serial.size(); ++i)
        if (c.serial[i].type == SerialType::File && c.serial[i].file.empty())
            issues.push_back({true, "COM" + std::to_string(i + 1) + ": choose the file to record to."});

    if (const SoundBlasterConfig &s = c.soundBlaster; s.fitted) {
        if (s.port < 0x210 || s.port > 0x260 || s.port % 16)
            issues.push_back({true, "The Sound Blaster's ports start at 210h, 220h, 230h, 240h, 250h or 260h."});
        if (s.irq != 2 && s.irq != 3 && s.irq != 5 && s.irq != 7)
            issues.push_back({true, "The Sound Blaster can use IRQ 2, 3, 5 or 7."});
        if (const char *other = irqUser(c, s.irq))
            issues.push_back({false, "The Sound Blaster and " + std::string(other) + " both use IRQ "
                                         + std::to_string(s.irq) + ". Choose another one if either does not work."});
    }

    if (const NetworkCardConfig &n = c.network; n.fitted) {
        const std::vector<int> irqs = networkIrqs(c.isAt());
        if (n.port != 0x280 && n.port != 0x300 && n.port != 0x320 && n.port != 0x340 && n.port != 0x360)
            issues.push_back({true, "The network card's ports start at 280h, 300h, 320h, 340h or 360h."});
        else if (n.port == 0x320 && !c.isAt() && c.hasHardDisk())
            issues.push_back({true, "The hard disk adapter also uses the ports from 320h on. Choose others for the network "
                                    "card."});
        else if (n.port == 0x360 && c.hasCdrom())
            issues.push_back({true, "The CD-ROM drive also uses port 376h. Choose other ports for the network card."});
        if (std::find(irqs.begin(), irqs.end(), n.irq) == irqs.end())
            issues.push_back({true, "The network card cannot use IRQ " + std::to_string(n.irq) + " in this machine."});
        const char *other = c.soundBlaster.fitted && c.soundBlaster.irq == n.irq ? "the Sound Blaster" : irqUser(c, n.irq);
        if (other)
            issues.push_back({false, "The network card and " + std::string(other) + " both use IRQ " + std::to_string(n.irq)
                                         + ". Choose another one if either does not work."});
    }
    return issues;
}

bool sameHardware(const MachineConfig &a, const MachineConfig &b)
{
    auto sameDisk = [](const HardDiskConfig &x, const HardDiskConfig &y) {
        return x.image == y.image && x.cylinders == y.cylinders && x.heads == y.heads
               && x.sectors == y.sectors;
    };
    auto samePort = [](const SerialConfig &x, const SerialConfig &y) {
        return x.type == y.type && x.file == y.file;
    };
    auto sameSound = [](const SoundBlasterConfig &x, const SoundBlasterConfig &y) {
        return x.fitted == y.fitted && (!x.fitted || (x.port == y.port && x.irq == y.irq));
    };
    auto sameNetwork = [](const NetworkCardConfig &x, const NetworkCardConfig &y) {
        return x.fitted == y.fitted
               && (!x.fitted || (x.port == y.port && x.irq == y.irq && x.connected == y.connected));
    };
    return a.machine == b.machine && a.bios == b.bios && a.customBios == b.customBios && a.ramKb == b.ramKb
           && a.cpuMhz == b.cpuMhz && a.fpu == b.fpu
           && (a.recompiler == b.recompiler || !a.is32Bit()) && a.video == b.video && a.customVideoBios == b.customVideoBios
           && a.floppyDrives == b.floppyDrives && a.floppyType(0) == b.floppyType(0)
           && a.floppyType(1) == b.floppyType(1) && a.romDirectory == b.romDirectory
           && a.hasPs2Mouse() == b.hasPs2Mouse() && a.hasCdrom() == b.hasCdrom() && sameSound(a.soundBlaster, b.soundBlaster)
           && sameNetwork(a.network, b.network)
           && samePort(a.serial[0], b.serial[0]) && samePort(a.serial[1], b.serial[1])
           && sameDisk(a.hardDisks[0], b.hardDisks[0]) && sameDisk(a.hardDisks[1], b.hardDisks[1]);
}

} // namespace fb

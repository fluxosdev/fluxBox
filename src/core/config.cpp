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
    };
    return list;
}

const BiosInfo &biosInfo(BiosVersion v)
{
    const auto &list = biosList();
    return *std::find_if(list.begin(), list.end(), [v](const BiosInfo &b) { return b.version == v; });
}

BiosVersion defaultBios(MachineType machine)
{
    switch (machine) {
    case MachineType::Pc5150: return BiosVersion::Pc1981Oct;
    case MachineType::Xt5160: return BiosVersion::Xt1982Nov;
    case MachineType::XtClone: break;
    }
    return BiosVersion::GlaClone;
}

std::vector<int> ramSizes(BiosVersion bios)
{
    const BiosInfo &info = biosInfo(bios);
    std::vector<int> sizes;
    for (int kb = 16; kb < 64; kb += 16)  // the PC's 16 KB chip banks
        if (kb >= info.minRamKb)
            sizes.push_back(kb);
    for (int kb = 64; kb <= info.maxRamKb; kb += info.ramStepKb)
        if (kb >= info.minRamKb)
            sizes.push_back(kb);
    return sizes;
}

std::vector<ConfigIssue> validate(const MachineConfig &c)
{
    std::vector<ConfigIssue> issues;
    const BiosInfo &bios = biosInfo(c.bios);

    if (c.customBios.empty() && bios.machine != c.machine)
        issues.push_back({true, "The selected BIOS belongs to another machine."});

    const std::vector<int> sizes = ramSizes(c.bios);
    if (std::find(sizes.begin(), sizes.end(), c.ramKb) == sizes.end())
        issues.push_back({true, std::to_string(c.ramKb) + " KB of RAM is not possible on this machine. "
                                "With this BIOS it takes " + std::to_string(sizes.front()) + " to "
                                + std::to_string(sizes.back()) + " KB."});

    if (c.floppyDrives < 0 || c.floppyDrives > 2)
        issues.push_back({true, "The machine can have 0, 1 or 2 floppy drives."});
    if (c.floppyDrives == 0 && c.machine != MachineType::Pc5150)
        issues.push_back({true, "An XT needs at least one floppy drive: its power-on test "
                                "always checks the diskette adapter."});

    for (size_t i = 0; i < c.hardDisks.size(); ++i) {
        const HardDiskConfig &d = c.hardDisks[i];
        if (d.image.empty())
            continue;
        const bool automatic = d.cylinders == 0 && d.heads == 0;
        if (!automatic && (d.cylinders < 1 || d.cylinders > 1024 || d.heads < 1 || d.heads > 16))
            issues.push_back({true, "Hard disk " + std::to_string(i + 1)
                                        + ": geometry must be 1-1024 cylinders and 1-16 heads."});
    }
    if (c.hardDisks[0].image.empty() && !c.hardDisks[1].image.empty())
        issues.push_back({true, "Hard disk 2 needs a hard disk 1: the adapter's BIOS only looks "
                                "for a second drive after finding the first."});
    if (c.hasHardDisk() && c.customBios.empty() && !bios.adapterRoms)
        issues.push_back({false, "The 1981 PC BIOS revisions do not initialise adapter ROMs, so the "
                                 "hard disk will not be visible. Choose the 10/27/82 BIOS to use it."});
    return issues;
}

} // namespace fb

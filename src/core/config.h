// Machine configuration. Plain data: loading and saving lives in the UI layer.
#pragma once

#include <array>
#include <filesystem>
#include <string>
#include <vector>

namespace fb {

enum class MachineType { Pc5150, Xt5160, XtClone };  // a clone has the XT's hardware
enum class VideoType { Mda, Cga };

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
};

struct FloppyConfig {
    std::filesystem::path image;
    bool writeProtect = false;
};

struct HardDiskConfig {
    std::filesystem::path image;
    int cylinders = 0;  // 0 = detect from the image
    int heads = 0;
};

struct MachineConfig {
    MachineType machine = MachineType::Xt5160;
    BiosVersion bios = BiosVersion::Xt1982Nov;
    std::filesystem::path customBios;  // overrides `bios` when set
    int ramKb = 256;
    VideoType video = VideoType::Cga;
    int floppyDrives = 1;
    std::array<FloppyConfig, 2> floppies;
    std::array<HardDiskConfig, 2> hardDisks;
    std::filesystem::path romDirectory;

    bool hasHardDisk() const { return !hardDisks[0].image.empty() || !hardDisks[1].image.empty(); }
};

struct BiosInfo {
    BiosVersion version;
    MachineType machine;
    const char *key;   // stable identifier used in config files
    const char *name;
    int minRamKb, maxRamKb;
    int ramStepKb;
    bool adapterRoms;  // initialises adapter ROMs, needed for hard disks
};

const std::vector<BiosInfo> &biosList();
const BiosInfo &biosInfo(BiosVersion v);
BiosVersion defaultBios(MachineType machine);

// RAM sizes the machine's switches and BIOS can represent.
std::vector<int> ramSizes(BiosVersion bios);

struct ConfigIssue {
    bool fatal;
    std::string message;
};
std::vector<ConfigIssue> validate(const MachineConfig &config);

} // namespace fb

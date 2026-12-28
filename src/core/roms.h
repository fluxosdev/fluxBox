// Finds ROM images by content (CRC-32), whatever the files are called.
#pragma once

#include "config.h"
#include "video.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace fb {

using Bytes = std::vector<uint8_t>;

uint32_t crc32(const uint8_t *data, size_t size);

class RomLibrary {
public:
    // Adds every recognised ROM found below `directory`.
    void scan(const std::filesystem::path &directory);

    const Bytes *find(const std::string &id) const;
    int count() const { return int(roms_.size()); }

private:
    std::map<std::string, Bytes> roms_;
};

struct SystemRoms {
    Bytes system;                 // ends at 1 MB: segment F000, on a 386 also E000
    std::vector<bool> present;    // per 8 KB block of `system`
    Bytes fixedDisk;              // adapter ROM at C8000, empty if not fitted
    Bytes video;                  // adapter ROM at C0000, for the EGA and VGA
    bool shadow = false;          // the BIOS wants to run from RAM, which it writes to
    FontRom font{};
    std::vector<std::string> missing;   // required ROMs that were not found
    std::vector<std::string> warnings;  // optional ones
    bool ok() const { return missing.empty(); }
    uint8_t *segmentF() { return &system[system.size() - 0x10000]; }
};

SystemRoms selectRoms(const RomLibrary &library, const MachineConfig &config);

} // namespace fb

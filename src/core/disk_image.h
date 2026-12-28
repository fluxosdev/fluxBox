// Raw sector images (.img) for floppies and fixed disks.
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace fb {

constexpr int kSectorSize = 512;

// What a floppy drive can hold. DoubleDensity is the PC and PC/XT adapter with
// whatever 250 kbit/s drive the image calls for; the AT knows its drives by type.
enum class FloppyType { DoubleDensity, K360, M1_2, K720, M1_44 };
const char *floppyTypeName(FloppyType type);

struct DiskGeometry {
    int cylinders = 0;
    int heads = 0;
    int sectors = 0;

    bool valid() const { return cylinders > 0 && heads > 0 && sectors > 0; }
    int64_t totalSectors() const { return int64_t(cylinders) * heads * sectors; }
    int64_t bytes() const { return totalSectors() * kSectorSize; }
    bool operator==(const DiskGeometry &o) const
    {
        return cylinders == o.cylinders && heads == o.heads && sectors == o.sectors;
    }
};

class DiskImage {
public:
    // Opens an existing image. On failure returns null and explains in `error`.
    static std::unique_ptr<DiskImage> openFloppy(const std::filesystem::path &path,
                                                 bool writeProtect, std::string &error,
                                                 FloppyType drive = FloppyType::DoubleDensity);
    static std::unique_ptr<DiskImage> openHardDisk(const std::filesystem::path &path,
                                                   DiskGeometry geometry, std::string &error);

    // Creates a zero-filled image; refuses to overwrite an existing file.
    static bool create(const std::filesystem::path &path, const DiskGeometry &geometry,
                       std::string &error);
    // The same in the place of any existing file, which is only lost if it works.
    static bool replace(const std::filesystem::path &path, const DiskGeometry &geometry,
                        std::string &error);

    // Geometry implied by a floppy image's size; invalid if `drive` cannot read it.
    static DiskGeometry floppyGeometry(int64_t bytes, FloppyType drive = FloppyType::DoubleDensity);
    // Best guess for a hard disk image. The PC/XT's adapter only does 17 sectors
    // per track; `anySectors` also allows the up to 63 of AT disks.
    static DiskGeometry detectHardDisk(const std::filesystem::path &path, std::string &error,
                                       bool anySectors = false);

    const DiskGeometry &geometry() const { return geometry_; }
    const std::filesystem::path &path() const { return path_; }
    bool writeProtected() const { return writeProtected_; }

    // `sector` is 1-based, as in the on-disk ID fields.
    bool contains(int cylinder, int head, int sector) const;
    bool read(int cylinder, int head, int sector, uint8_t *data);
    bool write(int cylinder, int head, int sector, const uint8_t *data);
    // The same by sector number, counted from 0.
    bool readSector(int64_t lba, uint8_t *data);
    bool writeSector(int64_t lba, const uint8_t *data);

private:
    int64_t sectorNumber(int cylinder, int head, int sector) const;

    std::filesystem::path path_;
    std::fstream file_;
    DiskGeometry geometry_;
    bool writeProtected_ = false;
};

} // namespace fb

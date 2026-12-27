// Raw sector images (.img) for floppies and fixed disks.
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace fb {

constexpr int kSectorSize = 512;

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
                                                 bool writeProtect, std::string &error);
    static std::unique_ptr<DiskImage> openHardDisk(const std::filesystem::path &path,
                                                   DiskGeometry geometry, std::string &error);

    // Creates a zero-filled image; refuses to overwrite an existing file.
    static bool create(const std::filesystem::path &path, const DiskGeometry &geometry,
                       std::string &error);

    // Geometry implied by a floppy image's size; invalid if it is not a
    // double-density format the PC's 250 kbit/s controller can read.
    static DiskGeometry floppyGeometry(int64_t bytes);
    // Best guess for a hard disk image (always 17 sectors per track).
    static DiskGeometry detectHardDisk(const std::filesystem::path &path, std::string &error);

    const DiskGeometry &geometry() const { return geometry_; }
    const std::filesystem::path &path() const { return path_; }
    bool writeProtected() const { return writeProtected_; }

    // `sector` is 1-based, as in the on-disk ID fields.
    bool contains(int cylinder, int head, int sector) const;
    bool read(int cylinder, int head, int sector, uint8_t *data);
    bool write(int cylinder, int head, int sector, const uint8_t *data);

private:
    std::streamoff offset(int cylinder, int head, int sector) const;

    std::filesystem::path path_;
    std::fstream file_;
    DiskGeometry geometry_;
    bool writeProtected_ = false;
};

} // namespace fb

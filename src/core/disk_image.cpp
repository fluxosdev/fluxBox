#include "disk_image.h"

#include <algorithm>
#include <array>
#include <system_error>

namespace fb {

namespace fs = std::filesystem;

const char *floppyTypeName(FloppyType type)
{
    switch (type) {
    case FloppyType::K360: return "360K";
    case FloppyType::M1_2: return "1.2M";
    case FloppyType::K720: return "720K";
    case FloppyType::M1_44: return "1.44M";
    case FloppyType::DoubleDensity: break;
    }
    return "double-density";
}

DiskGeometry DiskImage::floppyGeometry(int64_t bytes, FloppyType drive)
{
    static const DiskGeometry formats[] = {
        {40, 1, 8}, {40, 1, 9}, {40, 2, 8}, {40, 2, 9}, {80, 2, 9}, {80, 2, 15}, {80, 2, 18},
    };
    for (const DiskGeometry &g : formats) {
        if (g.bytes() != bytes)
            continue;
        bool fits = false;
        switch (drive) {
        case FloppyType::DoubleDensity: fits = g.sectors <= 9; break;
        case FloppyType::K360: fits = g.cylinders == 40; break;
        case FloppyType::M1_2: fits = g.cylinders == 40 || g.sectors == 15; break;
        case FloppyType::K720: fits = g.cylinders == 80 && g.sectors == 9; break;
        case FloppyType::M1_44: fits = g.cylinders == 80 && g.sectors != 15; break;
        }
        return fits ? g : DiskGeometry{};
    }
    return {};
}

std::unique_ptr<DiskImage> DiskImage::openFloppy(const fs::path &path, bool writeProtect,
                                                 std::string &error, FloppyType drive)
{
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        error = "The file cannot be opened: " + ec.message();
        return nullptr;
    }
    const DiskGeometry g = floppyGeometry(int64_t(size), drive);
    if (!g.valid()) {
        const std::string start = "Unsupported floppy image size (" + std::to_string(size) + " bytes). ";
        if (drive == FloppyType::DoubleDensity) {
            error = start + "The IBM diskette adapter reads 160K, 180K, 320K, 360K and 720K raw images; "
                    "high-density 1.2M/1.44M disks cannot be used in a PC or PC/XT.";
        } else {
            const char *const reads = drive == FloppyType::K360   ? "160K to 360K"
                                      : drive == FloppyType::M1_2 ? "160K to 360K and 1.2M"
                                      : drive == FloppyType::K720 ? "720K"
                                                                  : "720K and 1.44M";
            error = start + "This " + floppyTypeName(drive) + " drive reads " + reads
                    + " raw images. The drive type can be changed in the machine's settings.";
        }
        return nullptr;
    }

    auto image = std::unique_ptr<DiskImage>(new DiskImage);
    image->path_ = path;
    image->geometry_ = g;
    image->writeProtected_ = writeProtect;
    if (!writeProtect) {
        image->file_.open(path, std::ios::in | std::ios::out | std::ios::binary);
        if (!image->file_.is_open()) {
            image->file_.clear();
            image->writeProtected_ = true;  // read-only file = write-protect tab
        }
    }
    if (!image->file_.is_open())
        image->file_.open(path, std::ios::in | std::ios::binary);
    if (!image->file_.is_open()) {
        error = "The file cannot be opened for reading.";
        return nullptr;
    }
    return image;
}

DiskGeometry DiskImage::detectHardDisk(const fs::path &path, std::string &error, bool anySectors)
{
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        error = "The file cannot be opened: " + ec.message();
        return {};
    }
    const int64_t tracks = int64_t(size) / (17 * kSectorSize);
    if (tracks < 1) {
        error = "The image is too small to be a hard disk.";
        return {};
    }

    // An existing partition table tells us how many heads the disk was
    // partitioned with: partitions normally end on the last head of a cylinder.
    std::array<uint8_t, kSectorSize> mbr{};
    std::ifstream in(path, std::ios::binary);
    in.read(reinterpret_cast<char *>(mbr.data()), kSectorSize);
    if (in && mbr[510] == 0x55 && mbr[511] == 0xAA) {
        for (int i = 0; i < 4; ++i) {
            const uint8_t *entry = &mbr[size_t(446 + i * 16)];
            const int heads = entry[5] + 1;
            const int sectors = entry[6] & 0x3F;
            if (entry[4] != 0 && sectors == 17 && heads >= 2 && heads <= 16
                && tracks / heads >= 1 && tracks / heads <= 1024)
                return {int(tracks / heads), heads, 17};
            const int64_t cylinderSectors = int64_t(heads) * sectors;
            if (anySectors && entry[4] != 0 && sectors >= 2 && heads >= 2 && heads <= 16
                && int64_t(size) / kSectorSize >= cylinderSectors)
                return {int(int64_t(size) / kSectorSize / cylinderSectors), heads, sectors};
        }
    }

    // Otherwise prefer the drives IBM's adapter knows, then the fewest heads
    // (from a conventional set) that keep the cylinder count within 1024.
    static const DiskGeometry known[] = {{306, 4, 17}, {612, 4, 17}, {615, 4, 17}, {306, 8, 17}};
    for (const DiskGeometry &g : known)
        if (g.totalSectors() == tracks * 17)
            return g;
    if (anySectors) {
        // A whole number of 17-sector tracks is an ST-506 disk; anything else is
        // taken for IDE, whose usual shape is 16 heads by 63 sectors.
        const int64_t sectors = int64_t(size) / kSectorSize;
        const bool st506 = int64_t(size) == tracks * 17 * kSectorSize && tracks <= 1024 * 16;
        if (!st506 || sectors % (16 * 63) == 0)
            for (const DiskGeometry g : {DiskGeometry{0, 16, 63}, DiskGeometry{0, 4, 17}})
                if (sectors >= g.heads * g.sectors)
                    return {int(std::min<int64_t>(sectors / (g.heads * g.sectors), 65535)), g.heads, g.sectors};
    }
    for (int pass = 0; pass < 2; ++pass)
        for (int heads : {4, 2, 5, 6, 7, 8, 9, 10, 12, 15, 16, 1, 3, 11, 13, 14})
            if (tracks / heads >= 1 && tracks / heads <= 1024 && (pass || tracks % heads == 0))
                return {int(tracks / heads), heads, 17};

    error = "The image is larger than 1024 cylinders x 16 heads x 17 sectors (136 MB), the "
            "most the fixed disk adapter can address.";
    return {};
}

std::unique_ptr<DiskImage> DiskImage::openHardDisk(const fs::path &path, DiskGeometry geometry,
                                                   std::string &error)
{
    if (!geometry.valid()) {
        geometry = detectHardDisk(path, error, geometry.sectors != 17);
        if (!geometry.valid())
            return nullptr;
    }
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        error = "The file cannot be opened: " + ec.message();
        return nullptr;
    }
    if (int64_t(size) < geometry.bytes()) {
        error = "The image is smaller than its configured geometry ("
                + std::to_string(geometry.cylinders) + " cylinders, "
                + std::to_string(geometry.heads) + " heads, "
                + std::to_string(geometry.sectors) + " sectors).";
        return nullptr;
    }
    auto image = std::unique_ptr<DiskImage>(new DiskImage);
    image->path_ = path;
    image->geometry_ = geometry;
    image->file_.open(path, std::ios::in | std::ios::out | std::ios::binary);
    if (!image->file_.is_open()) {
        error = "The file cannot be opened for writing.";
        return nullptr;
    }
    return image;
}

bool DiskImage::create(const fs::path &path, const DiskGeometry &geometry, std::string &error)
{
    std::error_code ec;
    if (fs::exists(path, ec)) {
        error = "The file already exists.";
        return false;
    }
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        error = "The file cannot be created.";
        return false;
    }
    out.close();
    fs::resize_file(path, uintmax_t(geometry.bytes()), ec);
    if (ec) {
        error = "The file cannot be extended: " + ec.message();
        std::error_code ignored;
        fs::remove(path, ignored);
        return false;
    }
    return true;
}

bool DiskImage::replace(const fs::path &path, const DiskGeometry &geometry, std::string &error)
{
    std::error_code ec;
    fs::path temporary = path;
    temporary += ".new";
    for (int i = 2; fs::exists(temporary, ec); ++i)
        (temporary = path) += ".new" + std::to_string(i);
    if (!create(temporary, geometry, error))
        return false;
    fs::rename(temporary, path, ec);
    if (ec) {
        error = "The existing file cannot be replaced. It may be in use by the running machine.";
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return false;
    }
    return true;
}

bool DiskImage::contains(int cylinder, int head, int sector) const
{
    return cylinder >= 0 && cylinder < geometry_.cylinders && head >= 0 && head < geometry_.heads
           && sector >= 1 && sector <= geometry_.sectors;
}

int64_t DiskImage::sectorNumber(int cylinder, int head, int sector) const
{
    return (int64_t(cylinder) * geometry_.heads + head) * geometry_.sectors + (sector - 1);
}

bool DiskImage::read(int cylinder, int head, int sector, uint8_t *data)
{
    return contains(cylinder, head, sector) && readSector(sectorNumber(cylinder, head, sector), data);
}

bool DiskImage::write(int cylinder, int head, int sector, const uint8_t *data)
{
    return contains(cylinder, head, sector) && writeSector(sectorNumber(cylinder, head, sector), data);
}

bool DiskImage::readSector(int64_t lba, uint8_t *data)
{
    if (lba < 0 || lba >= geometry_.totalSectors())
        return false;
    file_.clear();
    file_.seekg(std::streamoff(lba * kSectorSize));
    file_.read(reinterpret_cast<char *>(data), kSectorSize);
    return bool(file_);
}

bool DiskImage::writeSector(int64_t lba, const uint8_t *data)
{
    if (writeProtected_ || lba < 0 || lba >= geometry_.totalSectors())
        return false;
    file_.clear();
    file_.seekp(std::streamoff(lba * kSectorSize));
    file_.write(reinterpret_cast<const char *>(data), kSectorSize);
    file_.flush();
    return bool(file_);
}

} // namespace fb

#include "roms.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>

namespace fb {

namespace fs = std::filesystem;

namespace {

struct KnownRom {
    uint32_t crc;
    uint32_t size;
    const char *id;
};

const KnownRom kKnownRoms[] = {
    {0x12d33fb8, 8192, "pc-1981-04-24"},      // 5700051
    {0xb7d4ec46, 8192, "pc-1981-10-19"},      // 5700671
    {0xe88792b3, 8192, "pc-1982-10-27"},      // 1501476
    {0x79522c3d, 32768, "xt-1982-11-08/f8"},  // 1501512
    {0xfc982309, 32768, "xt-1982-11-08/f0"},  // 5000027
    {0x1054f7bd, 32768, "xt-1986-01-10/f8"},  // 62X0851
    {0xb5fb0e83, 32768, "xt-1986-01-10/f0"},  // 62X0854
    {0x4f417635, 32768, "xt-1986-05-09/f8"},  // 62X0890
    {0x758ff036, 32768, "xt-1986-05-09/f0"},  // 68X4370
    {0xb59e8f6c, 8192, "basic-1.00/f6"},      // 5700019
    {0xbfff99b8, 8192, "basic-1.00/f8"},      // 5700027
    {0x9fe4ec11, 8192, "basic-1.00/fa"},      // 5700035
    {0xea2794e6, 8192, "basic-1.00/fc"},      // 5700043
    {0x0b76f0a6, 32768, "basic-1.00"},
    {0x80d3cf5d, 8192, "basic-1.10/f6"},      // 5000019
    {0x673a4acc, 8192, "basic-1.10/f8"},      // 5000021
    {0xaac3fc37, 8192, "basic-1.10/fa"},      // 5000022
    {0x3062b3fc, 8192, "basic-1.10/fc"},      // 5000023
    {0xebacb791, 32768, "basic-1.10"},
    {0x0bf56d70, 8192, "font"},               // 5788005
    {0x25920437, 4096, "fixed-disk"},         // 62X0822
    {0x5b36e11f, 8192, "glabios-pc"},         // 0.8.0, 8P
    {0x7d32bbca, 8192, "glabios-xt"},         // 0.8.0, 8X
    {0xb48f95e9, 8192, "glabios-clone"},      // 0.8.0, 8T
    {0xf6573f2a, 32768, "at-1984-01-10/even"},  // 6181028
    {0x7075fbb2, 32768, "at-1984-01-10/odd"},   // 6181029
    {0x99703aa9, 32768, "at-1985-06-10/even"},  // 6480090
    {0x013ef44b, 32768, "at-1985-06-10/odd"},   // 6480091
    {0x4995be7a, 32768, "at-1985-11-15/even"},  // 61X9266
    {0xc32713e4, 32768, "at-1985-11-15/odd"},   // 61X9265
    // A second release of the same date, with different contents: never mix the pairs.
    {0xe9cc3761, 32768, "at-1985-11-15b/even"}, // 62X0820
    {0xb5978ccb, 32768, "at-1985-11-15b/odd"},  // 62X0821
    {0x2f2fbc40, 16384, "ega"},                 // 6277356
    {0xdc146448, 16384, "ega-reversed"},        // the same chip, read backwards
    {0x44fbe9d0, 65536, "atlas-at"},            // 0.91, IBM5170 build
    {0xb2de9923, 65536, "atlas-286"},           // 0.91, PB686 build
    {0x9dfe9087, 131072, "seabios"},            // 1.16.3, fluxBox's build
    {0x280b6a45, 32256, "seavgabios"},          // 1.16.3, fluxBox's build
    {0x738d4e45, 32768, "compaq-1986-09-04"},
    {0x47d39a3d, 32768, "compaq-1988-01-28"},
    {0x8f656048, 32768, "compaq-1988-05-10"},
    {0xa9734a87, 16384, "compaq-1989-04-14/even"},  // 109592-005, U11
    {0x791a1c78, 16384, "compaq-1989-04-14/odd"},   // 109591-005, U13
    {0x03b3f90d, 32768, "vga"},                 // PS/2 Display Adapter; the ROM starts at 2000h
    {0x6c12d745, 24576, "vga"},                 // the same, without what comes before
};

bool readFile(const fs::path &path, Bytes &out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), {});
    return true;
}

// Without the character ROM, fall back on the 8x8 font inside the BIOS
// (F000:FA6E, characters 0-127), line-doubled for the MDA's 14-line cell.
void fontFromBios(const uint8_t *segmentF, FontRom &font)
{
    font.fill(0);
    for (size_t ch = 0; ch < 128; ++ch) {
        const uint8_t *glyph = segmentF + 0xFA6E + ch * 8;
        for (size_t y = 0; y < 8; ++y)
            font[0x1800 + ch * 8 + y] = font[0x1000 + ch * 8 + y] = glyph[y];
        for (size_t y = 0; y < 12; ++y) {
            const size_t line = y + 1;
            font[(line & 8 ? 0x800 : 0) + ch * 8 + (line & 7)] = glyph[y * 8 / 12];
        }
    }
}

// Cuts an image down to the adapter ROM in it: dumps of IBM's chip have 8 KB of
// something else first.
bool trimVideoRom(Bytes &image)
{
    for (size_t at : {0x0000, 0x2000}) {
        if (image.size() < at + 0x800 || image[at] != 0x55 || image[at + 1] != 0xAA)
            continue;
        const size_t size = std::min(size_t(image[at + 2]) * 512, image.size() - at);
        image.erase(image.begin(), image.begin() + std::ptrdiff_t(at));
        image.resize(size);
        return size > 0 && size <= 0x8000;
    }
    return false;
}

} // namespace

uint32_t crc32(const uint8_t *data, size_t size)
{
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i)
        c = table[(c ^ data[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

void RomLibrary::scan(const fs::path &directory)
{
    std::error_code ec;
    fs::recursive_directory_iterator it(directory, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code fileEc;
        if (it.depth() > 5) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(fileEc))
            continue;
        const auto size = it->file_size(fileEc);
        const bool known = std::any_of(std::begin(kKnownRoms), std::end(kKnownRoms),
                                       [size](const KnownRom &rom) { return rom.size == size; });
        if (fileEc || !known)
            continue;
        Bytes data;
        if (!readFile(it->path(), data) || data.size() != size)
            continue;
        const uint32_t crc = crc32(data.data(), data.size());
        for (const KnownRom &rom : kKnownRoms)
            if (rom.crc == crc && rom.size == data.size())
                roms_.emplace(rom.id, data);
    }
}

const Bytes *RomLibrary::find(const std::string &id) const
{
    const auto it = roms_.find(id);
    return it == roms_.end() ? nullptr : &it->second;
}

SystemRoms selectRoms(const RomLibrary &library, const MachineConfig &config)
{
    SystemRoms out;
    const size_t space = config.is32Bit() ? 0x20000 : 0x10000;
    out.system.assign(space, 0xFF);
    out.present.assign(space / 0x2000, false);

    auto place = [&out](const Bytes &rom, size_t offset) {
        std::copy(rom.begin(), rom.end(), out.system.begin() + std::ptrdiff_t(offset));
        for (size_t block = offset / 0x2000; block < (offset + rom.size() + 0x1FFF) / 0x2000; ++block)
            out.present[block] = true;
    };
    // Returns whether all of it was found.
    auto placeBasic = [&](const std::string &version) {
        if (const Bytes *whole = library.find(version)) {
            place(*whole, 0x6000);
            return true;
        }
        bool all = true;
        const char *const parts[] = {"/f6", "/f8", "/fa", "/fc"};
        for (size_t i = 0; i < 4; ++i) {
            if (const Bytes *chip = library.find(version + parts[i]))
                place(*chip, 0x6000 + i * 0x2000);
            else
                all = false;
        }
        return all;
    };
    auto requireBasic = [&](const std::string &version) {
        if (!placeBasic(version))
            out.warnings.push_back("Cassette BASIC C" + version.substr(6)
                                   + " was not found; the machine can only start from a disk.");
    };

    const BiosInfo &bios = biosInfo(config.bios);
    if (!config.customBios.empty()) {
        Bytes data;
        if (!readFile(config.customBios, data) || data.empty() || data.size() > space) {
            out.missing.push_back("Custom BIOS image (must exist and be at most " + std::to_string(space / 1024) + " KB)");
        } else {
            place(data, space - data.size());
            const std::string_view name = "SeaBIOS";
            out.shadow = config.is32Bit() && std::search(data.begin(), data.end(), name.begin(), name.end()) != data.end();
        }
    } else if (config.bios == BiosVersion::SeaBios) {
        if (const Bytes *rom = library.find(bios.key))
            place(*rom, 0);
        else
            out.missing.push_back("SeaBIOS (the seabios folder that comes with fluxBox)");
        out.shadow = true;
    } else if (config.bios == BiosVersion::GlaPc || config.bios == BiosVersion::GlaXt
               || config.bios == BiosVersion::GlaClone) {
        if (const Bytes *rom = library.find(bios.key))
            place(*rom, 0xE000);
        else
            out.missing.push_back("GLaBIOS (the glabios folder that comes with fluxBox)");
        // IBM's BASIC is optional here: GLaBIOS starts it if it is present.
        if (!placeBasic("basic-1.10"))
            placeBasic("basic-1.00");
    } else if (isAtlas(config.bios)) {
        if (const Bytes *rom = library.find(bios.key))
            place(*rom, space - rom->size());
        else
            out.missing.push_back("Atlas 286 (the atlas286 folder that comes with fluxBox)");
    } else if (config.hasCompaqBoard()) {
        Bytes data;
        const Bytes *even = library.find(std::string(bios.key) + "/even"), *odd = library.find(std::string(bios.key) + "/odd");
        if (const Bytes *rom = library.find(bios.key)) {
            data = *rom;
        } else if (even && odd) {
            for (size_t i = 0; i < even->size(); ++i) {
                data.push_back((*even)[i]);
                data.push_back((*odd)[i]);
            }
        }
        if (data.empty()) {
            out.missing.push_back(std::string("BIOS of the ") + bios.name);
        } else {  // the board ignores an address line, so the 32 KB show twice
            place(data, space - 0x10000);
            place(data, space - 0x8000);
        }
    } else if (config.isAt()) {
        // Two chips, one for each half of the data bus.
        const Bytes *even = nullptr, *odd = nullptr;
        for (const char *variant : {"", "b"}) {
            even = library.find(std::string(bios.key) + variant + "/even");
            odd = library.find(std::string(bios.key) + variant + "/odd");
            if (even && odd)
                break;
        }
        if (even && odd) {
            Bytes both(0x10000);
            for (size_t i = 0; i < 0x8000; ++i) {
                both[i * 2] = (*even)[i];
                both[i * 2 + 1] = (*odd)[i];
            }
            place(both, 0);
        } else {
            out.missing.push_back(std::string("IBM PC/AT BIOS ") + bios.name + " (U27 and U47, a matching pair)");
        }
    } else if (config.machine == MachineType::Pc5150) {
        if (const Bytes *rom = library.find(bios.key))
            place(*rom, 0xE000);
        else
            out.missing.push_back(std::string("IBM PC BIOS ") + bios.name);
        requireBasic(config.bios ==BiosVersion::Pc1982Oct ? "basic-1.10" : "basic-1.00");
    } else {
        const Bytes *high = library.find(std::string(bios.key) + "/f8");
        const Bytes *low = library.find(std::string(bios.key) + "/f0");
        if (high)
            place(*high, 0x8000);
        else
            out.missing.push_back(std::string("IBM PC/XT BIOS ") + bios.name + " (U18)");
        // The 1982 board's second chip only decodes its BASIC part, which is
        // also available as an 8 KB dump.
        const Bytes *basic = config.bios == BiosVersion::Xt1982Nov ? library.find("basic-1.10/f6") : nullptr;
        if (low)
            place(*low, 0);
        else if (basic)
            place(*basic, 0x6000);
        else
            out.missing.push_back(std::string("IBM PC/XT BIOS ") + bios.name + " (U19)");
    }

    if (config.video == VideoType::Ega) {
        const Bytes *rom = library.find("ega"), *reversed = library.find("ega-reversed");
        if (!config.customVideoBios.empty()) {
            if (!readFile(config.customVideoBios, out.video) || out.video.size() < 0x800 || out.video.size() > 0x8000)
                out.missing.push_back("Custom EGA BIOS image (must exist and be 2 to 32 KB)");
        } else if (rom) {
            out.video = *rom;
        } else if (reversed) {
            out.video.assign(reversed->rbegin(), reversed->rend());
        } else {
            out.missing.push_back("IBM Enhanced Graphics Adapter BIOS (6277356)");
        }
        // The card draws text with the fonts in that ROM.
    } else if (config.video == VideoType::Vga) {
        if (!config.customVideoBios.empty()) {
            if (!readFile(config.customVideoBios, out.video) || !trimVideoRom(out.video))
                out.missing.push_back("Custom VGA BIOS image (must exist and hold an adapter ROM of up to 32 KB)");
        } else if (const Bytes *rom = library.find(config.is32Bit() ? "seavgabios" : "vga")) {
            out.video = *rom;
            trimVideoRom(out.video);
        } else if (config.is32Bit()) {
            out.missing.push_back("SeaVGABIOS (the seabios folder that comes with fluxBox)");
        } else {
            // SeaVGABIOS is written for the 80386.
            out.missing.push_back("IBM PS/2 Display Adapter BIOS, the VGA's (or choose another VGA BIOS)");
        }
    } else if (const Bytes *font = library.find("font")) {
        std::copy(font->begin(), font->end(), out.font.begin());
    } else if (out.ok()) {
        out.warnings.push_back("The IBM character ROM (5788005) was not found; using the BIOS's "
                               "built-in font, which only has characters 0-127.");
        fontFromBios(out.segmentF(), out.font);
    }

    if (config.hasHardDisk() && !config.isAt()) {
        if (const Bytes *rom = library.find("fixed-disk"))
            out.fixedDisk = *rom;
        else
            out.missing.push_back("IBM Fixed Disk Adapter BIOS (62X0822)");
    }
    return out;
}

} // namespace fb

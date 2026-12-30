// CD-ROM images: sector dumps (.iso, .bin) and cue sheets (.cue) with the files they name.
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace fb {

constexpr int kCdDataSize = 2048;    // what a sector of a data track holds for programs
constexpr int kCdRawSize = 2352;     // all of a sector, or 588 stereo samples of sound
constexpr int kCdSecond = 75;        // sectors
constexpr int kCdTimeOffset = 2 * kCdSecond;  // sector 0 is at 00:02:00

// Kinds of sectors, with the numbers that the READ CD command has for them.
enum class CdSector { Audio = 1, Mode1, Mode2, Mode2Form1, Mode2Form2 };

struct CdTrack {
    int number = 1;
    bool audio = false;
    int gap = 0;    // where the pause before the track starts; `start` if there is none
    int start = 0;
};

class CdImage {
public:
    // On failure returns null and explains in `error`.
    static std::unique_ptr<CdImage> open(const std::filesystem::path &path, std::string &error);

    const std::filesystem::path &path() const { return path_; }
    const std::vector<CdTrack> &tracks() const { return tracks_; }  // never empty
    int sectors() const { return sectors_; }                        // the lead-out comes after them
    const CdTrack &trackAt(int sector) const;

    // The 2048 bytes of a data sector. False if it is not one or cannot be read.
    bool read(int sector, uint8_t *data);
    // All 2352 bytes. What a dump leaves out is made up, except for the error correction codes,
    // which are zero.
    std::optional<CdSector> readRaw(int sector, uint8_t *raw);

private:
    enum class Content { Audio, Mode1, Mode2 };
    struct Format {
        const char *name;  // in cue sheets
        Content content;
        int size;          // of a sector in the file
        int at;            // where that belongs in a raw sector
    };
    static const Format kFormats[];

    struct File {
        std::ifstream stream;
        int64_t size;
    };
    struct Extent {  // sectors that follow each other in a file
        int start;
        const Format *format;
        int file;    // -1 for silence that no file has
        int64_t offset;
    };
    struct CueTrack;

    bool openFile(const std::filesystem::path &path, std::string &error);
    bool openDump(std::string &error);
    bool openCueSheet(std::string &error);
    bool layOut(const std::vector<CueTrack> &tracks, std::string &error);
    bool append(int64_t count, const Format &format, int file, int64_t offset, std::string &error);

    std::filesystem::path path_;
    std::vector<File> files_;
    std::vector<Extent> extents_;
    std::vector<CdTrack> tracks_;
    int sectors_ = 0;
};

} // namespace fb

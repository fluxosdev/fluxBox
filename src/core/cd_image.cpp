#include "cd_image.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <system_error>

namespace fb {

namespace fs = std::filesystem;

namespace {
constexpr int kMaxSectors = (99 * 60 + 60) * kCdSecond - kCdTimeOffset;  // times end at 99:59:74
constexpr int64_t kMaxCueSheet = 1 << 20;
constexpr std::array<uint8_t, 12> kSync{0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};

std::string upper(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::toupper(c)); });
    return s;
}

// The words of a line; quotes keep one with spaces together.
std::vector<std::string> split(const std::string &line)
{
    std::vector<std::string> words;
    for (size_t i = 0; i < line.size();) {
        if (std::isspace(static_cast<unsigned char>(line[i]))) {
            ++i;
        } else if (line[i] == '"') {
            const size_t end = std::min(line.find('"', i + 1), line.size());
            words.push_back(line.substr(i + 1, end - i - 1));
            i = end + 1;
        } else {
            const size_t start = i;
            while (i < line.size() && !std::isspace(static_cast<unsigned char>(line[i])))
                ++i;
            words.push_back(line.substr(start, i - start));
        }
    }
    return words;
}

// Sectors from minutes:seconds:frames, or -1.
int parseTime(const std::string &s)
{
    int m = 0, sec = 0, f = 0, used = 0;
    if (std::sscanf(s.c_str(), "%3d:%2d:%2d%n", &m, &sec, &f, &used) != 3 || size_t(used) != s.size() || m < 0
        || sec < 0 || sec > 59 || f < 0 || f >= kCdSecond)
        return -1;
    return (m * 60 + sec) * kCdSecond + f;
}

// Cue sheets are UTF-8 or in the code page of whoever made them.
fs::path pathFrom(const std::string &name)
{
    try {
        return fs::path(std::u8string(name.begin(), name.end()));
    } catch (const std::exception &) {
        return fs::path(std::wstring(reinterpret_cast<const unsigned char *>(name.data()),
                                     reinterpret_cast<const unsigned char *>(name.data()) + name.size()));
    }
}

std::string nameOf(const fs::path &path)
{
    const std::u8string name = path.filename().u8string();
    return {name.begin(), name.end()};
}

uint8_t bcd(int v) { return uint8_t(v / 10 << 4 | v % 10); }
} // namespace

const CdImage::Format CdImage::kFormats[] = {
    {"MODE1/2048", Content::Mode1, 2048, 16}, {"MODE1/2352", Content::Mode1, 2352, 0},
    {"MODE2/2352", Content::Mode2, 2352, 0},  {"MODE2/2336", Content::Mode2, 2336, 16},
    {"MODE2/2048", Content::Mode2, 2048, 24}, {"AUDIO", Content::Audio, 2352, 0},
};

struct CdImage::CueTrack {
    int number;
    const Format *format;
    int file;
    int silenceBefore = 0, silenceAfter = 0;  // not in the file
    int gap = -1, start = -1;                 // in the file, as INDEX 00 and 01 have them

    int first() const { return gap >= 0 ? gap : start; }
};

std::unique_ptr<CdImage> CdImage::open(const fs::path &path, std::string &error)
{
    auto image = std::unique_ptr<CdImage>(new CdImage);
    image->path_ = path;
    const std::u8string extension = path.extension().u8string();
    const bool cue = upper({extension.begin(), extension.end()}) == ".CUE";
    if (!(cue ? image->openCueSheet(error) : image->openDump(error)))
        return nullptr;
    return image;
}

bool CdImage::openFile(const fs::path &path, std::string &error)
{
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    std::ifstream stream;
    if (!ec)
        stream.open(path, std::ios::binary);
    if (!stream.is_open()) {
        error = nameOf(path) + " cannot be opened" + (ec ? ": " + ec.message() : std::string()) + ".";
        return false;
    }
    files_.push_back({std::move(stream), int64_t(size)});
    return true;
}

bool CdImage::openDump(std::string &error)
{
    if (!openFile(path_, error))
        return false;
    File &file = files_.back();
    std::array<uint8_t, 16> start{};
    file.stream.read(reinterpret_cast<char *>(start.data()), start.size());
    const Format *format = &kFormats[0];
    if (std::equal(kSync.begin(), kSync.end(), start.begin())) {
        format = &kFormats[start[15] == 2 ? 2 : 1];
    } else {
        std::array<char, 5> name{};  // of an ISO 9660 file system
        file.stream.clear();
        file.stream.seekg(16 * kCdDataSize + 1);
        file.stream.read(name.data(), name.size());
        if (file.size == 0 || (file.size % kCdDataSize && std::memcmp(name.data(), "CD001", 5) != 0)) {
            error = "The file is not a CD-ROM image. For one with several tracks, choose its .cue file.";
            return false;
        }
    }
    tracks_.push_back({});
    return append((file.size + format->size - 1) / format->size, *format, 0, 0, error);
}

bool CdImage::openCueSheet(std::string &error)
{
    std::error_code ec;
    const auto size = fs::file_size(path_, ec);
    std::ifstream in(path_, std::ios::binary);
    if (ec || !in) {
        error = "The file cannot be opened.";
        return false;
    }
    if (int64_t(size) > kMaxCueSheet) {
        error = "The file is not a cue sheet.";
        return false;
    }

    std::vector<CueTrack> tracks;
    std::string line;
    for (int number = 1; std::getline(in, line); ++number) {
        if (number == 1 && line.rfind("\xEF\xBB\xBF", 0) == 0)
            line.erase(0, 3);
        const std::vector<std::string> words = split(line);
        const std::string word = words.empty() ? std::string() : upper(words[0]);
        auto fail = [&](const std::string &why) {
            error = "Line " + std::to_string(number) + " of the cue sheet: " + why;
            return false;
        };
        if (word == "FILE") {
            if (words.size() < 3)
                return fail("a file needs a name and a type.");
            if (upper(words[2]) != "BINARY")
                return fail(words[2] + " files are not supported, only BINARY ones.");
            std::string why;
            if (!openFile(path_.parent_path() / pathFrom(words[1]), why))
                return fail(why);
        } else if (word == "TRACK") {
            if (files_.empty())
                return fail("there is no file for the track.");
            const int n = words.size() < 3 ? 0 : std::atoi(words[1].c_str());
            if (n < 1 || n > 99 || (!tracks.empty() && n != tracks.back().number + 1))
                return fail("tracks need a type and consecutive numbers from 1 to 99.");
            const std::string type = upper(words[2]);
            const Format *const format = std::find_if(std::begin(kFormats), std::end(kFormats),
                                                      [&](const Format &f) { return type == f.name; });
            if (format == std::end(kFormats))
                return fail(words[2] + " tracks are not supported.");
            tracks.push_back({n, format, int(files_.size()) - 1});
        } else if (word == "INDEX" || word == "PREGAP" || word == "POSTGAP") {
            const int time = words.size() < 2 ? -1 : parseTime(words.back());
            if (tracks.empty() || time < 0)
                return fail("it needs a track and a time.");
            CueTrack &t = tracks.back();
            const int index = word == "INDEX" ? std::atoi(words[1].c_str()) : -1;
            if (word == "PREGAP")
                t.silenceBefore = time;
            else if (word == "POSTGAP")
                t.silenceAfter = time;
            else if (index == 0)
                t.gap = time;
            else if (index == 1)
                t.start = time;
        }
        // The rest is about titles and copyright.
    }
    if (tracks.empty()) {
        error = "The file is not a cue sheet, or one without tracks.";
        return false;
    }
    return layOut(tracks, error);
}

// Gives every sector its place on the disc.
bool CdImage::layOut(const std::vector<CueTrack> &tracks, std::string &error)
{
    int64_t offset = 0;
    for (size_t i = 0; i < tracks.size(); ++i) {
        const CueTrack &t = tracks[i];
        const std::string name = "Track " + std::to_string(t.number);
        const bool firstOfFile = i == 0 || tracks[i - 1].file != t.file;
        const bool lastOfFile = i + 1 == tracks.size() || tracks[i + 1].file != t.file;
        if (t.start < 0 || t.start < t.gap) {
            error = name + " has no valid INDEX 01.";
            return false;
        }
        CdTrack track{t.number, t.format->content == Content::Audio, sectors_, 0};
        // Before the first track there are always two seconds, which do not count.
        if (i && !append(t.silenceBefore, *t.format, -1, 0, error))
            return false;
        if (firstOfFile)
            offset = 0;
        const int from = firstOfFile ? 0 : t.first();
        const int64_t available = (files_[size_t(t.file)].size - offset) / t.format->size;
        const int64_t count = lastOfFile ? available : tracks[i + 1].first() - from;
        if (count > available || count <= t.start - from) {
            error = name + " does not fit into its file.";
            return false;
        }
        track.start = sectors_ + t.start - from;
        tracks_.push_back(track);
        if (!append(count, *t.format, t.file, offset, error) || !append(t.silenceAfter, *t.format, -1, 0, error))
            return false;
        offset += count * t.format->size;
    }
    return true;
}

bool CdImage::append(int64_t count, const Format &format, int file, int64_t offset, std::string &error)
{
    if (count > kMaxSectors - sectors_) {
        error = "The image is larger than a CD can be (100 minutes, or about 900 MB).";
        return false;
    }
    if (count > 0)
        extents_.push_back({sectors_, &format, file, offset});
    sectors_ += int(count);
    return true;
}

const CdTrack &CdImage::trackAt(int sector) const
{
    size_t i = tracks_.size() - 1;
    while (i > 0 && sector < tracks_[i].gap)
        --i;
    return tracks_[i];
}

std::optional<CdSector> CdImage::readRaw(int sector, uint8_t *raw)
{
    if (sector < 0 || sector >= sectors_)
        return {};
    const Extent &e = *std::prev(std::upper_bound(extents_.begin(), extents_.end(), sector,
                                                  [](int s, const Extent &x) { return s < x.start; }));
    const Format &format = *e.format;
    std::fill_n(raw, kCdRawSize, uint8_t(0));
    if (format.content != Content::Audio && (format.size != kCdRawSize || e.file < 0)) {
        const int time = sector + kCdTimeOffset;
        std::copy(kSync.begin(), kSync.end(), raw);
        raw[12] = bcd(time / kCdSecond / 60);
        raw[13] = bcd(time / kCdSecond % 60);
        raw[14] = bcd(time % kCdSecond);
        raw[15] = format.content == Content::Mode1 ? 1 : 2;
        if (format.content == Content::Mode2)
            raw[18] = raw[22] = 0x08;  // the subheader, twice: data of form 1
    }
    if (e.file >= 0) {
        std::ifstream &stream = files_[size_t(e.file)].stream;
        stream.clear();
        stream.seekg(std::streamoff(e.offset + int64_t(sector - e.start) * format.size));
        stream.read(reinterpret_cast<char *>(raw + format.at), format.size);
        if (stream.gcount() == 0)  // the last sector of a dump may be cut short
            return {};
    }
    if (format.content == Content::Audio)
        return CdSector::Audio;
    if (format.content == Content::Mode1)
        return CdSector::Mode1;
    if (std::memcmp(raw + 16, raw + 20, 4) != 0)
        return CdSector::Mode2;
    return raw[18] & 0x20 ? CdSector::Mode2Form2 : CdSector::Mode2Form1;
}

bool CdImage::read(int sector, uint8_t *data)
{
    std::array<uint8_t, kCdRawSize> raw;
    const std::optional<CdSector> kind = readRaw(sector, raw.data());
    if (kind != CdSector::Mode1 && kind != CdSector::Mode2Form1)
        return false;
    std::copy_n(&raw[kind == CdSector::Mode1 ? 16 : 24], kCdDataSize, data);
    return true;
}

} // namespace fb

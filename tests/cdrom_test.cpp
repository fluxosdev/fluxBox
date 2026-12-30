// The CD-ROM drive and the images it reads, without a machine around them.
//
//   cdrom_test images|interface|commands|sound
#include "core/cdrom_atapi.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using fb::CdImage;
using fb::CdSector;

int failures = 0;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            ++failures;                                                         \
            std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #condition); \
        }                                                                       \
    } while (false)

using Bytes = std::vector<uint8_t>;

fs::path folder;  // for this run

fs::path store(const std::string &name, const Bytes &data)
{
    const fs::path path = folder / fs::path(std::u8string(name.begin(), name.end()));
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
    return path;
}

fs::path store(const std::string &name, const std::string &text) { return store(name, Bytes(text.begin(), text.end())); }

Bytes operator+(Bytes a, const Bytes &b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// What the tests have in the data sectors.
Bytes userData(int sector, size_t size = 2048)
{
    Bytes b(size);
    for (size_t i = 0; i < size; ++i)
        b[i] = uint8_t(sector * 31 + int(i) + int(i >> 8));
    return b;
}

// A whole sector with the header of `mode`; in mode 2, with the submode byte of an XA sector.
Bytes rawSector(int sector, int mode, int submode = 0)
{
    Bytes b(12, 0xFF);
    b[0] = b[11] = 0;
    b.insert(b.end(), {0, 2, uint8_t(sector), uint8_t(mode)});
    if (mode == 2)
        b.insert(b.end(), {0, 0, uint8_t(submode), 0, 0, 0, uint8_t(submode), 0});
    b = b + userData(sector);
    b.resize(2352, 0xEC);
    return b;
}

// A sector of sound with the same value in all samples of a channel.
Bytes sound(int left, int right)
{
    Bytes b;
    for (int i = 0; i < 588; ++i)
        b.insert(b.end(), {uint8_t(left), uint8_t(left >> 8), uint8_t(right), uint8_t(right >> 8)});
    return b;
}

// Twenty data sectors, then two tracks of sound: ten sectors after a pause of two in the same file, and
// ten in another file after a pause of five that no file has.
fs::path mixedDisc()
{
    Bytes first, second;
    for (int i = 0; i < 20; ++i)
        first = first + rawSector(i, 1);
    for (int i = 0; i < 12; ++i)
        first = first + sound(i < 2 ? 0 : 8000, i < 2 ? 0 : 4000);
    for (int i = 0; i < 10; ++i)
        second = second + sound(-20000, 1000 * i);
    store("mixed 1.bin", first);
    store("mixed2.bin", second);
    return store("mixed.cue", "\xEF\xBB\xBF" "REM GENRE Test\r\nTITLE \"A disc\"\r\nFILE \"mixed 1.bin\" BINARY\r\n"
                              "  TRACK 01 MODE1/2352\r\n    INDEX 01 00:00:00\r\n"
                              "  TRACK 02 AUDIO\r\n    FLAGS DCP\r\n    INDEX 00 00:00:20\r\n    INDEX 01 00:00:22\r\n"
                              "\r\nfile mixed2.bin binary\r\n  TRACK 03 AUDIO\r\n    PREGAP 00:00:05\r\n"
                              "    INDEX 01 00:00:00\r\n    INDEX 02 00:00:04\r\n");
}

std::unique_ptr<CdImage> open(const fs::path &path)
{
    std::string error;
    auto image = CdImage::open(path, error);
    CHECK(image != nullptr && error.empty());
    if (!image)
        std::printf("%s\n", error.c_str());
    return image;
}

bool refused(const fs::path &path, const std::string &why)
{
    std::string error;
    const bool ok = !CdImage::open(path, error) && error.find(why) != std::string::npos;
    if (!ok)
        std::printf("instead of \"%s\": %s\n", why.c_str(), error.c_str());
    return ok;
}

// ---------------------------------------------------------------------------
// Images
// ---------------------------------------------------------------------------

void testImages()
{
    Bytes data(2048), raw(2352);
    Bytes iso;
    for (int i = 0; i < 170; ++i)
        iso = iso + userData(i);
    if (auto image = open(store("plain.iso", iso))) {
        CHECK(image->sectors() == 170 && image->tracks().size() == 1 && !image->tracks()[0].audio);
        CHECK(image->read(169, data.data()) && data == userData(169));
        CHECK(!image->read(170, data.data()) && !image->read(-1, data.data()));
        CHECK(image->readRaw(100, raw.data()) == CdSector::Mode1);
        Bytes expected = rawSector(100, 1);
        expected[13] = 0x03;  // 00:03:25, each digit in four bits
        expected[14] = 0x25;
        std::fill(expected.begin() + 2064, expected.end(), uint8_t(0));
        CHECK(raw == expected);
    }

    // One that was cut short is still good, if there is a file system on it.
    iso.resize(iso.size() - 2000);
    CHECK(refused(store("short.iso", iso), "not a CD-ROM image"));
    std::copy_n("\1CD001", 6, iso.begin() + 16 * 2048);
    if (auto image = open(store("short.iso", iso))) {
        Bytes expected = userData(169);
        std::fill(expected.begin() + 48, expected.end(), uint8_t(0));
        CHECK(image->sectors() == 170 && image->read(169, data.data()) && data == expected);
    }
    CHECK(refused(store("empty.iso", Bytes()), "not a CD-ROM image"));
    CHECK(refused(folder / "absent.iso", "cannot be opened"));

    // Dumps of whole sectors, in both modes and the two forms of the second.
    if (auto image = open(store("raw1.bin", rawSector(0, 1) + rawSector(1, 1))))
        CHECK(image->sectors() == 2 && image->read(1, data.data()) && data == userData(1));
    if (auto image = open(store("raw2.bin", rawSector(0, 2, 0x08) + rawSector(1, 2, 0x20)))) {
        CHECK(image->read(0, data.data()) && data == userData(0));
        CHECK(!image->read(1, data.data()));
        CHECK(image->readRaw(0, raw.data()) == CdSector::Mode2Form1);
        CHECK(image->readRaw(1, raw.data()) == CdSector::Mode2Form2 && raw == rawSector(1, 2, 0x20));
    }

    if (auto image = open(mixedDisc())) {
        const auto &t = image->tracks();
        CHECK(image->sectors() == 47 && t.size() == 3);
        CHECK(!t[0].audio && t[0].gap == 0 && t[0].start == 0);
        CHECK(t[1].audio && t[1].number == 2 && t[1].gap == 20 && t[1].start == 22);
        CHECK(t[2].audio && t[2].number == 3 && t[2].gap == 32 && t[2].start == 37);
        CHECK(image->trackAt(19).number == 1 && image->trackAt(20).number == 2 && image->trackAt(46).number == 3);
        CHECK(image->read(19, data.data()) && data == userData(19));
        CHECK(!image->read(22, data.data()));
        CHECK(image->readRaw(31, raw.data()) == CdSector::Audio && raw == sound(8000, 4000));
        CHECK(image->readRaw(36, raw.data()) == CdSector::Audio && raw == sound(0, 0));
        CHECK(image->readRaw(39, raw.data()) == CdSector::Audio && raw == sound(-20000, 2000));
        CHECK(!image->readRaw(47, raw.data()));
    }

    // Sectors of different sizes in one file, and a name that is not ASCII.
    Bytes sizes = userData(0) + userData(1) + sound(1, 2) + sound(3, 4);
    store("gr\xC3\xB6\xC3\x9F" "e.bin", sizes);
    if (auto image = open(store("sizes.cue", "FILE \"gr\xC3\xB6\xC3\x9F" "e.bin\" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n"
                                             "TRACK 02 AUDIO\nINDEX 01 00:00:02")))
        CHECK(image->sectors() == 4 && image->readRaw(3, raw.data()) == CdSector::Audio && raw == sound(3, 4));

    const std::string file = "FILE mixed2.bin BINARY\n", track = file + "TRACK 01 AUDIO\n";
    CHECK(refused(store("bad.cue", "nothing"), "not a cue sheet"));
    CHECK(refused(store("bad.cue", "FILE absent.bin BINARY\n"), "absent.bin cannot be opened"));
    CHECK(refused(store("bad.cue", "FILE mixed2.bin WAVE\n"), "WAVE files are not supported"));
    CHECK(refused(store("bad.cue", "TRACK 01 AUDIO\n"), "Line 1"));
    CHECK(refused(store("bad.cue", file + "TRACK 01 CDG\n"), "CDG tracks are not supported"));
    CHECK(refused(store("bad.cue", file + "TRACK 100 AUDIO\n"), "Line 2"));
    CHECK(refused(store("bad.cue", track), "no valid INDEX 01"));
    CHECK(refused(store("bad.cue", track + "INDEX 01 00:61:00\n"), "Line 3"));
    CHECK(refused(store("bad.cue", track + "INDEX 01 00:00:10\n"), "does not fit"));
    CHECK(refused(store("bad.cue", track + "INDEX 01 00:00:00\nTRACK 03 AUDIO\n"), "Line 4"));
    CHECK(refused(store("bad.cue", track + "INDEX 01 00:00:00\nTRACK 02 AUDIO\nINDEX 01 00:00:20\n"), "does not fit"));
    CHECK(refused(store("bad.cue", track + "INDEX 01 00:00:00\nPOSTGAP 99:59:74\nTRACK 02 AUDIO\nINDEX 01 00:00:05\n"),
                  "larger than a CD"));
}

// ---------------------------------------------------------------------------
// The drive
// ---------------------------------------------------------------------------

struct Host {
    fb::CdromAtapi d;
    int64_t clocks = 0;
    int blocks = 0;       // of the last command
    int limit = 2048;     // for the size of a block

    Host() { d.reset(); }
    explicit Host(const fs::path &disc) : Host()
    {
        d.insert(open(disc));
        d.reset();
    }
    void pass(int n) { d.tick(n), clocks += n; }
    int settle()
    {
        for (int i = 0; i < 200000 && (d.alternateStatus() & 0x80); ++i)
            pass(100);
        CHECK(!(d.alternateStatus() & 0x80));
        return d.alternateStatus();
    }
    // Sends a command and takes or gives data as the drive asks for it.
    Bytes send(std::initializer_list<int> command, const Bytes &out = {})
    {
        Bytes in, packet(12);
        std::transform(command.begin(), command.end(), packet.begin(), [](int v) { return uint8_t(v); });
        d.write(4, uint8_t(limit));
        d.write(5, uint8_t(limit >> 8));
        d.write(7, 0xA0);
        CHECK(settle() == 0x48 && d.read(2) == 1 && !d.irq());
        for (size_t i = 0; i < 12; i += 2)
            d.writeData(uint16_t(packet[i] | packet[i + 1] << 8));
        size_t sent = 0;
        for (blocks = 0; settle() & 0x08; ++blocks) {
            CHECK(d.irq());
            d.read(7);
            CHECK(!d.irq());
            const int size = d.read(4) | d.read(5) << 8, reason = d.read(2);
            CHECK(size > 0 && size <= limit && reason == (out.empty() ? 2 : 0));
            for (int i = 0; i < size; i += 2) {
                if (!out.empty()) {
                    d.writeData(uint16_t(out[sent] | out[sent + 1] << 8));
                    sent += 2;
                    continue;
                }
                const uint16_t v = d.readData();
                in.push_back(uint8_t(v));
                if (i + 1 < size)
                    in.push_back(uint8_t(v >> 8));
            }
        }
        CHECK(d.irq() && d.read(2) == 3 && sent == out.size());
        return in;
    }
    bool ok()
    {
        const int status = d.read(7);
        CHECK(!(status & 0x01) || status == 0x51);
        return status == 0x50;
    }
    bool good(std::initializer_list<int> command)
    {
        send(command);
        return ok();
    }
    // The sense key and code of the last command, as they are in SFF-8020i.
    int sense()
    {
        CHECK(d.read(7) & 0x01);
        const int error = d.read(1);
        const Bytes b = send({0x03, 0, 0, 0, 18});
        CHECK(ok() && b.size() == 18 && b[0] == 0x70 && error >> 4 == b[2]);
        return b.size() == 18 ? b[2] << 8 | b[12] : -1;
    }
    int senseOf(std::initializer_list<int> command)
    {
        CHECK(send(command).empty());
        return sense();
    }
    std::vector<int16_t> take(int sectors)  // the sound of the next ones
    {
        d.take();
        for (int i = 0; i < sectors * 160; ++i)
            pass(4 * 1193182 / 75 / 160 + 1);
        return d.take();
    }
};

void testInterface()
{
    const fs::path disc = mixedDisc();
    Host h(disc);
    // A program finds it by what is in the registers after a reset, and after a command for hard disks.
    auto isSigned = [&h] { return h.d.read(2) == 1 && h.d.read(3) == 1 && h.d.read(4) == 0x14 && h.d.read(5) == 0xEB; };
    CHECK(h.d.read(7) == 0 && isSigned());
    for (int i = 2; i < 6; ++i)
        h.d.write(i, 0x55);
    CHECK(h.d.read(2) == 0x55 && h.d.read(5) == 0x55);
    h.d.write(7, 0xEC);
    CHECK(h.settle() == 0x51 && h.d.irq() && h.d.read(1) == 0x04 && isSigned());

    h.d.write(7, 0xA1);
    CHECK(h.settle() == 0x58 && h.d.irq());
    std::array<uint16_t, 256> id{};
    for (uint16_t &w : id)
        w = h.d.readData();
    CHECK(id[0] == 0x85C0 && id[27] == ('f' << 8 | 'l') && id[49] == 0x0200);
    CHECK(h.d.read(7) == 0x50 && h.d.readData() == 0xFFFF);

    // There is no second drive.
    h.d.write(6, 0xB0);
    h.d.write(7, 0xA1);
    h.pass(10000);
    CHECK(h.d.read(7) == 0 && !h.d.irq() && h.d.readData() == 0xFFFF);
    h.d.write(6, 0xA0);
    CHECK(h.d.read(7) == 0x50);

    // Resets: by the control register, by a command even in the middle of another, and the self-test.
    h.d.writeControl(0x04);
    CHECK(h.d.alternateStatus() == 0x80);
    h.pass(1000000);
    CHECK(h.d.alternateStatus() == 0x80);
    h.d.writeControl(0);
    CHECK(h.settle() == 0 && isSigned() && !h.d.irq());
    h.d.write(7, 0xA1);
    CHECK(h.d.read(7) == 0x80);
    h.d.write(7, 0x08);
    CHECK(h.settle() == 0 && isSigned() && !h.d.irq() && h.d.read(1) == 1);
    h.d.write(6, 0xB0);
    h.d.write(7, 0x90);
    CHECK(h.settle() == 0 && isSigned() && h.d.irq() && h.d.read(1) == 1 && h.d.read(6) == 0xA0);
    h.d.writeControl(0x02);
    CHECK(!h.d.irq());
    h.d.writeControl(0);
    CHECK(h.d.irq());

    // Blocks are as large as the program wants them.
    Bytes three;
    for (int i = 4; i < 7; ++i)
        three = three + userData(i);
    for (auto [limit, blocks] : {std::pair{2048, 3}, {0xFFFE, 1}, {4096, 2}, {512, 12}, {2047, 6}, {5000, 2}}) {
        h.limit = limit;
        CHECK(h.send({0x28, 0, 0, 0, 0, 4, 0, 0, 3}) == three && h.ok() && h.blocks == blocks);
        CHECK(h.send({0xA8, 0, 0, 0, 0, 4, 0, 0, 0, 3}) == three && h.ok());
    }

    // It makes no difference how the clocks come, as long as it is quiet.
    Host often(disc), rarely(disc);
    for (Host *x : {&often, &rarely}) {
        x->d.write(4, 0);
        x->d.write(5, 8);
        x->d.write(7, 0xA0);
        for (int v : {0x28, 0, 0x0A00, 0, 1, 0})
            x->d.writeData(uint16_t(v));
    }
    int events = 0, owed = 0, different = 0;
    for (int i = 0; i < 400000; i += 7) {
        const bool before = often.d.irq();
        often.d.tick(7);
        if (owed + 7 >= rarely.d.quietClocks()) {
            rarely.d.tick(owed);
            rarely.d.tick(7);
            owed = 0;
        } else {
            owed += 7;
        }
        different += often.d.irq() != rarely.d.irq();
        events += often.d.irq() != before;
    }
    rarely.d.tick(owed);
    CHECK(events == 1 && !different && often.d.take() == rarely.d.take());

    // Eight times 150 KB in a second, and some time to get there.
    Bytes iso(600 * 2048);
    Host fast(store("fast.iso", iso));
    fast.limit = 0x8000;
    const int64_t start = fast.clocks;
    CHECK(fast.send({0x28, 0, 0, 0, 0, 0, 0, 2, 0x58}).size() == iso.size());
    const double seconds = double(fast.clocks - start) / 4772727;
    CHECK(seconds > 1 && seconds < 1.1);
}

void testCommands()
{
    const fs::path disc = mixedDisc();
    Host h;
    CHECK(h.senseOf({0}) == 0x23A);  // there is no disc
    CHECK(h.good({0x12, 0, 0, 0, 0}) && h.send({0x12, 0, 0, 0, 36}).size() == 36 && h.ok());
    CHECK(h.send({0x5A, 0, 0x2A, 0, 0, 0, 0, 0, 255})[2] == 0x70);
    h.d.insert(open(disc));
    CHECK(h.good({0x12, 0, 0, 0, 36}));  // which does not ask for the disc
    CHECK(h.senseOf({0}) == 0x628);      // a new one
    CHECK(h.good({0}));
    h.d.insert(open(disc));
    CHECK(h.send({0x03, 0, 0, 0, 18})[12] == 0x28 && h.good({0}));

    const Bytes inquiry = h.send({0x12, 0, 0, 0, 255});
    CHECK(inquiry.size() == 36 && inquiry[0] == 5 && inquiry[1] == 0x80);
    CHECK(std::string(inquiry.begin() + 8, inquiry.end()) == "fluxBox CD-ROM          1.0 ");
    CHECK(h.send({0x25}) == (Bytes{0, 0, 0, 46, 0, 0, 8, 0}));

    // Reading ends where the track or the disc does.
    CHECK(h.good({0x28, 0, 0, 0, 0, 4, 0, 0, 0}));
    CHECK(h.send({0x28, 0, 0, 0, 0, 19, 0, 0, 2}) == userData(19) && h.sense() == 0x564);
    CHECK(h.senseOf({0x28, 0, 0, 0, 0, 25, 0, 0, 1}) == 0x564);
    CHECK(h.senseOf({0x28, 0, 0, 0, 0, 47, 0, 0, 1}) == 0x521);
    CHECK(h.senseOf({0x28, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 1}) == 0x521);
    CHECK(h.senseOf({0x2B, 0, 0, 0, 0, 47}) == 0x521 && h.good({0x2B, 0, 0, 0, 0, 46}));
    CHECK(h.senseOf({0xFF}) == 0x520);

    // READ CD takes sectors apart.
    h.limit = 0xFFFE;
    const Bytes raw = rawSector(5, 1);
    const auto part = [&raw](int from, int to) { return Bytes(raw.begin() + from, raw.begin() + to); };
    const auto readCd = [&h](int type, int sector, int count, int flags) {
        return h.send({0xBE, type << 2, 0, 0, 0, sector, 0, 0, count, flags});
    };
    CHECK(readCd(0, 5, 1, 0xF8) == raw);
    CHECK(readCd(2, 5, 1, 0x10) == userData(5));
    CHECK(readCd(0, 5, 1, 0x20) == part(12, 16));
    CHECK(readCd(0, 5, 1, 0x88) == part(0, 12) + part(2064, 2352));
    CHECK(readCd(0, 5, 1, 0).empty() && h.ok());
    CHECK(readCd(1, 5, 1, 0x10).empty() && h.sense() == 0x564);
    CHECK(readCd(1, 30, 2, 0x10) == sound(8000, 4000) + sound(8000, 4000) && h.ok());
    CHECK(h.send({0xB9, 0, 0, 0, 2, 5, 0, 2, 7, 0xF8}) == raw + rawSector(6, 1));
    h.limit = 2048;
    CHECK(readCd(0, 5, 2, 0xF8) == raw + rawSector(6, 1) && h.blocks == 4);
    CHECK(h.senseOf({0xBE, 0, 0, 0, 0, 5, 0, 0, 1, 0xF8, 1}) == 0x524);  // subchannels
    {
        Host xa(store("xa.bin", rawSector(0, 2, 0x08) + rawSector(1, 2, 0x20)));
        CHECK(xa.send({0xBE, 4 << 2, 0, 0, 0, 0, 0, 0, 1, 0x10}) == userData(0));
        CHECK(xa.send({0xBE, 0, 0, 0, 0, 0, 0, 0, 1, 0x40}).size() == 8);
        CHECK(xa.send({0xBE, 5 << 2, 0, 0, 0, 1, 0, 0, 1, 0x10}).size() == 2324);
        CHECK(xa.senseOf({0x28, 0, 0, 0, 0, 1, 0, 0, 1}) == 0x311);
    }

    // The table of contents, by sector and by time.
    CHECK(h.send({0x43, 0, 0, 0, 0, 0, 0, 1, 0})
          == (Bytes{0, 34, 1, 3, 0, 0x14, 1, 0, 0, 0, 0, 0, 0, 0x10, 2, 0, 0, 0, 0, 22, 0, 0x10, 3, 0, 0, 0, 0, 37,
                    0, 0x10, 0xAA, 0, 0, 0, 0, 47}));
    CHECK(h.send({0x43, 2, 0, 0, 0, 0, 3, 1, 0})
          == (Bytes{0, 18, 1, 3, 0, 0x10, 3, 0, 0, 0, 2, 37, 0, 0x10, 0xAA, 0, 0, 0, 2, 47}));
    CHECK(h.send({0x43, 2, 0, 0, 0, 0, 0xAA, 0, 4}) == (Bytes{0, 10, 1, 3}));  // there would be more
    CHECK(h.senseOf({0x43, 2, 0, 0, 0, 0, 4, 1, 0}) == 0x524);
    const Bytes session{0, 10, 1, 1, 0, 0x14, 1, 0, 0, 0, 0, 0};
    CHECK(h.send({0x43, 0, 1, 0, 0, 0, 0, 1, 0}) == session);
    CHECK(h.send({0x43, 0, 0, 0, 0, 0, 0, 1, 0, 0x40}) == session);  // where the first drives had the format
    const Bytes full = h.send({0x43, 2, 2, 0, 0, 0, 0, 1, 0});
    CHECK(full.size() == 4 + 6 * 11 && full[1] == 68);
    CHECK(Bytes(full.begin() + 26, full.begin() + 37) == (Bytes{1, 0x10, 0, 0xA2, 0, 0, 0, 0, 0, 2, 47}));
    CHECK(h.send({0x44, 2, 0, 0, 0, 5, 0, 0, 8}) == (Bytes{1, 0, 0, 0, 0, 0, 2, 5}));
    CHECK(h.senseOf({0x44, 0, 0, 0, 0, 25, 0, 0, 8}) == 0x564);

    // The mode pages. Only the volume can be changed.
    const Bytes pages = h.send({0x5A, 0, 0x3F, 0, 0, 0, 0, 1, 0});
    CHECK(pages.size() == 8 + 8 + 8 + 16 + 20 && pages[1] == pages.size() - 2 && pages[2] == 3);
    CHECK(h.senseOf({0x5A, 0, 0x05, 0, 0, 0, 0, 1, 0}) == 0x524);
    CHECK(h.senseOf({0x5A, 0, 0xCE, 0, 0, 0, 0, 1, 0}) == 0x539);
    Bytes volume = h.send({0x5A, 0, 0x0E, 0, 0, 0, 0, 1, 0});
    CHECK(volume.size() == 24 && volume[16] == 1 && volume[17] == 0xFF && volume[18] == 2 && volume[19] == 0xFF);
    volume[17] = 0x40;
    h.send({0x55, 0x10, 0, 0, 0, 0, 0, 0, 24}, volume);
    CHECK(h.ok() && h.send({0x5A, 0, 0x0E, 0, 0, 0, 0, 1, 0}) == volume);
    CHECK(h.send({0x5A, 0, 0x8E, 0, 0, 0, 0, 1, 0})[17] == 0xFF);  // the default
    CHECK(h.send({0x5A, 0, 0x4E, 0, 0, 0, 0, 1, 0})[17] == 0xFF);  // the bits that can change
    CHECK(h.send({0x5A, 0, 0x6A, 0, 0, 0, 0, 1, 0})[12] == 0);
    volume[8] = 0x05;
    h.send({0x55, 0x10, 0, 0, 0, 0, 0, 0, 24}, volume);
    CHECK(h.sense() == 0x526);
    volume[8] = 0x0E;
    volume[9] = 0xFF;  // more than there is
    h.send({0x55, 0x10, 0, 0, 0, 0, 0, 0, 24}, volume);
    CHECK(h.sense() == 0x526);
    h.send({0x55, 0x10, 0, 0, 0, 0, 0, 0, 4}, {0, 0, 0, 0});
    CHECK(h.ok());

    // The tray. The disc comes back when it closes.
    CHECK(h.good({0x1E, 0, 0, 0, 1}));
    CHECK(h.senseOf({0x1B, 0, 0, 0, 2}) == 0x553 && h.good({0}));  // locked
    CHECK(h.good({0x1E}) && h.good({0x1B, 0, 0, 0, 2}));
    CHECK(h.senseOf({0}) == 0x23A && h.send({0xBD, 0, 0, 0, 0, 0, 0, 0, 0, 8})[1] == 0x10);
    CHECK(h.good({0x1B, 0, 0, 0, 3}) && h.senseOf({0}) == 0x628 && h.good({0}));
    CHECK(h.good({0x1E, 0, 0, 0, 1}));
    h.d.eject();  // which the user can always do
    CHECK(h.senseOf({0x28, 0, 0, 0, 0, 0, 0, 0, 1}) == 0x23A && h.senseOf({0x43, 0, 0, 0, 0, 0, 0, 1, 0}) == 0x23A);
    h.d.insert(open(disc));
    h.d.reset();
    CHECK(h.good({0}));

    // Discs that go in the middle of a command.
    for (bool another : {false, true}) {
        h.d.write(4, 0);
        h.d.write(5, 8);
        h.d.write(7, 0xA0);
        for (int v : {0x28, 0, 0, 0, 2, 0})
            h.d.writeData(uint16_t(v));
        CHECK(h.settle() & 0x08);
        another ? h.d.insert(open(disc)) : h.d.eject();
        for (int i = 0; i < 1024; ++i)
            h.d.readData();
        CHECK(h.settle() == 0x51 && h.sense() == (another ? 0x628 : 0x23A));
        h.d.insert(open(disc));
        h.d.reset();
    }
}

void testSound()
{
    Host h(mixedDisc());
    const auto level = [](const std::vector<int16_t> &s) { return s.empty() ? -1 : int(s[s.size() / 2]); };
    // The status, track, index and sector, and the distance from where the track starts.
    const auto position = [&h] {
        const Bytes b = h.send({0x42, 0, 0x40, 1, 0, 0, 0, 0, 16});
        CHECK(h.ok() && b.size() == 16 && b[3] == 12);
        return std::array<int, 5>{b[1], b[6], b[7], b[11], int8_t(b[15])};
    };
    CHECK(level(h.take(2)) == 0 && position()[0] == 0x15);
    CHECK(h.senseOf({0x4B, 0, 0, 0, 0, 0, 0, 0, 1}) == 0x52C);  // nothing to resume
    CHECK(h.senseOf({0x45, 0, 0, 0, 0, 5, 0, 0, 1}) == 0x564);
    CHECK(h.senseOf({0x45, 0, 0, 0, 0, 50, 0, 0, 1}) == 0x521);
    CHECK(h.senseOf({0x47, 0, 0, 0, 2, 25, 0, 2, 24}) == 0x524);

    // Ten sectors are 6400 samples of the host's; both channels together, at half their level.
    CHECK(h.good({0x45, 0, 0, 0, 0, 22, 0, 0, 10}));
    const std::vector<int16_t> all = h.take(12);
    const auto loud = std::count(all.begin(), all.end(), int16_t(3000));
    CHECK(loud > 6350 && loud <= 6400 && all.size() > 7600 && all.size() < 7800);
    CHECK(position()[0] == 0x13 && position()[0] == 0x15);  // it says once that it is done

    // By time, through the pause before the last track, whose right channel rises.
    CHECK(h.good({0x47, 0, 0, 0, 2, 30, 0, 2, 47}));
    CHECK(level(h.take(1)) == 3000);
    h.take(3);
    const auto pause = position();
    CHECK(pause[0] == 0x11 && pause[1] == 3 && pause[2] == 0 && pause[3] == 34 && pause[4] == -3);
    h.take(5);
    CHECK(level(h.take(1)) == (-20000 + 2000) / 4);
    CHECK(h.good({0x4B, 0, 0, 0, 0, 0, 0, 0, 0}));
    h.take(1);
    const auto held = position();
    CHECK(held[0] == 0x12 && held[1] == 3 && held[2] == 1 && held[3] == held[4] + 37 && level(h.take(5)) == 0);
    CHECK(position() == held && h.good({0x4B, 0, 0, 0, 0, 0, 0, 0, 1}) && level(h.take(1)) < -4000);

    // Each output takes the channels that it is told to, at its own volume.
    Bytes volume = h.send({0x5A, 0, 0x0E, 0, 0, 0, 0, 1, 0});
    const auto mix = [&](int left, int leftVolume, int right, int rightVolume) {
        volume[16] = uint8_t(left), volume[17] = uint8_t(leftVolume);
        volume[18] = uint8_t(right), volume[19] = uint8_t(rightVolume);
        h.send({0x55, 0x10, 0, 0, 0, 0, 0, 0, 24}, volume);
        CHECK(h.ok() && h.good({0x45, 0, 0, 0, 0, 22, 0, 0, 10}));
        return level(h.take(4));
    };
    CHECK(mix(1, 0xFF, 2, 0) == 2000);
    CHECK(mix(2, 0xFF, 2, 0xFF) == 2000);
    CHECK(mix(0, 0xFF, 1, 0x33) == 400);
    CHECK(mix(1, 0xFF, 2, 0xFF) == 3000);

    // Reading ends it, asking does not, and neither does a reset by the control register.
    CHECK(h.good({0x43, 0, 0, 0, 0, 0, 0, 1, 0}) && position()[0] == 0x11);
    h.d.writeControl(0x04);
    h.d.writeControl(0);
    h.settle();
    CHECK(position()[0] == 0x11);
    CHECK(h.good({0x28, 0, 0, 0, 0, 5, 0, 0, 1}) && position()[0] == 0x15 && level(h.take(2)) == 0);
    CHECK(h.good({0x45, 0, 0, 0, 0, 22, 0, 0, 10}) && h.good({0x4E}) && position()[0] == 0x15);

    // From where it is now, and beyond the end of the disc.
    CHECK(h.good({0x2B, 0, 0, 0, 0, 40}));
    CHECK(h.good({0x47, 0, 0, 0xFF, 0xFF, 0xFF, 9, 0, 0}) && position()[3] == 40);
    h.take(9);
    CHECK(position()[0] == 0x13);
    h.d.eject();
    CHECK(level(h.take(2)) == 0);

    // There is no sound in data.
    const fs::path swapped = store("swapped.cue", "FILE mixed2.bin BINARY\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n"
                                                  "FILE plain.iso BINARY\nTRACK 02 MODE1/2048\nINDEX 01 00:00:00\n");
    store("plain.iso", userData(0));
    Host s(swapped);
    CHECK(s.good({0x45, 0, 0, 0, 0, 8, 0, 0, 3}));
    s.take(4);
    CHECK(s.send({0x42, 0, 0, 0, 0, 0, 0, 0, 4})[1] == 0x14);
}

} // namespace

int main(int argc, char **argv)
{
    const std::pair<const char *, void (*)()> tests[] = {
        {"images", testImages}, {"interface", testInterface}, {"commands", testCommands}, {"sound", testSound},
    };
    const std::string name = argc > 1 ? argv[1] : "";
    const auto *const test = std::find_if(std::begin(tests), std::end(tests), [&](const auto &t) { return name == t.first; });
    if (test == std::end(tests)) {
        std::puts("which test?");
        return 2;
    }
    folder = fs::temp_directory_path() / ("fluxbox-cdrom-test-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(folder)) {
        std::puts("cannot create a temporary folder");
        return 2;
    }
    test->second();
    std::error_code ignored;
    fs::remove_all(folder, ignored);
    std::printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}

// Tests that need no ROM images: chips, disk images and configuration files.
#include "core/disk_image.h"
#include "core/pic8259.h"
#include "core/pit8253.h"
#include "core/roms.h"
#include "ui/config_file.h"
#include "ui/keymap.h"

#include <QDir>
#include <QFile>
#include <QKeyEvent>
#include <QTemporaryDir>

#include <algorithm>
#include <array>
#include <cstdio>

namespace {

int failures = 0;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            ++failures;                                                         \
            std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #condition); \
        }                                                                       \
    } while (false)

bool hasFatal(const fb::MachineConfig &c)
{
    const auto issues = fb::validate(c);
    return std::any_of(issues.begin(), issues.end(), [](const fb::ConfigIssue &i) { return i.fatal; });
}

void testPic()
{
    fb::Pic8259 pic;
    CHECK(!pic.pending());
    for (int v : {0x13}) pic.write(0, uint8_t(v));
    pic.write(1, 0x08);
    pic.write(1, 0x09);
    pic.setLine(6, true);
    pic.setLine(1, true);
    CHECK(pic.pending());
    CHECK(pic.acknowledge() == 0x09);  // IRQ1 beats IRQ6
    CHECK(!pic.pending());             // and blocks it while in service
    pic.setLine(0, true);
    CHECK(pic.acknowledge() == 0x08);  // but not IRQ0
    pic.write(0, 0x20);
    pic.write(0, 0x20);
    CHECK(pic.acknowledge() == 0x0E);
    pic.write(0, 0x20);
    pic.setLine(1, false);
    pic.write(1, 0x02);
    pic.setLine(1, true);
    CHECK(!pic.pending());  // masked
    pic.write(1, 0x00);
    pic.setLine(1, false);
    CHECK(!pic.pending());  // withdrawn
    CHECK(pic.acknowledge() == 0x0F);  // spurious
}

void testPit()
{
    // Mode 3 output period equals the count, odd counts included.
    for (int count : {18, 1193, 5}) {
        fb::Pit8253 pit;
        pit.write(3, 0x36);
        pit.write(0, uint8_t(count));
        pit.write(0, uint8_t(count >> 8));
        int edges = 0, ticks = 0, first = 0, last = 0;
        bool previous = pit.out(0);
        while (edges < 11 && ticks < 100000) {
            pit.tick();
            ++ticks;
            if (pit.out(0) && !previous) {
                if (!edges) first = ticks;
                last = ticks;
                ++edges;
            }
            previous = pit.out(0);
        }
        CHECK(last - first == count * 10);
    }
    // Mode 0 raises its output once, count + 1 clocks after the write.
    fb::Pit8253 pit;
    pit.write(3, 0x30);
    pit.write(0, 10);
    pit.write(0, 0);
    int ticks = 0;
    while (!pit.out(0) && ticks < 100) {
        pit.tick();
        ++ticks;
    }
    CHECK(ticks == 11);
}

void testDiskImages(const QDir &dir)
{
    std::string error;
    CHECK(fb::DiskImage::floppyGeometry(368640) == (fb::DiskGeometry{40, 2, 9}));
    CHECK(fb::DiskImage::floppyGeometry(163840) == (fb::DiskGeometry{40, 1, 8}));
    CHECK(!fb::DiskImage::floppyGeometry(1474560).valid());

    const auto floppy = toPath(dir.filePath(QStringLiteral("flöppy.img")));  // non-ASCII on purpose
    CHECK(fb::DiskImage::create(floppy, {40, 2, 9}, error));
    CHECK(!fb::DiskImage::create(floppy, {40, 2, 9}, error));  // never overwrites
    std::array<uint8_t, 512> out{}, in{};
    out.fill(0xE5);
    {
        auto image = fb::DiskImage::openFloppy(floppy, false, error);
        CHECK(image && image->write(39, 1, 9, out.data()));
        CHECK(image && !image->write(40, 0, 1, out.data()));
        CHECK(image && !image->read(0, 0, 10, in.data()));
    }
    {
        auto image = fb::DiskImage::openFloppy(floppy, true, error);
        CHECK(image && image->read(39, 1, 9, in.data()) && in == out);
        CHECK(image && !image->write(0, 0, 1, out.data()));
    }

    for (const fb::DiskGeometry g : {fb::DiskGeometry{306, 4, 17}, fb::DiskGeometry{615, 4, 17},
                                     fb::DiskGeometry{306, 8, 17}, fb::DiskGeometry{1024, 16, 17}}) {
        const auto file = toPath(dir.filePath(QStringLiteral("hd%1x%2.img").arg(g.cylinders).arg(g.heads)));
        CHECK(fb::DiskImage::create(file, g, error));
        // 306x8 and 612x4 are the same size, so compare capacity only.
        CHECK(fb::DiskImage::detectHardDisk(file, error).totalSectors() == g.totalSectors());
        auto image = fb::DiskImage::openHardDisk(file, g, error);
        CHECK(image && image->geometry() == g && image->write(g.cylinders - 1, g.heads - 1, 17, out.data()));
        CHECK(std::filesystem::file_size(file) == uintmax_t(g.bytes()));
        CHECK(!fb::DiskImage::openHardDisk(file, {1024, 16, 34}, error));
    }
}

void testValidation()
{
    fb::MachineConfig c;
    CHECK(fb::validate(c).empty());
    c.ramKb = 100;
    CHECK(hasFatal(c));
    c.ramKb = 640;
    CHECK(!hasFatal(c));
    c.floppyDrives = 0;
    CHECK(hasFatal(c));

    c = {};
    c.machine = fb::MachineType::Pc5150;
    CHECK(hasFatal(c));  // XT BIOS in a PC
    c.bios = fb::BiosVersion::Pc1981Oct;
    c.ramKb = 544;
    CHECK(fb::validate(c).empty());
    c.ramKb = 640;
    CHECK(hasFatal(c));  // beyond the 1981 BIOS's switches
    c.bios = fb::BiosVersion::Pc1982Oct;
    CHECK(fb::validate(c).empty());
    c.hardDisks[1].image = "b.img";
    CHECK(hasFatal(c));  // second disk without a first
    c.hardDisks[0].image = "a.img";
    CHECK(fb::validate(c).empty());
    c.bios = fb::BiosVersion::Pc1981Oct;
    c.ramKb = 256;
    CHECK(!hasFatal(c) && fb::validate(c).size() == 1);  // allowed, with a note
    c.hardDisks[0].cylinders = 1025;
    c.hardDisks[0].heads = 4;
    CHECK(hasFatal(c));
}

void testConfigFiles(const QDir &dir)
{
    EmulatorConfig a;
    a.machine.machine = fb::MachineType::Pc5150;
    a.machine.bios = fb::BiosVersion::Pc1982Oct;
    a.machine.ramKb = 384;
    a.machine.video = fb::VideoType::Mda;
    a.machine.floppyDrives = 2;
    a.machine.floppies[0] = {toPath(dir.filePath("disks/dös.img")), true};
    a.machine.floppies[1] = {toPath("Q:/elsewhere/b.img"), false};
    a.machine.hardDisks[0] = {toPath(dir.filePath("hd.img")), 977, 5};
    a.machine.romDirectory = toPath(dir.filePath("roms"));
    a.speedPercent = 0;
    a.phosphor = "amber";

    QString error;
    const QString file = dir.filePath("machine.fluxbox");
    CHECK(saveConfig(file, a, error));
    EmulatorConfig b;
    CHECK(loadConfig(file, b, error));
    CHECK(b.machine.machine == a.machine.machine && b.machine.bios == a.machine.bios);
    CHECK(b.machine.ramKb == 384 && b.machine.video == fb::VideoType::Mda);
    CHECK(b.machine.floppyDrives == 2);
    CHECK(fromPath(b.machine.floppies[0].image) == fromPath(a.machine.floppies[0].image));
    CHECK(b.machine.floppies[0].writeProtect && !b.machine.floppies[1].writeProtect);
    CHECK(fromPath(b.machine.hardDisks[0].image) == fromPath(a.machine.hardDisks[0].image));
    CHECK(b.machine.hardDisks[0].cylinders == 977 && b.machine.hardDisks[0].heads == 5);
    CHECK(b.machine.hardDisks[1].image.empty());
    CHECK(fromPath(b.machine.romDirectory) == fromPath(a.machine.romDirectory));
    CHECK(b.speedPercent == 0 && b.phosphor == "amber");

    // Images next to the config move with it.
    CHECK(QDir(dir).mkpath("moved"));
    const QString moved = dir.filePath("moved/machine.fluxbox");
    CHECK(QFile::copy(file, moved));
    CHECK(loadConfig(moved, b, error));
    CHECK(fromPath(b.machine.hardDisks[0].image) == dir.filePath("moved/hd.img"));

    // Bad files are refused with a message and leave the target untouched.
    auto rejects = [&](const QByteArray &text) {
        const QString bad = dir.filePath("bad.fluxbox");
        QFile f(bad);
        if (!f.open(QIODevice::WriteOnly)) return false;
        f.write(text);
        f.close();
        EmulatorConfig c;
        c.machine.ramKb = 128;
        error.clear();
        return !loadConfig(bad, c, error) && !error.isEmpty() && c.machine.ramKb == 128;
    };
    CHECK(rejects("not json"));
    CHECK(rejects("{}"));
    CHECK(rejects(R"({"fluxBoxConfig": 99, "machine": "xt", "video": "cga"})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "at", "video": "cga"})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "xt", "video": "vga"})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "xt", "video": "cga", "ramKb": 9999})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "pc", "bios": "xt-1982-11-08", "video": "cga"})"));
    CHECK(!loadConfig(dir.filePath("absent.fluxbox"), b, error));
}

void testRoms()
{
    const uint8_t text[] = "123456789";
    CHECK(fb::crc32(text, 9) == 0xCBF43926u);
    const fb::RomLibrary empty;
    CHECK(!fb::selectRoms(empty, {}).ok());
}

void testKeymap()
{
    auto code = [](int key, quint32 native, Qt::KeyboardModifiers modifiers = {}) {
        return int(xtScancode(QKeyEvent(QEvent::KeyPress, key, modifiers, native, 0, 0)));
    };
    // Without hardware codes, by Qt key.
    CHECK(code(Qt::Key_A, 0) == 0x1E);
    CHECK(code(Qt::Key_ParenLeft, 0, Qt::ShiftModifier) == 0x0A);
    CHECK(code(Qt::Key_F10, 0) == 0x44);
    CHECK(code(Qt::Key_F11, 0) == 0);
    CHECK(code(Qt::Key_Up, 0) == 0x48);
    CHECK(code(Qt::Key_8, 0, Qt::KeypadModifier) == 0x48);
    CHECK(code(Qt::Key_8, 0) == 0x09);
#ifdef Q_OS_WIN
    CHECK(code(Qt::Key_Q, 0x1E) == 0x1E);  // AZERTY: position wins over the letter
    CHECK(code(Qt::Key_Shift, 0x36) == 0x36);
    CHECK(code(Qt::Key_Up, 0x148) == 0x48);
    CHECK(code(Qt::Key_Control, 0x11D) == 0x1D);
    CHECK(code(Qt::Key_Enter, 0x11C) == 0x1C);
    CHECK(code(Qt::Key_F11, 0x57) == 0 && code(Qt::Key_F12, 0x58) == 0);  // host shortcuts
#endif
}

} // namespace

int main()
{
    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        std::puts("cannot create a temporary folder");
        return 2;
    }
    const QDir dir(temporary.path());
    testPic();
    testPit();
    testDiskImages(dir);
    testValidation();
    testConfigFiles(dir);
    testRoms();
    testKeymap();
    std::printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}

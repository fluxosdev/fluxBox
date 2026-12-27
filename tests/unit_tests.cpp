// Tests that need no ROM images: chips, disk images and configuration files.
#include "core/cmos_rtc.h"
#include "core/disk_image.h"
#include "core/ega.h"
#include "core/hdc_ata.h"
#include "core/kbc8042.h"
#include "core/pic8259.h"
#include "core/pit8253.h"
#include "core/roms.h"
#include "core/serial_devices.h"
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

    // The AT's 8254 can latch a counter's status and count with one command.
    pit.reset(true);
    pit.write(3, 0x34);
    pit.write(0, 0x34);
    pit.write(0, 0x12);
    pit.tick();
    pit.write(3, 0xC2);
    pit.tick();
    CHECK((pit.read(0) & 0x3F) == 0x34);
    CHECK((pit.read(0) | pit.read(0) << 8) == 0x1234);
}

void testClock()
{
    fb::CmosRtc rtc;
    auto reg = [&rtc](int index) { rtc.select(uint8_t(index)); return int(rtc.read()); };
    rtc.setByte(0x0A, 0x26);
    rtc.setByte(0x0B, 0x02);
    rtc.setByte(0x05, 0x12);  // alarm at noon
    rtc.setTime(2027, 12, 31, 6, 23, 59, 59);
    CHECK(reg(0) == 0x59 && reg(4) == 0x23 && reg(9) == 0x27);
    CHECK(!(reg(0x0A) & 0x80));
    for (int i = 0; i < 4772727; i += 100)
        rtc.tick(100);
    CHECK(reg(0) == 0 && reg(2) == 0 && reg(4) == 0);
    CHECK(reg(6) == 7 && reg(7) == 1 && reg(8) == 1 && reg(9) == 0x28);
    CHECK(reg(0x0C) == 0x50 && reg(0x0C) == 0);  // updated and ticked; reading clears it
    rtc.select(0x0B);
    rtc.write(0x42);  // periodic interrupts
    rtc.tick(4772727 / 1000);
    CHECK(rtc.irq());
}

void testKeyboardController()
{
    fb::Kbc8042 kbc;
    kbc.reset();
    auto next = [&kbc] {
        for (int i = 0; i < 3000000 && !(kbc.readStatus() & 1); i += 50)
            kbc.tick(50);
        return kbc.readStatus() & 1 ? int(kbc.readData()) : -1;
    };
    kbc.writeCommand(0xAA);
    CHECK(next() == 0x55);
    CHECK(kbc.a20());  // open after a self-test
    kbc.writeCommand(0x60);
    kbc.writeData(0x45);  // translate, interrupts on
    kbc.writeData(0xFF);  // reset the keyboard
    CHECK(next() == 0xFA && next() == 0xAA);
    kbc.keyEvent(0x1E, true);
    kbc.keyEvent(0x1E, false);
    for (int i = 0; i < 100; ++i)
        kbc.tick(100);
    CHECK(kbc.irq());
    CHECK(next() == 0x1E && next() == 0x9E);
    kbc.writeCommand(0x60);
    kbc.writeData(0x05);  // untranslated: the keyboard's own codes
    kbc.keyEvent(0x1E, true);
    kbc.keyEvent(0x1E, false);
    CHECK(next() == 0x1C && next() == 0xF0 && next() == 0x1C);
    kbc.writeCommand(0xD1);
    kbc.writeData(0xDD);
    CHECK(!kbc.a20());
    CHECK(!kbc.takeCpuReset());
    kbc.writeCommand(0xFE);
    CHECK(kbc.takeCpuReset() && !kbc.takeCpuReset());
}

void testSerial()
{
    fb::Uart8250 uart;
    auto mouse = std::make_unique<fb::SerialMouse>();
    fb::SerialMouse *const m = mouse.get();
    uart.attach(std::move(mouse));
    uart.reset();
    uart.write(3, 0x80);
    uart.write(0, 96);  // 1200 bits per second
    uart.write(1, 0);
    uart.write(3, 0x02);
    uart.write(1, 0x01);
    auto next = [&uart] {
        for (int i = 0; i < 1000000 && !(uart.read(5) & 1); i += 50)
            uart.tick(50);
        return uart.read(5) & 1 ? int(uart.read(0)) : -1;
    };
    CHECK(next() == -1);  // no power yet
    uart.write(4, 0x0B);
    CHECK(next() == 'M');
    m->move(10, -5, 1);
    for (int i = 0; i < 100000 && !uart.irq(); i += 50)
        uart.tick(50);
    CHECK(uart.irq() && (uart.read(2) & 7) == 4);
    CHECK(next() == 0x6C && next() == 0x0A && next() == 0x3B);
    CHECK(!uart.irq());
    m->move(0, 0, 0);
    CHECK(next() == 0x40 && next() == 0 && next() == 0);
    CHECK(next() == -1);
}

void testAtDisk(const QDir &dir)
{
    std::string error;
    const auto file = toPath(dir.filePath("ata.img"));
    CHECK(fb::DiskImage::create(file, {100, 16, 63}, error));
    fb::HdcAta ata;
    CHECK(ata.read(7) == 0);  // nobody there, but the registers of the adapter are
    ata.write(4, 0x55);
    CHECK(ata.read(4) == 0x55);
    auto image = fb::DiskImage::openHardDisk(file, {}, error);
    CHECK(image && image->geometry() == (fb::DiskGeometry{100, 16, 63}));
    if (!image)
        return;
    ata.attach(0, std::move(image));
    ata.reset();
    auto settle = [&ata] {
        for (int i = 0; i < 20000000 && (ata.alternateStatus() & 0x80); i += 500)
            ata.tick(500);
        return int(ata.alternateStatus());
    };
    settle();
    auto command = [&](uint8_t c, uint8_t drive, uint8_t count, uint8_t sector, uint8_t low, uint8_t high) {
        ata.write(6, drive);
        ata.write(2, count);
        ata.write(3, sector);
        ata.write(4, low);
        ata.write(5, high);
        ata.write(7, c);
        return settle();
    };
    CHECK(command(0xEC, 0xA0, 0, 0, 0, 0) & 0x08);
    CHECK(ata.irq());
    std::array<uint16_t, 256> id{};
    for (uint16_t &w : id)
        w = ata.readData();
    CHECK(id[1] == 100 && id[3] == 16 && id[6] == 63);
    CHECK((id[60] | id[61] << 16) == 100800);
    // Write by cylinder, head and sector; read the same place back by number.
    CHECK(command(0x30, 0xA2, 1, 5, 7, 0) & 0x08);
    for (int i = 0; i < 256; ++i)
        ata.writeData(uint16_t(i * 257));
    CHECK(!(settle() & 0x09));
    const int lba = (7 * 16 + 2) * 63 + 4;
    CHECK(command(0x20, 0xE0, 1, uint8_t(lba), uint8_t(lba >> 8), uint8_t(lba >> 16)) & 0x08);
    bool same = true;
    for (int i = 0; i < 256; ++i)
        same &= ata.readData() == uint16_t(i * 257);
    CHECK(same);
    CHECK(command(0x20, 0xA0, 1, 64, 0, 0) & 0x01);  // no such sector
}

void testEga()
{
    fb::Ega ega;
    auto set = [&ega](uint16_t port, uint8_t index, uint8_t v) { ega.ioWrite(port, index); ega.ioWrite(port + 1, v); };
    CHECK(!ega.decodesMemory(0xA0000));
    ega.ioWrite(0x3C2, 0x03);
    set(0x3CE, 6, 0x05);
    CHECK(ega.decodesMemory(0xA0000) && ega.decodesMemory(0xAFFFF) && !ega.decodesMemory(0xB8000));
    CHECK(ega.decodes(0x3D4) && !ega.decodes(0x3B4));
    set(0x3C4, 2, 0x0F);
    set(0x3C4, 4, 0x06);
    set(0x3CE, 8, 0xFF);
    // Write mode 2 stores a colour; read map select and colour compare see it.
    set(0x3CE, 5, 0x02);
    ega.memWrite(0xA0010, 0x05);
    for (uint8_t plane = 0; plane < 4; ++plane) {
        set(0x3CE, 4, plane);
        CHECK(ega.memRead(0xA0010) == (plane & 1 ? 0 : 0xFF));
    }
    set(0x3CE, 5, 0x0A);
    set(0x3CE, 7, 0x0F);
    set(0x3CE, 2, 0x05);
    CHECK(ega.memRead(0xA0010) == 0xFF);
    set(0x3CE, 2, 0x04);
    CHECK(ega.memRead(0xA0010) == 0x00);
    // Write mode 1 copies all planes through the latches.
    set(0x3CE, 5, 0x01);
    ega.memRead(0xA0010);
    ega.memWrite(0xA0020, 0x00);
    // Write mode 0 with a bit mask and XOR keeps the other pixels.
    set(0x3CE, 5, 0x00);
    set(0x3CE, 8, 0x0F);
    set(0x3CE, 3, 0x18);
    set(0x3C4, 2, 0x01);
    ega.memRead(0xA0020);
    ega.memWrite(0xA0020, 0xFF);
    set(0x3CE, 4, 0);
    CHECK(ega.memRead(0xA0020) == 0xF0);
    set(0x3CE, 4, 2);
    CHECK(ega.memPeek(0xA0020) == 0xFF);
    // The other CRT controller address.
    ega.ioWrite(0x3C2, 0x02);
    CHECK(ega.decodes(0x3B4) && !ega.decodes(0x3D4));
}

void testDiskImages(const QDir &dir)
{
    std::string error;
    CHECK(fb::DiskImage::floppyGeometry(368640) == (fb::DiskGeometry{40, 2, 9}));
    CHECK(fb::DiskImage::floppyGeometry(163840) == (fb::DiskGeometry{40, 1, 8}));
    CHECK(!fb::DiskImage::floppyGeometry(1474560).valid());
    using fb::FloppyType;
    CHECK(fb::DiskImage::floppyGeometry(1474560, FloppyType::M1_44) == (fb::DiskGeometry{80, 2, 18}));
    CHECK(fb::DiskImage::floppyGeometry(1228800, FloppyType::M1_2) == (fb::DiskGeometry{80, 2, 15}));
    CHECK(fb::DiskImage::floppyGeometry(368640, FloppyType::M1_2) == (fb::DiskGeometry{40, 2, 9}));
    CHECK(fb::DiskImage::floppyGeometry(737280, FloppyType::M1_44) == (fb::DiskGeometry{80, 2, 9}));
    CHECK(!fb::DiskImage::floppyGeometry(1474560, FloppyType::M1_2).valid());
    CHECK(!fb::DiskImage::floppyGeometry(368640, FloppyType::K720).valid());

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

    c = {};
    c.machine = fb::MachineType::Generic286;
    c.bios = fb::defaultBios(c.machine);
    c.ramKb = 4096;
    c.floppyDrives = 0;
    CHECK(fb::validate(c).empty() && c.clockMhz() == 12);
    c.cpuMhz = 11;
    CHECK(hasFatal(c));
    c.cpuMhz = 25;
    c.hardDisks[0] = {"a.img", 1024, 16, 63};
    CHECK(!hasFatal(c));
    c.serial[0].type = c.serial[1].type = fb::SerialType::Mouse;
    CHECK(hasFatal(c));
    c.serial[1].type = fb::SerialType::File;
    CHECK(hasFatal(c));  // no file chosen
    c.serial[1].file = "out.txt";
    CHECK(!hasFatal(c));
    c.bios = fb::BiosVersion::At1985Nov;  // IBM BIOS on a clone, but not at 25 MHz
    c.floppyDrives = 1;
    CHECK(hasFatal(c));
    c.cpuMhz = 0;
    CHECK(!hasFatal(c) && c.clockMhz() == 8);
    c.machine = fb::MachineType::At5170;
    CHECK(!hasFatal(c));
    c.bios = fb::BiosVersion::Atlas286;
    CHECK(hasFatal(c));  // made for another board

    c = {};
    c.video = fb::VideoType::Ega;
    CHECK(fb::validate(c).empty());
    c.machine = fb::MachineType::Pc5150;
    c.bios = fb::BiosVersion::Pc1981Oct;
    CHECK(hasFatal(c));  // would never start the card's ROM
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

    EmulatorConfig at;
    at.machine.machine = fb::MachineType::At5170;
    at.machine.bios = fb::BiosVersion::AtlasAt;
    at.machine.cpuMhz = 6;
    at.machine.ramKb = 2048;
    at.machine.video = fb::VideoType::Ega;
    at.machine.customVideoBios = toPath(dir.filePath("ega.bin"));
    at.machine.floppies[0].type = fb::FloppyType::M1_44;
    at.machine.hardDisks[0] = {toPath(dir.filePath("hd.img")), 1000, 16, 63};
    at.machine.serial[0].type = fb::SerialType::Mouse;
    at.machine.serial[1] = {fb::SerialType::File, toPath(dir.filePath("com2.txt"))};
    const QString atFile = dir.filePath("at.fluxbox");
    CHECK(saveConfig(atFile, at, error) && loadConfig(atFile, b, error));
    CHECK(b.machine.machine == at.machine.machine && b.machine.bios == at.machine.bios);
    CHECK(b.machine.cpuMhz == 6 && b.machine.ramKb == 2048 && b.machine.video == fb::VideoType::Ega);
    CHECK(fromPath(b.machine.customVideoBios) == dir.filePath("ega.bin"));
    CHECK(b.machine.floppies[0].type == fb::FloppyType::M1_44 && b.machine.floppies[1].type == fb::FloppyType::M1_2);
    CHECK(b.machine.hardDisks[0].sectors == 63);
    CHECK(b.machine.serial[0].type == fb::SerialType::Mouse && b.machine.serial[1].type == fb::SerialType::File);
    CHECK(fromPath(b.machine.serial[1].file) == dir.filePath("com2.txt"));
    CHECK(loadConfig(file, b, error));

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
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "ps2", "video": "cga"})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "xt", "video": "vga"})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "at", "video": "cga", "ramKb": 640, "cpuMhz": 12})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "xt", "video": "cga", "serial": [{"device": "modem"}]})"));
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
    testClock();
    testKeyboardController();
    testSerial();
    testAtDisk(dir);
    testEga();
    testDiskImages(dir);
    testValidation();
    testConfigFiles(dir);
    testRoms();
    testKeymap();
    std::printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}

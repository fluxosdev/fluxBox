// Tests that need no ROM images: chips, disk images, configuration files and settings.
#include "fpu_vectors.h"

#include "core/cmos_rtc.h"
#include "core/cpu286.h"
#include "core/cpu386.h"
#include "core/cpu8088.h"
#include "core/disk_image.h"
#include "core/dma8237.h"
#include "core/ega.h"
#include "core/hdc_ata.h"
#include "core/hdc_xebec.h"
#include "core/kbc8042.h"
#include "core/machine.h"
#include "core/pic8259.h"
#include "core/pit8253.h"
#include "core/roms.h"
#include "core/serial_devices.h"
#include "core/sound_blaster.h"
#include "core/vga.h"
#include "ui/config_file.h"
#include "ui/emulator_thread.h"
#include "ui/keymap.h"
#include "ui/settings_dialog.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QTemporaryDir>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <memory>
#include <random>
#include <utility>
#include <vector>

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

// Counting many clocks at once has to give what counting them one by one does.
void testPitSkip()
{
    std::mt19937 random(8253);
    int different = 0, skipped = 0;
    for (int program = 0; program < 3000; ++program) {
        fb::Pit8253 one, many;
        auto both = [&](auto &&action) { action(one); action(many); };
        for (int step = 0; step < 12; ++step) {
            const int channel = int(random() % 3);
            if (random() % 3) {
                const unsigned mode = random() % 6, bcd = random() % 8 == 0;
                const unsigned count = random() % 2 ? random() % 20 : random() % 65536;
                both([&](fb::Pit8253 &p) {
                    p.write(3, uint8_t(channel << 6 | 0x30 | mode << 1 | bcd));
                    p.write(channel, uint8_t(count));
                    p.write(channel, uint8_t(count >> 8));
                });
            } else {
                const bool level = random() % 2;
                both([&](fb::Pit8253 &p) { p.setGate(channel, level); });
            }
            for (int left = int(random() % 3000); left > 0;) {
                const int n = std::min(left, many.quietTicks());
                const std::array<bool, 3> before{many.out(0), many.out(1), many.out(2)};
                many.skip(n);
                for (int i = 0; i < n; ++i) {
                    one.tick();
                    different += std::array<bool, 3>{one.out(0), one.out(1), one.out(2)} != before;
                }
                skipped += n;
                left -= n;
                if (left-- > 0)
                    both([](fb::Pit8253 &p) { p.tick(); });
            }
            for (int c = 0; c < 3; ++c) {
                both([&](fb::Pit8253 &p) { p.write(3, uint8_t(c << 6)); });
                const int a = one.read(c) | one.read(c) << 8, b = many.read(c) | many.read(c) << 8;
                different += a != b || one.out(c) != many.out(c);
            }
        }
    }
    CHECK(different == 0);
    CHECK(skipped > 1000000);
}

// Ticks one of two equal devices all the time, and the other one like the machine does:
// only when quietClocks() says that it matters. Interrupts have to come at the same time.
template <typename Device> void tickBoth(Device &always, Device &late, int64_t clocks, int piece)
{
    int owed = 0, quiet = 0, different = 0;
    for (; clocks > 0; clocks -= piece) {
        always.tick(piece);
        if (owed + piece < quiet) {
            owed += piece;
        } else {
            if (owed)
                late.tick(owed);
            late.tick(piece);
            owed = 0;
            quiet = late.quietClocks();
        }
        different += always.irq() != late.irq();
    }
    if (owed)
        late.tick(owed);
    CHECK(different == 0);
}

void testQuietClocks(const QDir &dir)
{
    // The PC/XT's fixed disk adapter, reading two sectors by DMA.
    std::string error;
    const auto file = toPath(dir.filePath("xebec.img"));
    CHECK(fb::DiskImage::create(file, {306, 4, 17}, error));
    struct Xt {
        std::vector<uint8_t> memory = std::vector<uint8_t>(0x10000, 0xEE);
        fb::Dma8237 dma;
        fb::HdcXebec disk{dma};
    } xt[2];
    for (Xt &x : xt) {
        x.dma.connect([&x](uint32_t a) { return x.memory[a & 0xFFFF]; },
                      [&x](uint32_t a, uint8_t v) { x.memory[a & 0xFFFF] = v; });
        x.dma.reset();
        x.disk.reset();
        x.disk.attach(0, fb::DiskImage::openHardDisk(file, {306, 4, 17}, error));
        x.dma.write(0x0B, 0x47);  // channel 3, single transfers to memory at 1000h
        for (int v : {0x00, 0x10})
            x.dma.write(6, uint8_t(v));
        for (int v : {0xFF, 0x03})
            x.dma.write(7, uint8_t(v));
        x.dma.write(0x0A, 3);
        x.disk.write(2, 0);
        x.disk.write(3, 3);
        for (int v : {0x08, 0x01, 0x05, 0x10, 0x02, 0x00})  // head 1, sector 5, cylinder 16
            x.disk.write(0, uint8_t(v));
    }
    for (int piece : {1, 7, 100})
        tickBoth(xt[0].disk, xt[1].disk, 400000, piece);
    CHECK(xt[0].disk.irq());
    CHECK(xt[0].memory == xt[1].memory && xt[0].memory[0x1000] == 0 && xt[0].memory[0x13FF] == 0
          && xt[0].memory[0x1400] == 0xEE);
    CHECK(xt[0].dma.takeStolenClocks() == xt[1].dma.takeStolenClocks());

    // The keyboard controller: a self-test, then the keyboard's reset and keys.
    fb::Kbc8042 kbc[2];
    for (int step = 0; step < 6; ++step) {
        for (fb::Kbc8042 &k : kbc) {
            if (step == 0) k.reset();
            if (step == 0) k.writeCommand(0xAA);
            if (step == 1) k.writeCommand(0x60);
            if (step == 2) k.writeData(0x45);
            if (step == 3) k.writeData(0xFF);
            if (step == 4) k.keyEvent(0x1E, true);
            if (step == 4) k.keyEvent(0x1E, false);
        }
        tickBoth(kbc[0], kbc[1], 1600000, 13);
        CHECK(kbc[0].readStatus() == kbc[1].readStatus() && kbc[0].readData() == kbc[1].readData());
    }

    // The same with a mouse that reports, while keys are pressed and bytes left waiting.
    fb::Kbc8042 both[2];
    int fromMouse = 0, fromKeyboard = 0;
    for (int step = 0; step < 400; ++step) {
        for (fb::Kbc8042 &k : both) {
            if (step == 0) k.setMouse(true), k.setEnhancedKeyboard(true), k.reset();
            if (step == 1) k.writeCommand(0x60);
            if (step == 2) k.writeData(0x47);
            if (step == 3 || step == 20 || step == 200) k.writeCommand(0xD4);
            if (step == 4 || step == 201) k.writeData(0xFF);
            if (step == 21) k.writeData(0xF4);
            if (step > 21 && step % 3 == 0) k.moveMouse(step, -step, step >> 4 & 7);
            if (step % 7 == 0) k.keyEvent(0x148, step % 2);
        }
        tickBoth(both[0], both[1], step < 20 ? 400000 : 9000, 13);
        CHECK(both[0].readStatus() == both[1].readStatus());
        if (step % 5 == 0)
            continue;
        if (both[0].readStatus() & 1)
            ++(both[0].readStatus() & 0x20 ? fromMouse : fromKeyboard);
        const bool same = both[0].readData() == both[1].readData();
        CHECK(same);
    }
    CHECK(fromMouse > 50 && fromKeyboard > 50);

    // The clock's periodic and update interrupts.
    fb::CmosRtc rtc[2];
    for (fb::CmosRtc &r : rtc) {
        r.setTime(1990, 1, 1, 2, 12, 0, 0);
        for (auto [reg, v] : {std::pair{0x0A, 0x26}, std::pair{0x0B, 0x52}}) {
            r.select(uint8_t(reg));
            r.write(uint8_t(v));
        }
    }
    for (int i = 0; i < 300; ++i) {
        tickBoth(rtc[0], rtc[1], 31000, 11);
        for (int reg : {0x00, 0x0C}) {
            rtc[0].select(uint8_t(reg));
            rtc[1].select(uint8_t(reg));
            const bool same = rtc[0].read() == rtc[1].read();
            CHECK(same);
        }
    }

    // A serial mouse, which identifies itself and then moves.
    fb::Uart8250 uart[2];
    fb::SerialMouse *mouse[2];
    for (int i = 0; i < 2; ++i) {
        auto m = std::make_unique<fb::SerialMouse>();
        mouse[i] = m.get();
        uart[i].attach(std::move(m));
        uart[i].reset();
        uart[i].write(3, 0x80);
        uart[i].write(0, 96);
        uart[i].write(3, 0x02);
        uart[i].write(1, 0x03);
        uart[i].write(4, 0x0B);
    }
    int received = 0;
    for (int i = 0; i < 40; ++i) {
        tickBoth(uart[0], uart[1], 20000, 9);
        if (i % 8 == 4)
            for (fb::SerialMouse *m : mouse)
                m->move(i, -i, i >> 3 & 3);
        const int status = uart[0].read(5);
        received += status & 1;
        CHECK(status == uart[1].read(5) && uart[0].read(2) == uart[1].read(2));
        CHECK(uart[0].read(0) == uart[1].read(0));
    }
    CHECK(received > 3);
}

// A machine brings its devices up to date when something happens in them. That is no
// different from doing it after every instruction, which is what run(1) amounts to.
void testScheduling(bool is486)
{
    fb::RomLibrary library;
    library.scan(FLUXBOX_SEABIOS_DIR);
    fb::MachineConfig c;
    c.machine = fb::MachineType::Generic386;
    c.bios = fb::BiosVersion::SeaBios;
    c.ramKb = 1024;
    c.video = fb::VideoType::Vga;
    if (is486) {
        c.machine = fb::MachineType::Generic486;
        c.ps2Mouse = c.soundBlaster.fitted = c.network.fitted = c.cdrom.fitted = true;
    } else {
        c.serial[0].type = fb::SerialType::Mouse;
    }
    std::unique_ptr<fb::Machine> often, rarely;
    std::time_t started;
    do {  // both have to start in the same second of the host's clock
        started = std::time(nullptr);
        often = std::make_unique<fb::Machine>(c, fb::selectRoms(library, c));
        rarely = std::make_unique<fb::Machine>(c, fb::selectRoms(library, c));
    } while (std::time(nullptr) != started);

    int different = 0, idle = 0;
    for (int i = 0; i < 300 && !different; ++i) {
        rarely->run(fb::Machine::kClockHz / 100);
        while (often->clock() < rarely->clock())
            often->run(1);
        different += often->clock() != rarely->clock() || often->codeSegment() != rarely->codeSegment()
                     || often->instructionPointer() != rarely->instructionPointer();
        different += often->takeAudio() != rarely->takeAudio();
        different += often->video().frameCount() != rarely->video().frameCount();
        different += often->video().frame().rgb != rarely->video().frame().rgb;
        if (i % 20 == 0)
            for (uint32_t a = 0; a < 0x100000; ++a)
                different += often->peek(a) != rarely->peek(a);
        if (i % 50 == 0)
            for (fb::Machine *m : {often.get(), rarely.get()}) {
                m->key(0x1E, i % 100 == 0);
                m->moveMouse(3, 4, 0);
            }
        idle += rarely->video().frameCount() > 100;
    }
    CHECK(different == 0);
    CHECK(idle > 0);
}

fb::Fpu::Reg fpuRun(fb::Fpu &fpu, std::initializer_list<unsigned> opcodes)
{
    for (unsigned op : opcodes)
        fpu.execute(op, nullptr, {});
    return fpu.st(0);
}

template <class T> T fpuStore(fb::Fpu &fpu, unsigned opcode)
{
    std::array<uint8_t, fb::Fpu::kMaxOperand> data{};
    CHECK(fb::Fpu::operand(opcode).size == int(sizeof(T)) && fb::Fpu::operand(opcode).write);
    CHECK(fpu.execute(opcode, data.data(), {}));
    T v;
    std::memcpy(&v, data.data(), sizeof v);
    return v;
}

template <class T> void fpuLoad(fb::Fpu &fpu, unsigned opcode, T v)
{
    std::array<uint8_t, fb::Fpu::kMaxOperand> data{};
    std::memcpy(data.data(), &v, sizeof v);
    fpu.execute(opcode, data.data(), {});
}

void fpuPush(fb::Fpu &fpu, const fb::Fpu::Reg &r)
{
    std::array<uint8_t, fb::Fpu::kMaxOperand> data{};
    for (size_t i = 0; i < 8; ++i)
        data[i] = uint8_t(r.sig >> i * 8);
    data[8] = uint8_t(r.se);
    data[9] = uint8_t(r.se >> 8);
    fpu.execute(0x328, data.data(), {});
}

void testFpu()
{
    using fb::Fpu;
    for (const FpuVector &v : kFpuVectors) {
        Fpu fpu(Fpu::Model::I80287);
        fpuLoad(fpu, 0x128, v.controlWord);
        fpuPush(fpu, v.st1);
        fpuPush(fpu, v.st0);
        const Fpu::Reg r = fpuRun(fpu, {v.opcode});
        CHECK(r.sig == v.result.sig && r.se == v.result.se && (fpu.statusWord() & 0x3F) == v.exceptions);
    }

    // What detection code looks at, and the 8087's interrupt enable mask.
    Fpu old(Fpu::Model::I8087), fpu(Fpu::Model::I80287);
    CHECK(old.controlWord() == 0x03FF && fpu.controlWord() == 0x037F);
    CHECK(old.statusWord() == 0 && old.tagWord() == 0xFFFF);
    fpuRun(old, {0x3E0});
    fpuRun(fpu, {0x3E1});
    CHECK(old.controlWord() == 0x037F && fpu.controlWord() == 0x037F);

    // Infinity has no sign until a program asks for it, unlike on a 387.
    fpuRun(fpu, {0x1E8, 0x1EE, 0x6F9, 0x1C0, 0x1E0, 0x6D9});
    CHECK((fpu.statusWord() & 0x4500) == 0x4000);

    // Transcendental functions, correctly rounded.
    auto is = [](const Fpu::Reg &r, uint16_t se, uint64_t sig) { return r.se == se && r.sig == sig; };
    CHECK(is(fpuRun(fpu, {0x3E3, 0x1E8, 0x1E8, 0x1F3}), 0x3FFE, 0xC90FDAA22168C235));         // atan 1 = pi/4
    fpuRun(fpu, {0x3E3, 0x1E8});
    fpuLoad(fpu, 0x700, int16_t(10));
    CHECK(is(fpuRun(fpu, {0x1F1}), 0x4000, 0xD49A784BCD1B8AFE));                              // log2 10
    fpuRun(fpu, {0x3E3, 0x1E8, 0x1E0, 0x1E8, 0x1FD});                                       // 1 * 2^-1
    CHECK(is(fpuRun(fpu, {0x1F0}), 0x3FFD, 0xD413CCCFE7799211));                              // sqrt 2 - 1
    fpuRun(fpu, {0x3E3, 0x1ED, 0x1F2});                                                     // tan(ln 2)
    CHECK(is(fpu.st(0), 0x3FFF, 0x8000000000000000) && is(fpu.st(1), 0x3FFE, 0xD4A4E16D21FF043C));

    // Conversions.
    fpuRun(fpu, {0x3E3});
    fpuLoad(fpu, 0x700, int16_t(-1234));
    CHECK(fpuStore<float>(fpu, 0x110) == -1234.0f && fpuStore<double>(fpu, 0x510) == -1234.0);
    CHECK(fpuStore<int64_t>(fpu, 0x738) == -1234);
    fpuLoad(fpu, 0x500, 2.5);
    CHECK(fpuStore<int32_t>(fpu, 0x310) == 2);                // to even
    const auto bcd = fpuStore<std::array<uint8_t, 10>>(fpu, 0x730);
    CHECK(bcd[0] == 3 && bcd[1] == 0 && bcd[9] == 0);         // always half up
    fpuLoad(fpu, 0x500, 40000.0);
    CHECK(fpuStore<int16_t>(fpu, 0x718) == -32768 && (fpu.statusWord() & Fpu::I));

    // Stack faults, and FPREM with the quotient's low bits.
    fpuRun(fpu, {0x3E3, 0x0C1});
    CHECK(is(fpu.st(0), 0xFFFF, 0xC000000000000000) && (fpu.statusWord() & 0x3F) == Fpu::I);
    fpuRun(fpu, {0x3E3});
    fpuLoad(fpu, 0x700, int16_t(5));
    fpuLoad(fpu, 0x700, int16_t(33));
    fpuRun(fpu, {0x1F8});
    CHECK(fpuStore<int16_t>(fpu, 0x710) == 3 && (fpu.statusWord() & 0x4700) == 0x4100);  // 6 rest 3

    // An unmasked exception leaves the operands alone and asks for an interrupt.
    fpuRun(fpu, {0x3E3});
    fpuLoad(fpu, 0x128, uint16_t(0x037B));
    fpuRun(fpu, {0x1E8, 0x1EE});
    CHECK(!fpu.interrupt());
    fpuRun(fpu, {0x6F9});
    CHECK(fpu.interrupt() && fpu.tagWord() == 0x1FFF);
    CHECK((fpu.statusWord() & 0x8084) == 0x8084);
    fpuRun(fpu, {0x3E2});
    CHECK(!fpu.interrupt());

    // The whole state survives FSAVE and FRSTOR.
    fpuRun(fpu, {0x3E3, 0x1EB, 0x1EC});
    std::array<uint8_t, Fpu::kMaxOperand> state{};
    fpu.execute(0x530, state.data(), {});
    CHECK(fpu.tagWord() == 0xFFFF);
    fpu.execute(0x520, state.data(), {});
    CHECK(is(fpu.st(0), 0x3FFD, 0x9A209A84FBCFF799) && is(fpu.st(1), 0x4000, 0xC90FDAA22168C235));
}

// What the 80387 does differently from its predecessors.
void testFpu387()
{
    using fb::Fpu;
    Fpu fpu(Fpu::Model::I80387);
    auto is = [](const Fpu::Reg &r, uint16_t se, uint64_t sig) { return r.se == se && r.sig == sig; };
    auto condition = [&fpu] { return fpu.statusWord() & 0x4700; };
    CHECK(fpu.controlWord() == 0x037F);

    fpuRun(fpu, {0x1E8, 0x1FB});  // FSINCOS of 1
    CHECK(is(fpu.st(0), 0x3FFE, 0x8A51407DA8345C92) && is(fpu.st(1), 0x3FFE, 0xD76AA47848677021));
    CHECK(is(fpuRun(fpu, {0x3E3, 0x1E8, 0x1FE}), 0x3FFE, 0xD76AA47848677021));  // FSIN
    CHECK(is(fpuRun(fpu, {0x3E3, 0x1E8, 0x1FF}), 0x3FFE, 0x8A51407DA8345C92));  // FCOS
    fpuRun(fpu, {0x3E3});
    fpuLoad(fpu, 0x500, 1e20);  // too large: left alone, with C2 set
    fpuRun(fpu, {0x1FE});
    CHECK(fpuStore<double>(fpu, 0x510) == 1e20 && (condition() & 0x0400));

    // FPTAN and F2XM1 take arguments the 8087 could not.
    fpuRun(fpu, {0x3E3});
    fpuLoad(fpu, 0x500, -0.75);
    CHECK(is(fpuRun(fpu, {0x1F0}), 0xBFFD, 0xCF901F5CE48EAD21));
    fpuRun(fpu, {0x3E3});
    fpuLoad(fpu, 0x500, 0x1p62);  // near the end of the range
    CHECK(is(fpuRun(fpu, {0x1F2}), 0x3FFF, 0x8000000000000000) && !(condition() & 0x0400));
    fpuRun(fpu, {0x5D8});
    CHECK(fpuStore<double>(fpu, 0x510) == 0.98826873004371843);

    // FPREM1 rounds the quotient to the nearest: 33 - 7 * 5.
    fpuRun(fpu, {0x3E3});
    fpuLoad(fpu, 0x700, int16_t(5));
    fpuLoad(fpu, 0x700, int16_t(33));
    fpuRun(fpu, {0x1F5});
    CHECK(fpuStore<int16_t>(fpu, 0x710) == -2 && condition() == 0x4300);

    // Infinities have signs, and FUCOM accepts a quiet NaN.
    fpuRun(fpu, {0x3E3, 0x1E8, 0x1EE, 0x6F9, 0x1C0, 0x1E0, 0x6D9});
    CHECK(condition() == 0x0100);
    fpuRun(fpu, {0x3E3, 0x1EE, 0x1EE, 0x6F9, 0x3E2, 0x1C0, 0x2E9});  // 0 / 0, then FUCOMPP
    CHECK(condition() == 0x4500 && !(fpu.statusWord() & Fpu::I));
}

// One megabyte of memory and nothing else.
struct RamBus : fb::CpuBus {
    std::vector<uint8_t> ram = std::vector<uint8_t>(0x100000);
    int portReads = 0, portWrites = 0;
    bool direct = false;  // the processor may keep pointers to pages
    uint8_t memRead(uint32_t a) override { return ram[a & 0xFFFFF]; }
    void memWrite(uint32_t a, uint8_t v) override { ram[a & 0xFFFFF] = v; }
    uint8_t ioRead(uint16_t) override { ++portReads; return 0xFF; }
    void ioWrite(uint16_t, uint8_t) override { ++portWrites; }
    bool interruptPending() override { return false; }
    uint8_t interruptAcknowledge() override { return 0; }
    uint8_t *directPage(uint32_t a, bool) override { return direct ? &ram[a & 0xFF000] : nullptr; }
    int word(uint32_t a) const { return ram[a] | ram[a + 1] << 8; }
    void load(uint32_t a, std::initializer_list<uint8_t> code) { std::copy(code.begin(), code.end(), ram.begin() + a); }
};

void testCoprocessorBus()
{
    using fb::Fpu;
    {
        RamBus bus;
        fb::Cpu8088 cpu(bus);
        Fpu fpu(Fpu::Model::I8087);
        cpu.attach(&fpu);
        cpu.sregs[fb::Cpu8088::CS] = cpu.sregs[fb::Cpu8088::SS] = 0;
        cpu.regs[fb::Cpu8088::SP] = 0x1000;
        cpu.ip = 0x100;
        bus.load(8, {0x00, 0x02, 0, 0});  // NMI handler at 0:0200
        // WAIT FLDPI, WAIT FISTP [0400], WAIT, HLT
        bus.load(0x100, {0x9B, 0xD9, 0xEB, 0x9B, 0xDF, 0x1E, 0x00, 0x04, 0x9B, 0xF4});
        int clocks = 0;
        auto step = [&] { const int n = cpu.step(); fpu.tick(n); clocks += n; };
        for (int i = 0; i < 100 && !cpu.halted(); ++i)
            step();
        CHECK(cpu.halted() && bus.word(0x400) == 3 && clocks > 110 && clocks < 200);

        // With an error pending WAIT holds the processor until the NMI handler clears it.
        // FLDCW [0402], FLD1, FLDZ, FDIVP, WAIT, HLT
        bus.load(0x402, {0x7B, 0x03});
        bus.load(0x100, {0xD9, 0x2E, 0x02, 0x04, 0xD9, 0xE8, 0xD9, 0xEE, 0xDE, 0xF9, 0x9B, 0xF4});
        bus.load(0x200, {0xD9, 0x36, 0x10, 0x04, 0xDB, 0xE2, 0xCF});  // FNSTENV [0410], FNCLEX, IRET
        cpu.reset();
        cpu.sregs[fb::Cpu8088::CS] = 0;
        cpu.regs[fb::Cpu8088::SP] = 0x1000;
        cpu.ip = 0x100;
        for (int i = 0; i < 100; ++i)
            step();
        CHECK(!cpu.halted() && cpu.ip == 0x10A && fpu.interrupt());
        cpu.raiseNmi();
        for (int i = 0; i < 10; ++i)
            step();
        CHECK(cpu.halted() && !fpu.interrupt());
        CHECK(bus.word(0x416) == 0x0108 && bus.word(0x418) == 0x06F9);  // the FDIVP and its opcode
    }

    RamBus bus;
    fb::Cpu286 cpu(bus);
    Fpu fpu(Fpu::Model::I80287, 3, 2);
    cpu.attach(&fpu);
    for (int seg = fb::Cpu286::ES; seg <= fb::Cpu286::DS; ++seg)
        cpu.loadRealSegment(seg, 0);
    auto run = [&](std::initializer_list<uint8_t> code, int steps) {
        bus.load(0x100, code);
        cpu.s.ip = 0x100;
        cpu.s.regs[fb::Cpu286::SP] = 0x1000;
        for (int i = 0; i < steps; ++i)
            fpu.tick(cpu.step());
        return int(cpu.s.ip);
    };
    bus.load(7 * 4, {0x00, 0x07, 0, 0});
    bus.load(9 * 4, {0x00, 0x09, 0, 0});
    CHECK(run({0xDB, 0xE3, 0xD9, 0xEE, 0xD9, 0xE4, 0x9B, 0xDF, 0xE0}, 30) >= 0x109);
    CHECK((cpu.s.regs[fb::Cpu286::AX] & 0xC5FF) == 0x4000);     // FNSTSW AX after FTST of zero
    CHECK(run({0xDD, 0x06, 0xFC, 0xFF}, 1) == 0x900);           // an operand past the segment's end
    CHECK(bus.word(0xFFA) == 0x100);                            // reported at the instruction
    cpu.holdBusy(true);
    CHECK(run({0xDD, 0x3E, 0x00, 0x04, 0xD9, 0xE8}, 9) == 0x104);  // FNSTSW passes, FLD1 waits
    cpu.holdBusy(false);
    cpu.s.msw |= fb::Cpu286::EM;
    CHECK(run({0xD9, 0xE8}, 1) == 0x700);                       // software emulation
    cpu.s.msw &= uint16_t(~fb::Cpu286::EM);

    // FSETPM makes the 80287 report selectors and offsets instead of addresses.
    cpu.loadRealSegment(fb::Cpu286::DS, 0x1230);
    bus.load(0x12304, {0, 0, 0x80, 0x3F});
    run({0xDB, 0xE4, 0xD9, 0x06, 0x04, 0x00, 0x9B, 0xD9, 0x36, 0x00, 0x04}, 20);
    CHECK(bus.word(0x12706) == 0x102 && bus.word(0x12708) == 0);
    CHECK(bus.word(0x1270A) == 4 && bus.word(0x1270C) == 0x1230);
}

// The table at 800h, with something in the bytes that LOADALL skips.
void testLoadAll()
{
    using fb::Cpu286;
    for (const uint8_t msw : {uint8_t(0x00), uint8_t(0x0E)}) {
        RamBus bus;
        Cpu286 cpu(bus);
        cpu.loadRealSegment(Cpu286::CS, 0);
        cpu.s.ip = 0x100;
        bus.load(0x100, {0x0F, 0x05});
        std::fill_n(bus.ram.begin() + 0x800, 0x66, uint8_t(0xFF));
        bus.load(0x806, {msw, 0});
        bus.load(0x818, {0x02, 0x00, 0x34, 0x12});  // flags, IP
        bus.load(0x834, {0x78, 0x56});              // AX
        bus.load(0x83C, {0x00, 0x00, 0x02, 0x93, 0xFF, 0xFF});  // CS at 20000h
        cpu.step();
        CHECK(cpu.s.msw == (0xFFF0 | msw));
        CHECK(cpu.s.ip == 0x1234 && cpu.s.regs[Cpu286::AX] == 0x5678 && cpu.s.seg[Cpu286::CS].base == 0x20000);
    }
}

// Ports that the I/O privilege level forbids are not touched, and the handler finds SI,
// DI and CX as they were, so that it can carry out the instruction or start it again.
void testStringPrivilege()
{
    using fb::Cpu286;
    struct { std::initializer_list<uint8_t> code; int wide, repeated; bool in; } const cases[] = {
        {{0x6C, 0xF4}, 0, 0, true},  {{0xF3, 0x6D, 0xF4}, 1, 1, true},
        {{0x6E, 0xF4}, 0, 0, false}, {{0xF3, 0x6F, 0xF4}, 1, 1, false},
    };
    for (const auto &c : cases) {
        for (bool allowed : {false, true}) {
            RamBus bus;
            Cpu286 cpu(bus);
            bus.load(0x708, {0xFF, 0xFF, 0, 0, 0, 0x9B, 0, 0, 0xFF, 0xFF, 0, 0, 0, 0x93, 0, 0});  // for level 0
            bus.load(0x602, {0x00, 0x70, 0x10, 0});                      // SP0 and SS0
            bus.load(0x800 + 13 * 8, {0x00, 0x10, 0x08, 0, 0, 0x86, 0, 0});
            bus.ram[0x1000] = 0xF4;
            bus.load(0x4000, c.code);
            Cpu286::State &s = cpu.s;
            s.gdt = {0x700, 0x17};
            s.idt = {0x800, 0xFF};
            s.tr = {0x18, 0x600, 43, 0x83};
            s.msw |= Cpu286::PE;
            s.cpl = 3;
            s.flags = uint16_t(Cpu286::AlwaysSet | (allowed ? 0x3000 : 0));
            s.seg[Cpu286::CS] = {0x0B, 0, 0xFFFF, 0xFB};
            for (int seg : {int(Cpu286::DS), int(Cpu286::ES), int(Cpu286::SS)})
                s.seg[seg] = {0x13, 0, 0xFFFF, 0xF3};
            s.ip = 0x4000;
            s.regs[Cpu286::SP] = 0x8000;
            s.regs[Cpu286::SI] = 0x5000;
            s.regs[Cpu286::DI] = 0x6000;
            s.regs[Cpu286::CX] = 8;
            // Without the privilege for the ports there is a fault, and with it for the HLT.
            for (int i = 0; i < 20 && !cpu.halted(); ++i)
                cpu.step();
            const int moved = !allowed ? 0 : (c.repeated ? 8 : 1) * (c.wide ? 2 : 1);
            CHECK(cpu.halted() && s.ip == 0x1001 && bus.word(s.regs[Cpu286::SP]) == 0);
            CHECK(bus.word(uint32_t(s.regs[Cpu286::SP]) + 2) == 0x4000 + (allowed ? 1 + c.repeated : 0));
            CHECK(s.regs[Cpu286::SI] == 0x5000 + (c.in ? 0 : moved) && s.regs[Cpu286::DI] == 0x6000 + (c.in ? moved : 0));
            CHECK(s.regs[Cpu286::CX] == (allowed && c.repeated ? 0 : 8));
            CHECK((c.in ? bus.portReads : bus.portWrites) == moved && (c.in ? bus.portWrites : bus.portReads) == 0);
        }
    }
}

// INVLPG must also work for a page that has lost its place in the translation cache to
// another one: nothing that ran there before may run again, nor the rest of the page that
// the instruction itself is in.
void testInvalidatedCode()
{
    using fb::Cpu386;
    for (int bits = 0; bits < 8; ++bits) {
        const bool recompile = bits & 1, evicted = bits & 2, own = bits & 4;
        RamBus bus;
        bus.direct = true;
        Cpu386 cpu(bus);
        cpu.become486(0x0435);
        cpu.reset();
        if (recompile && !(Cpu386::canRecompile() && cpu.enableRecompiler()))
            continue;
        // Everything is mapped where it is, up to the pages at 200000h that are all the same.
        bus.load(0x2000, {0x07, 0x30, 0, 0});
        for (uint32_t page = 0; page < 1024; ++page) {
            const uint32_t to = page < 0x100 ? page << 4 : 0x300;
            bus.load(0x3000 + page * 4, {0x07, uint8_t(to), uint8_t(to >> 8), 0});
        }
        const uint8_t other = evicted ? 0x40 : 0x50;  // page 204h has the same place as page 4
        if (own) {
            // MOV AL,[204000]; page 4 becomes page 8; INVLPG [4000]; JMP $+2; MOV BL,1 or 2; HLT
            for (uint32_t at : {0x4000u, 0x8000u})
                bus.load(at, {0xA0, 0, other, 0x20, 0, 0xC7, 0x05, 0x10, 0x30, 0, 0, 0x07, 0x80, 0, 0,
                              0x0F, 0x01, 0x3D, 0, 0x40, 0, 0, 0xEB, 0, 0xB3, uint8_t(at >> 14), 0xF4});
        } else {
            for (uint32_t at : {0x4000u, 0x8000u})
                bus.load(at, {0xB3, uint8_t(at >> 14), 0xC3});  // MOV BL,1 or 2; RET
            // Calls it 50 times, does the same as above, and calls it 50 times more.
            bus.load(0xA000, {0xBF, 2, 0, 0, 0, 0xB9, 50, 0, 0, 0, 0xFF, 0xD6, 0xE2, 0xFC, 0x4F, 0x75, 0x01, 0xF4,
                              0xA0, 0, other, 0x20, 0, 0xC7, 0x05, 0x10, 0x30, 0, 0, 0x07, 0x80, 0, 0,
                              0x0F, 0x01, 0x3D, 0, 0x40, 0, 0, 0xEB, 0xDB});
        }
        Cpu386::State &s = cpu.s;
        s.cr3 = 0x2000;
        s.cr0 |= Cpu386::PE | Cpu386::PG;
        for (int seg = Cpu386::ES; seg <= Cpu386::GS; ++seg)
            s.seg[seg] = {0x10, 0x93, true, 0, 0xFFFFFFFF};
        s.seg[Cpu386::CS] = {0x08, 0x9B, true, 0, 0xFFFFFFFF};
        s.regs[Cpu386::ESI] = 0x4000;
        s.regs[Cpu386::ESP] = 0x18000;
        s.eip = own ? 0x4000 : 0xA000;
        cpu.flushTlb();
        for (int i = 0; i < 10000 && !cpu.halted(); ++i)
            recompile ? cpu.run(100) : cpu.step();
        CHECK(cpu.halted() && (s.regs[Cpu386::EBX] & 0xFF) == 2);
    }
}

// What the 80486 has and the 80386 does not.
void test486()
{
    using fb::Cpu386;
    struct Rig {
        explicit Rig(bool is486, bool withFpu = true)
        {
            if (is486)
                cpu.become486(0x0435);
            if (withFpu)
                cpu.attach(&fpu);
            cpu.reset();
        }
        // In real mode at address 100h. Exceptions end in a HLT at 1000h + vector.
        void run(std::initializer_list<uint8_t> code)
        {
            for (int seg = Cpu386::ES; seg <= Cpu386::GS; ++seg)
                cpu.loadRealSegment(seg, 0);
            for (uint32_t v = 0; v < 32; ++v) {
                bus.load(v * 4, {uint8_t(v), 0x10, 0, 0});
                bus.ram[0x1000 + v] = 0xF4;
            }
            bus.load(0x100, code);
            cpu.s.eip = 0x100;
            cpu.s.regs[Cpu386::ESP] = 0x8000;
            go();
        }
        void go()
        {
            for (int i = 0; i < 100 && !cpu.halted(); ++i)
                fpu.tick(cpu.step());
            CHECK(cpu.halted());
        }
        // The exception that ended the program, or -1.
        int exception() const { return cpu.s.eip > 0x1000 && cpu.s.eip <= 0x1020 ? int(cpu.s.eip) - 0x1001 : -1; }
        uint32_t &reg(int r) { return cpu.s.regs[r]; }

        RamBus bus;
        fb::Fpu fpu{fb::Fpu::Model::I80486};
        Cpu386 cpu{bus};
    };
    {
        Rig r(true), old(false);
        CHECK(r.reg(Cpu386::EDX) == 0x0435 && r.cpu.s.cr0 == 0x60000010 && old.reg(Cpu386::EDX) == 0x0308);
        // PUSHFD, change AC and ID, POPFD, PUSHFD, POP EBX: how programs tell the processors apart.
        for (Rig *rig : {&r, &old})
            rig->run({0x66, 0x9C, 0x66, 0x58, 0x66, 0x35, 0, 0, 0x24, 0, 0x66, 0x50, 0x66, 0x9D, 0x66, 0x9C, 0x66, 0x5B, 0xF4});
        CHECK((r.reg(Cpu386::EBX) & 0x240000) == 0x240000 && !(old.reg(Cpu386::EBX) & 0x240000));
    }
    for (std::initializer_list<uint8_t> code : {std::initializer_list<uint8_t>{0x66, 0x0F, 0xC8, 0xF4}, {0x0F, 0xA2, 0xF4},
                                                {0x0F, 0xB0, 0xC1, 0xF4}, {0x0F, 0xC1, 0xC1, 0xF4}, {0x0F, 0x09, 0xF4}}) {
        Rig r(false);
        r.run(code);
        CHECK(r.exception() == 6);
    }
    {
        Rig r(true);
        r.run({0x66, 0xB8, 0x78, 0x56, 0x34, 0x12, 0x66, 0x0F, 0xC8, 0xF4});  // BSWAP EAX
        CHECK(r.reg(Cpu386::EAX) == 0x78563412);
    }
    for (bool fpu : {true, false}) {
        Rig r(true, fpu);
        r.run({0x66, 0x31, 0xC0, 0x0F, 0xA2, 0xF4});
        CHECK(r.reg(Cpu386::EAX) == 1 && r.reg(Cpu386::EBX) == 0x756E6547 && r.reg(Cpu386::EDX) == 0x49656E69
              && r.reg(Cpu386::ECX) == 0x6C65746E);
        Rig s(true, fpu);
        s.run({0x66, 0xB8, 1, 0, 0, 0, 0x0F, 0xA2, 0xF4});
        CHECK(s.reg(Cpu386::EAX) == 0x0435 && s.reg(Cpu386::EDX) == uint32_t(fpu));
    }
    {
        // CMPXCHG [400],CX with AX equal and then not; XADD [402],CX.
        Rig r(true);
        r.bus.load(0x400, {0x34, 0x12, 0x05, 0x00});
        r.run({0xB8, 0x34, 0x12, 0xB9, 0x22, 0x11, 0x0F, 0xB1, 0x0E, 0, 4, 0x9C, 0x5B,
               0x0F, 0xB1, 0x0E, 0, 4, 0x9C, 0x5A, 0x0F, 0xC1, 0x0E, 2, 4, 0xF4});
        CHECK(r.bus.word(0x400) == 0x1122 && (r.reg(Cpu386::EBX) & Cpu386::ZF));
        CHECK((r.reg(Cpu386::EAX) & 0xFFFF) == 0x1122 && !(r.reg(Cpu386::EDX) & Cpu386::ZF));
        CHECK(r.bus.word(0x402) == 0x1127 && (r.reg(Cpu386::ECX) & 0xFFFF) == 5);
    }
    {
        // CR0 keeps the bits there are. Write-through may not be off with the cache on.
        Rig r(true);
        r.run({0x66, 0xB8, 0xEE, 0xFF, 0xFF, 0x5F, 0x0F, 0x22, 0xC0, 0x0F, 0x20, 0xC3, 0xF4});
        CHECK(r.reg(Cpu386::EBX) == 0x4005003E);
        Rig s(true);
        s.run({0x66, 0xB8, 0, 0, 0, 0x20, 0x0F, 0x22, 0xC0, 0xF4});
        CHECK(s.exception() == 13);
    }
    for (bool native : {true, false}) {
        // 1 / 0 with that error unmasked, and then WAIT. With NE set it is exception 16.
        Rig r(true);
        r.bus.load(0x400, {0x7B, 0x03});
        r.cpu.s.cr0 |= native ? uint32_t(Cpu386::NE) : 0;
        r.run({0xD9, 0x2E, 0, 4, 0xD9, 0xE8, 0xD9, 0xEE, 0xDE, 0xF9, 0x9B, 0xF4});
        CHECK(r.exception() == (native ? 16 : -1) && r.cpu.handlesFpuErrors() == native && r.fpu.interrupt());
    }

    // Protected mode with everything mapped where it is, except that page 5 is read-only.
    auto protect = [](Rig &r, bool user, std::initializer_list<uint8_t> code) {
        for (uint32_t v = 0; v < 32; ++v) {
            r.bus.load(0x800 + v * 8, {uint8_t(v), 0x10, 0x08, 0, 0, 0x8E, 0, 0});
            r.bus.ram[0x1000 + v] = 0xF4;
        }
        r.bus.load(0x708, {0xFF, 0xFF, 0, 0, 0, 0x9A, 0xCF, 0, 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0});
        r.bus.load(0x604, {0, 0x70, 0, 0, 0x10, 0});  // ESP0 and SS0
        r.bus.load(0x2000, {0x07, 0x30, 0, 0});
        for (uint32_t page = 0; page < 16; ++page)
            r.bus.load(0x3000 + page * 4, {uint8_t(page == 5 ? 0x05 : 0x07), uint8_t(page << 4), 0, 0});
        Cpu386::State &s = r.cpu.s;
        s.gdt = {0x700, 0x17};
        s.idt = {0x800, 0xFF};
        s.task = {0x18, 0x8B, false, 0x600, 0x67};
        s.cr3 = 0x2000;
        s.cr0 |= Cpu386::PE | Cpu386::PG;
        const uint16_t rpl = user ? 3 : 0;
        for (int seg = Cpu386::ES; seg <= Cpu386::GS; ++seg)
            s.seg[seg] = {uint16_t(0x10 | rpl), uint8_t(user ? 0xF3 : 0x93), true, 0, 0xFFFFFFFF};
        s.seg[Cpu386::CS] = {uint16_t(0x08 | rpl), uint8_t(user ? 0xFB : 0x9B), true, 0, 0xFFFFFFFF};
        s.cpl = uint8_t(rpl);
        s.regs[Cpu386::ESP] = 0x8000;
        s.eip = 0x4000;
        r.bus.load(0x4000, code);
        r.cpu.flushTlb();
    };
    for (bool wp : {false, true}) {
        Rig r(true);
        r.cpu.s.cr0 |= wp ? uint32_t(Cpu386::WP) : 0;
        protect(r, false, {0xC6, 0x05, 0, 0x50, 0, 0, 0x77, 0xF4});  // MOV byte [5000],77
        r.go();
        CHECK(r.exception() == (wp ? 14 : -1) && r.bus.ram[0x5000] == (wp ? 0 : 0x77));
        CHECK(!wp || (r.cpu.s.cr2 == 0x5000 && r.bus.word(r.reg(Cpu386::ESP)) == 3));
    }
    for (int bits = 0; bits < 4; ++bits) {
        // User mode: MOV EAX,[6004], MOV EAX,[6001], and then CLI, which it may not.
        Rig r(true);
        protect(r, true, {0xA1, 4, 0x60, 0, 0, 0xA1, 1, 0x60, 0, 0, 0xFA});
        r.cpu.s.cr0 |= bits & 1 ? uint32_t(Cpu386::AM) : 0;
        r.cpu.s.eflags |= bits & 2 ? uint32_t(Cpu386::AC) : 0;
        r.go();
        CHECK(r.exception() == (bits == 3 ? 17 : 13) && r.bus.word(r.reg(Cpu386::ESP)) == 0);
        CHECK(r.bus.word(r.reg(Cpu386::ESP) + 4) == (bits == 3 ? 0x4005 : 0x400A));
    }
    // INSW and INSD from user mode, and then HLT, which it may not. A port must not be read
    // when the destination turns out to be bad: what it gave would be lost.
    struct Input { bool is486, align, wide; uint32_t to; int exception, reads; };
    for (const Input &in : {Input{false, false, false, 0x6001, 13, 2}, {true, false, false, 0x6001, 13, 2},
                            {true, true, false, 0x6000, 13, 2}, {true, true, true, 0x6004, 13, 4},
                            {true, true, false, 0x6001, 17, 0}, {true, true, true, 0x6002, 17, 0},
                            {false, false, false, 0x4FFF, 14, 0}, {true, false, true, 0x4FFD, 14, 0}}) {
        Rig r(in.is486);
        if (in.wide)
            protect(r, true, {0x6D, 0xF4});
        else
            protect(r, true, {0x66, 0x6D, 0xF4});
        r.cpu.s.cr0 |= in.align ? uint32_t(Cpu386::AM) : 0;
        r.cpu.s.eflags |= 0x3000 | (in.align ? uint32_t(Cpu386::AC) : 0);
        r.reg(Cpu386::EDI) = in.to;
        r.go();
        CHECK(r.exception() == in.exception && r.bus.portReads == in.reads);
        CHECK(r.reg(Cpu386::EDI) == in.to + uint32_t(in.reads));
    }
    for (bool invalidate : {true, false}) {
        // MOV AL,[6000]; page 6 becomes page 7; INVLPG [6123]; MOV AH,[6000].
        Rig r(true);
        protect(r, false, {0xA0, 0, 0x60, 0, 0, 0xC6, 0x05, 0x19, 0x30, 0, 0, 0x70,
                           0x0F, 0x01, 0x3D, 0x23, 0x61, 0, 0, 0x8A, 0x25, 0, 0x60, 0, 0, 0xF4});
        r.bus.ram[0x6000] = 0x66;
        r.bus.ram[0x7000] = 0x77;
        if (!invalidate)
            r.bus.load(0x400C, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90});
        r.go();
        CHECK((r.reg(Cpu386::EAX) & 0xFFFF) == (invalidate ? 0x7766u : 0x6666u));
    }
}

// The later keyboard's extra keys, and the mouse on the controller's second port.
void testPs2()
{
    fb::Kbc8042 kbc;
    kbc.setEnhancedKeyboard(true);
    kbc.setMouse(true);
    kbc.reset();
    bool fromMouse = false;
    auto next = [&] {
        for (int i = 0; i < 40000 && !(kbc.readStatus() & 1); ++i)
            kbc.tick(50);
        fromMouse = kbc.readStatus() & 0x20;
        return kbc.readStatus() & 1 ? int(kbc.readData()) : -1;
    };
    auto sends = [&](std::initializer_list<int> bytes, bool mouse = false) {
        for (int b : bytes)
            if (const int got = next(); got != b || fromMouse != mouse) {
                std::printf("got %02X from the %s\n", unsigned(got), fromMouse ? "mouse" : "keyboard");
                return false;
            }
        return true;
    };
    auto key = [&](int code) {
        kbc.keyEvent(uint16_t(code), true);
        kbc.keyEvent(uint16_t(code), false);
    };
    auto toMouse = [&](int v) {
        kbc.writeCommand(0xD4);
        kbc.writeData(uint8_t(v));
    };
    kbc.writeCommand(0xAA);
    CHECK(sends({0x55}));
    kbc.writeCommand(0x20);
    CHECK(sends({0x30}));  // both ports are off after the self-test
    kbc.writeCommand(0xA9);
    CHECK(sends({0x00}));
    kbc.writeCommand(0x60);
    kbc.writeData(0x47);  // both on, with interrupts and translation
    CHECK(sends({0xAA}));  // the keyboard's own power-on test

    key(0x148);
    CHECK(sends({0xE0, 0x48, 0xE0, 0xC8}));
    key(0x57);
    CHECK(sends({0x57, 0xD7}));
    key(0x145);
    CHECK(sends({0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5}));
    key(0x137);
    CHECK(sends({0xE0, 0x2A, 0xE0, 0x37, 0xE0, 0xB7, 0xE0, 0xAA}));
    key(0x146);
    CHECK(sends({0xE0, 0x46, 0xE0, 0xC6}));
    CHECK(next() == -1);
    // What does not fit any more is lost as a whole.
    for (int i = 0; i < 9; ++i)
        kbc.keyEvent(0x14B, true);
    CHECK(sends({0xE0, 0x4B, 0xE0, 0x4B, 0xE0, 0x4B, 0xE0, 0x4B, 0xE0, 0x4B, 0xE0, 0x4B, 0xE0, 0x4B, 0xE0, 0x4B, 0xFF}));
    CHECK(next() == -1);
    kbc.writeCommand(0x60);
    kbc.writeData(0x07);  // untranslated
    key(0x153);
    CHECK(sends({0xE0, 0x71, 0xE0, 0xF0, 0x71}));
    key(0x145);
    CHECK(sends({0xE1, 0x14, 0x77, 0xE1, 0xF0, 0x14, 0xF0, 0x77}));
    kbc.setEnhancedKeyboard(false);  // the AT's keyboard has only one of each
    key(0x148);
    key(0x57);
    CHECK(sends({0x75, 0xF0, 0x75}) && next() == -1);

    // The mouse. It is silent until it is told to report.
    kbc.moveMouse(5, 5, 0);
    CHECK(next() == -1);
    toMouse(0xFF);
    CHECK(sends({0xFA, 0xAA, 0x00}, true));
    toMouse(0xF2);
    CHECK(sends({0xFA, 0x00}, true));
    toMouse(0xE8);
    CHECK(sends({0xFA}, true));
    toMouse(3);
    CHECK(sends({0xFA}, true));
    toMouse(0xF3);
    CHECK(sends({0xFA}, true));
    toMouse(99);  // not a rate
    CHECK(sends({0xFE}, true));
    toMouse(0xF4);
    CHECK(sends({0xFA}, true));
    toMouse(0xE9);
    CHECK(sends({0xFA, 0x20, 0x03, 0x64}, true));
    kbc.moveMouse(10, -5, 1);  // right and up
    for (int i = 0; i < 1000 && !kbc.mouseIrq(); ++i)
        kbc.tick(50);
    CHECK(kbc.mouseIrq() && !kbc.irq());
    CHECK(sends({0x09, 0x0A, 0x05}, true) && !kbc.mouseIrq());
    kbc.moveMouse(-300, 1, 6);
    CHECK(sends({0x3E, 0x01, 0xFF, 0x1E, 0xD3, 0x00}, true));
    // A click that is over before the next report is due.
    kbc.moveMouse(0, 0, 1);
    kbc.moveMouse(0, 0, 0);
    CHECK(sends({0x09, 0, 0, 0x08, 0, 0}, true));
    CHECK(next() == -1);
    // On request only.
    toMouse(0xF0);
    CHECK(sends({0xFA}, true));
    kbc.moveMouse(1, 0, 0);
    CHECK(next() == -1);
    toMouse(0xEB);
    CHECK(sends({0xFA, 0x08, 0x01, 0x00}, true));
    // Held back while the port is off, and sent afterwards.
    toMouse(0xEA);
    CHECK(sends({0xFA}, true));
    kbc.writeCommand(0xA7);
    kbc.moveMouse(2, 0, 0);
    CHECK(next() == -1);
    kbc.writeCommand(0xA8);
    CHECK(sends({0x08, 0x02, 0x00}, true));
    // The keyboard still works next to it.
    kbc.moveMouse(1, 1, 0);
    key(0x1E);
    int keys = 0, moves = 0;
    while (next() != -1)
        ++(fromMouse ? moves : keys);
    CHECK(keys == 3 && moves == 3);
    // Without a mouse there is no sign of the port.
    fb::Kbc8042 plain;
    plain.reset();
    plain.writeCommand(0xA9);
    for (int i = 0; i < 10000; ++i)
        plain.tick(50);
    CHECK(!(plain.readStatus() & 1));
}

struct SoundRig {
    SoundRig()
    {
        dma.connect([this](uint32_t a) { return memory[a & 0xFFFF]; },
                    [this](uint32_t a, uint8_t v) { memory[a & 0xFFFF] = v; });
        dma.reset();
        card.reset();
    }
    void send(std::initializer_list<int> bytes)
    {
        for (int b : bytes)
            card.write(0xC, uint8_t(b));
    }
    void fm(int reg, int v)
    {
        card.write(8, uint8_t(reg));
        card.write(9, uint8_t(v));
    }
    void cms(int chip, int reg, int v)
    {
        card.write(chip * 2 + 1, uint8_t(reg));
        card.write(chip * 2, uint8_t(v));
    }
    int answer() { return card.read(0xE) & 0x80 ? card.read(0xA) : -1; }
    // Data from address 1000h, for channel 1.
    void prepare(const std::vector<uint8_t> &data, int mode = 0x49)
    {
        std::copy(data.begin(), data.end(), memory.begin() + 0x1000);
        const int last = int(data.size()) - 1;
        dma.write(0x0A, 5);
        dma.write(0x0B, uint8_t(mode));
        dma.write(0x0C, 0);
        for (int v : {0x00, 0x10})
            dma.write(2, uint8_t(v));
        for (int v : {last & 0xFF, last >> 8})
            dma.write(3, uint8_t(v));
        dma.write(0x0A, 1);
    }
    int clocksToIrq(int most)
    {
        int n = 0;
        for (; !card.irq() && n < most; ++n)
            card.tick(1);
        return n;
    }
    // How often the sound rises above and falls below its average in a second.
    int pitch()
    {
        card.take();
        for (int i = 0; i < 10; ++i)
            card.tick(fb::Machine::kClockHz / 10);
        int periods = 0;
        bool high = false;
        for (int16_t s : card.take()) {
            periods += !high && s > 200;
            high = s > 200 || (high && s > -200);
        }
        return periods;
    }
    std::vector<uint8_t> memory = std::vector<uint8_t>(0x10000);
    fb::Dma8237 dma;
    fb::SoundBlaster card{dma};
};

void testSoundBlaster()
{
    auto close = [](int got, double want) { return std::abs(got - want) <= std::max(2.0, want / 100); };
    {
        SoundRig r;
        CHECK(r.answer() == -1);
        r.card.write(6, 1);
        r.card.tick(100);
        r.card.write(6, 0);
        CHECK(r.answer() == -1);  // not that fast
        r.card.tick(600);
        CHECK(r.answer() == 0xAA && r.answer() == -1);
        r.send({0xE1});
        CHECK(r.card.read(0xC) & 0x80);
        r.card.tick(100);
        CHECK(!(r.card.read(0xC) & 0x80));
        CHECK(r.answer() == 1 && r.answer() == 5);
        r.send({0xF2});
        CHECK(r.card.irq());
        r.card.read(0xE);
        CHECK(!r.card.irq());
        r.send({0x20});
        CHECK(r.answer() == 0x80);

        // Ten bytes at 10 kHz, and nothing until the DMA controller is ready.
        r.send({0x40, 256 - 100, 0xD1, 0x14, 9, 0});
        CHECK(r.clocksToIrq(20000) == 20000);
        r.prepare(std::vector<uint8_t>(10, 0xFF));
        CHECK(close(r.clocksToIrq(20000), 10 * 477.3));
        CHECK(r.dma.read(8) & 0x02);
        r.card.read(0xE);
        // Paused in the middle.
        r.prepare(std::vector<uint8_t>(10, 0xFF));
        r.send({0x14, 9, 0});
        r.card.tick(2000);
        r.send({0xD0});
        CHECK(r.clocksToIrq(20000) == 20000);
        r.send({0xD4});
        CHECK(close(r.clocksToIrq(20000), 11 * 477.3 - 2000));
        r.card.read(0xE);
        r.send({0x80, 99, 0});  // a pause of 100 samples
        CHECK(close(r.clocksToIrq(100000), 101 * 477.3));
        r.card.read(0xE);
        // Recording gets silence.
        r.prepare(std::vector<uint8_t>(4, 0x11), 0x45);
        r.send({0x24, 3, 0});
        CHECK(r.clocksToIrq(20000) < 20000 && r.memory[0x1000] == 0x80 && r.memory[0x1003] == 0x80);
    }
    {
        // A square wave of 500 Hz, and the same with the speaker off.
        SoundRig r;
        std::vector<uint8_t> wave;
        for (int i = 0; i < 12000; ++i)
            wave.push_back(i / 10 % 2 ? 0xF0 : 0x10);
        r.prepare(wave);
        r.send({0x40, 256 - 100, 0x14, 0xDF, 0x2E});
        CHECK(r.pitch() == 0);
        r.prepare(wave);
        r.card.read(0xE);
        r.send({0xD1, 0x14, 0xDF, 0x2E});
        CHECK(close(r.pitch(), 500));
    }
    // Packed samples sound like the ones they stand for.
    struct { int command; std::vector<uint8_t> packed, samples; } const formats[] = {
        {0x75, {0x80, 0x7F, 0x50, 0x0D}, {0x80, 0x87, 0x78, 0x8E, 0x92, 0x94, 0x89}},
        {0x77, {0x80, 0x7F, 0xE0}, {0x80, 0x83, 0x7C, 0x72, 0x64, 0x68, 0x6A}},
        {0x17, {0x80, 0x5D, 0x00}, {0x80, 0x81, 0x84, 0x7E, 0x8A, 0x92, 0x96, 0x98, 0x99}},
    };
    for (const auto &f : formats) {
        SoundRig packed, plain;
        packed.prepare(f.packed);
        packed.send({0x40, 256 - 200, 0xD1, f.command, int(f.packed.size()) - 1, 0});
        plain.prepare(f.samples);
        plain.send({0x40, 256 - 200, 0xD1, 0x14, int(f.samples.size()) - 1, 0});
        CHECK(packed.clocksToIrq(50000) == plain.clocksToIrq(50000));
        CHECK(packed.card.take() == plain.card.take());
    }
    {
        // Without a reference byte, the size of the steps stays from one transfer to the next.
        // 2-bit samples end with steps that are larger than any of the 2.6-bit ones.
        SoundRig packed, plain;
        const std::pair<int, std::vector<uint8_t>> transfers[] = {{0x17, {0x80, 0x5D, 0xDD}}, {0x76, {0x40}}};
        const std::vector<uint8_t> samples[] = {{0x80, 0x81, 0x84, 0x7E, 0x8A, 0x72, 0xA2, 0x72, 0xA2}, {0xBB, 0xC0, 0xC4}};
        for (SoundRig *r : {&packed, &plain})
            r->send({0x40, 256 - 200, 0xD1});
        for (size_t i = 0; i < 2; ++i) {
            const auto &[command, data] = transfers[i];
            packed.prepare(data);
            packed.send({command, int(data.size()) - 1, 0});
            plain.prepare(samples[i]);
            plain.send({0x14, int(samples[i].size()) - 1, 0});
            CHECK(packed.clocksToIrq(50000) == plain.clocksToIrq(50000));
            CHECK(packed.card.take() == plain.card.take());
            packed.card.read(0xE);
            plain.card.read(0xE);
        }
    }
    {
        // How programs find an AdLib: its first timer, started at its shortest time.
        SoundRig r;
        r.fm(4, 0x60);
        r.fm(4, 0x80);
        CHECK((r.card.readFm(0) & 0xE0) == 0);
        r.fm(2, 0xFF);
        r.fm(4, 0x21);
        r.card.tick(480);
        CHECK((r.card.readFm(0) & 0xE0) == 0xC0);
        r.fm(4, 0x60);
        r.fm(4, 0x80);
        CHECK((r.card.readFm(0) & 0xE0) == 0);
        r.fm(3, 0xFE);
        r.fm(4, 0x02);
        r.card.tick(96 * 30);
        CHECK((r.card.readFm(0) & 0xE0) == 0);
        r.card.tick(96 * 3);
        CHECK((r.card.readFm(0) & 0xE0) == 0xA0);
    }
    {
        // A sine wave: frequency number 580 in block 4 is 440 Hz.
        SoundRig r;
        CHECK(r.pitch() == 0);
        r.fm(0x40, 0x3F);
        for (auto [reg, v] : {std::pair{0x23, 0x21}, {0x43, 0x00}, {0x63, 0xF0}, {0x83, 0x0F}, {0xA0, 580 & 0xFF}})
            r.fm(reg, v);
        CHECK(r.pitch() == 0);
        r.fm(0xB0, 0x20 | 4 << 2 | 580 >> 8);
        CHECK(close(r.pitch(), 440));
        r.fm(0x23, 0x22);  // the second harmonic
        CHECK(close(r.pitch(), 880));
        r.fm(0xB0, 4 << 2 | 580 >> 8);
        r.pitch();
        CHECK(r.pitch() == 0);
        // The bass drum is made from the last channel but two, without its key.
        for (auto [reg, v] : {std::pair{0x50, 0x3F}, {0x33, 0x21}, {0x53, 0x00}, {0x73, 0xF0}, {0x93, 0x0F}, {0xA6, 580 & 0xFF},
                              {0xB6, 2 << 2 | 580 >> 8}, {0xBD, 0x30}})
            r.fm(reg, v);
        CHECK(close(r.pitch(), 110));
        r.fm(0xBD, 0x20);
        r.pitch();
        CHECK(r.pitch() == 0);
    }
    for (int chip = 0; chip < 2; ++chip) {
        // The Game Blaster: 7.159 MHz / 512 x 16 / 256.
        SoundRig r;
        for (auto [reg, v] : {std::pair{0x02, 0xFF}, {0x0A, 0xFF}, {0x11, 0x04}, {0x14, 0x04}})
            r.cms(chip, reg, v);
        CHECK(r.pitch() == 0);
        r.cms(chip, 0x1C, 0x01);
        CHECK(close(r.pitch(), 873.9));
        r.cms(chip, 0x18, 0x80);  // an envelope that keeps it silent
        CHECK(r.pitch() == 0);
        r.cms(chip, 0x18, 0x82);  // and one at the top
        CHECK(close(r.pitch(), 873.9));
        r.cms(chip, 0x14, 0x00);
        r.cms(chip, 0x15, 0x04);  // noise
        CHECK(r.pitch() > 1000);
    }

    // The same sound however it is asked for.
    SoundRig a, b;
    std::mt19937 random(5);
    std::vector<uint8_t> data(3000);
    for (uint8_t &v : data)
        v = uint8_t(random());
    for (SoundRig *r : {&a, &b}) {
        r->prepare(data);
        for (int reg = 0x20; reg < 0xF6; ++reg)
            r->fm(reg, reg * 37 & 0xFF);
        r->fm(0xBD, 0xFF);
        for (int reg = 0; reg < 0x1A; ++reg)
            r->cms(reg & 1, reg, reg * 91 & 0xFF);
        r->cms(0, 0x1C, 1);
        r->cms(1, 0x1C, 1);
        r->send({0x40, 170, 0xD1, 0x75, 2999 & 0xFF, 2999 >> 8});
    }
    tickBoth(a.card, b.card, 3'000'000, 13);
    CHECK(a.card.irq());
    const std::vector<int16_t> samples = a.card.take();
    CHECK(samples.size() > 30000 && samples == b.card.take());
}

// Into 32-bit protected mode with paging, a page fault, and back to the culprit.
void testPaging()
{
    using fb::Cpu386;
    RamBus bus;
    Cpu386 cpu(bus);
    for (int seg = Cpu386::ES; seg <= Cpu386::GS; ++seg)
        cpu.loadRealSegment(seg, 0);
    cpu.s.eip = 0x100;
    cpu.s.eflags = Cpu386::AlwaysSet;
    bus.load(0x480, {0x17, 0x00, 0x00, 0x05, 0, 0, 0x7F, 0x00, 0x00, 0x06, 0, 0});  // GDT and IDT registers
    bus.load(0x508, {0xFF, 0xFF, 0, 0, 0, 0x9A, 0xCF, 0, 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0});  // flat code and data
    bus.load(0x600 + 14 * 8, {0x00, 0x03, 0x08, 0, 0, 0x8E, 0, 0});
    bus.load(0x1000, {0x03, 0x20, 0, 0, 0x03, 0x30, 0, 0});
    for (uint32_t page = 0; page < 16; ++page)
        bus.load(0x2000 + page * 4, {0x03, uint8_t(page << 4), 0, 0});
    bus.load(0x3000 + 5 * 4, {0x03, 0x50, 0, 0});
    bus.load(0x5004, {0xBE, 0xBA, 0xFE, 0xCA});
    bus.load(0x100, {0x0F, 0x01, 0x16, 0x80, 0x04, 0x0F, 0x01, 0x1E, 0x86, 0x04,  // LGDT, LIDT
                     0x66, 0xB8, 0x00, 0x10, 0, 0, 0x0F, 0x22, 0xD8,              // MOV CR3, 1000
                     0x0F, 0x20, 0xC0, 0x66, 0x0D, 0x01, 0, 0, 0x80, 0x0F, 0x22, 0xC0,  // CR0 |= PG | PE
                     0x66, 0xEA, 0x00, 0x02, 0, 0, 0x08, 0});                     // JMP 08:00000200
    bus.load(0x200, {0x66, 0xB8, 0x10, 0, 0x8E, 0xD8, 0x8E, 0xD0, 0xBC, 0x00, 0x80, 0, 0,  // DS, SS, ESP
                     0xB8, 0x78, 0x56, 0x34, 0x12, 0xA3, 0x08, 0x50, 0x40, 0,     // MOV [405008], 12345678
                     0x8B, 0x1D, 0x04, 0x70, 0x40, 0, 0xF4});                     // MOV EBX, [407004]; HLT
    bus.load(0x300, {0x0F, 0x20, 0xD2, 0x59, 0xC7, 0x05, 0x1C, 0x30, 0, 0,        // MOV EDX, CR2; POP ECX
                     0x03, 0x50, 0, 0, 0xCF});                                    // map the page; IRETD
    for (int i = 0; i < 40 && !cpu.halted(); ++i)
        cpu.step();
    CHECK(cpu.halted() && cpu.s.regs[Cpu386::EBX] == 0xCAFEBABE);
    CHECK(cpu.s.regs[Cpu386::EDX] == 0x407004 && cpu.s.regs[Cpu386::ECX] == 0);  // a read, page absent
    CHECK(bus.word(0x5008) == 0x5678 && bus.word(0x500A) == 0x1234);
    CHECK(bus.word(0x3014) == 0x5063 && bus.word(0x301C) == 0x5023);  // accessed, and one of them written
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
    rtc.write(0x02);  // no more of them, and not this one either
    CHECK(!rtc.irq());
    rtc.write(0x42);  // but it has not been forgotten
    CHECK(rtc.irq() && reg(0x0C) == 0xC0 && !rtc.irq());

    // Nothing stops a program from setting month 0. It has 31 days.
    auto midnight = [&](uint8_t day) {
        for (const auto &[index, v] : {std::pair<uint8_t, uint8_t>{0, 0x59}, {2, 0x59}, {4, 0x23}, {7, day}, {8, 0}}) {
            rtc.select(index);
            rtc.write(v);
        }
        for (int i = 0; i < 4772727; i += 100)
            rtc.tick(100);
    };
    midnight(0x30);
    CHECK(reg(7) == 0x31 && reg(8) == 0);
    midnight(0x31);
    CHECK(reg(7) == 1 && reg(8) == 1);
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
    // The 101-key keyboard has an identity and tells its scan code set.
    kbc.writeData(0xF2);
    CHECK(next() == 0xFA && next() == -1);
    kbc.setEnhancedKeyboard(true);
    kbc.writeData(0xF2);
    CHECK(next() == 0xFA && next() == 0xAB && next() == 0x83);
    kbc.writeData(0xF0);
    CHECK(next() == 0xFA);
    kbc.writeData(0x00);
    CHECK(next() == 0xFA && next() == 0x02);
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

    // A click that is over before the line is free, while the pointer moves.
    m->move(5, 0, 0);
    uart.tick(50);
    m->move(1, 0, 1);
    m->move(2, 0, 1);
    m->move(0, 0, 0);
    CHECK(next() == 0x40 && next() == 5 && next() == 0);
    CHECK(next() == 0x60 && next() == 3 && next() == 0);
    CHECK(next() == 0x40 && next() == 0 && next() == 0);
    CHECK(next() == -1);
    // However many there are, the last state arrives.
    for (int i = 0; i < 1000; ++i)
        m->move(0, 0, i & 1);
    int buttons = -1, bytes = 0;
    for (int b; (b = next()) != -1; ++bytes)
        buttons = b & 0x40 ? b : buttons;
    CHECK(buttons == 0x60 && bytes < 100);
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

    // A transfer stands still while the other drive is selected, there or not.
    auto wait = [&ata] {  // the status of a drive that is not there would not tell
        for (int i = 0; i < 100; ++i)
            ata.tick(500);
    };
    auto interrupted = [&](uint8_t other, int status) {
        CHECK(command(0x30, 0xE0, 2, 0, 0, 0) & 0x08);
        for (int i = 0; i < 512; ++i) {
            if (i == 100) {
                ata.write(6, other);
                CHECK(ata.alternateStatus() == status);
                for (int n = 0; n < 512; ++n)
                    ata.writeData(0xBAD);
                wait();
                ata.write(6, 0xE0);
            }
            ata.writeData(uint16_t(i));
            settle();
        }
        CHECK(!(settle() & 0x09));
        CHECK(command(0x20, 0xE0, 2, 0, 0, 0) & 0x08);
        ata.write(6, other);
        bool silent = true, whole = true;
        for (int n = 0; n < 512; ++n)
            silent &= ata.readData() == 0xFFFF;
        wait();
        ata.write(6, 0xE0);
        for (int i = 0; i < 512; ++i, settle())
            whole &= ata.readData() == uint16_t(i);
        CHECK(silent && whole);
    };
    interrupted(0xF0, 0);
    const auto second = toPath(dir.filePath("ata2.img"));
    CHECK(fb::DiskImage::create(second, {100, 16, 63}, error));
    ata.attach(1, fb::DiskImage::openHardDisk(second, {}, error));
    interrupted(0xF0, 0x50);
    CHECK(command(0x20, 0xF0, 1, 0, 0, 0) & 0x08);
    CHECK(ata.readData() == 0);  // nothing went to the wrong disk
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

void testVga()
{
    fb::Vga vga;
    auto set = [&vga](uint16_t port, uint8_t index, uint8_t v) { vga.ioWrite(port, index); vga.ioWrite(port + 1, v); };
    auto get = [&vga](uint16_t port, uint8_t index) { vga.ioWrite(port, index); return int(vga.ioRead(port + 1)); };
    // BIOS mode 13h: 320x200 in 256 colours, each line twice.
    static const uint8_t sequencer[] = {0x03, 0x01, 0x0F, 0x00, 0x0E};
    static const uint8_t crtc[] = {0x5F, 0x4F, 0x50, 0x82, 0x54, 0x80, 0xBF, 0x1F, 0x00, 0x41, 0x00, 0x00, 0x00,
                                   0x00, 0x00, 0x00, 0x9C, 0x8E, 0x8F, 0x28, 0x40, 0x96, 0xB9, 0xA3, 0xFF};
    static const uint8_t graphics[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x05, 0x0F, 0xFF};
    vga.ioWrite(0x3C2, 0x63);
    for (uint8_t i = 0; i < sizeof sequencer; ++i)
        set(0x3C4, i, sequencer[i]);
    for (uint8_t i = 0; i < sizeof crtc; ++i)
        set(0x3D4, i, crtc[i]);
    for (uint8_t i = 0; i < sizeof graphics; ++i)
        set(0x3CE, i, graphics[i]);
    vga.ioRead(0x3DA);
    for (uint8_t i = 0; i < 0x14; ++i) {
        vga.ioWrite(0x3C0, i);
        vga.ioWrite(0x3C0, i < 0x10 ? i : i == 0x10 ? 0x41 : i == 0x12 ? 0x0F : 0);
    }
    vga.ioWrite(0x3C0, 0x20);
    CHECK(get(0x3C4, 4) == 0x0E && get(0x3D4, 0x13) == 0x28 && vga.ioRead(0x3CC) == 0x63);  // unlike an EGA's
    set(0x3D4, 0, 0x33);
    CHECK(get(0x3D4, 0) == 0x5F);  // locked

    // The DAC counts through red, green and blue, then to the next entry.
    vga.ioWrite(0x3C8, 0xC8);
    for (uint8_t v : {0x3F, 0x20, 0x01, 0x00, 0x3F, 0x00})
        vga.ioWrite(0x3C9, v);
    vga.ioWrite(0x3C7, 0xC8);
    for (int v : {0x3F, 0x20, 0x01, 0x00, 0x3F})
        CHECK(vga.ioRead(0x3C9) == v);

    vga.memWrite(0xA0000, 0xC8);  // top left, and the pixel right of it
    vga.memWrite(0xA0001, 0xC9);
    vga.memWrite(0xA0000 + 199 * 320 + 319, 0xC9);
    CHECK(vga.memRead(0xA0001) == 0xC9);
    vga.tick(4772727 / 10);
    const unsigned before = vga.frameCount();
    for (int i = 0; i < 4772727; i += 100)
        vga.tick(100);
    CHECK(vga.frameCount() - before == 70);
    const fb::Frame &frame = vga.frame();
    CHECK(frame.width == 320 && frame.height == 400 && frame.pixels.empty() && frame.rgb.size() == 320 * 400);
    if (frame.rgb.size() == 320 * 400) {
        CHECK(frame.rgb[0] == 0xFF8204 && frame.rgb[1] == 0x00FF00 && frame.rgb[2] == 0);
        CHECK(frame.rgb[320] == 0xFF8204 && frame.rgb[640] == 0 && frame.rgb.back() == 0x00FF00);
    }

    // A picture that has not changed for long is not drawn again; a changed one is.
    vga.memWrite(0xA0001, 0xC8);
    vga.tick(4772727 / 20);
    CHECK(vga.frame().rgb.size() == 320 * 400 && vga.frame().rgb[1] == 0xFF8204);
    vga.ioWrite(0x3C8, 0xC9);
    for (uint8_t v : {0x00, 0x00, 0x3F})
        vga.ioWrite(0x3C9, v);
    vga.tick(4772727 / 20);
    CHECK(vga.frame().rgb.size() == 320 * 400 && vga.frame().rgb.back() == 0x0000FF);

    // "Mode X": without chain 4 every address holds a pixel in each plane.
    set(0x3C4, 4, 0x06);
    set(0x3C4, 2, 0x04);
    vga.memWrite(0xA0000, 0x55);
    set(0x3CE, 4, 2);
    CHECK(vga.memRead(0xA0000) == 0x55);
    set(0x3CE, 4, 0);
    CHECK(vga.memRead(0xA0000) == 0xC8);
    // Write mode 3: the data masks the set/reset colour.
    set(0x3C4, 2, 0x0F);
    set(0x3CE, 5, 0x43);
    set(0x3CE, 0, 0x01);
    vga.memRead(0xA0000);
    vga.memWrite(0xA0000, 0x0F);
    CHECK(vga.memRead(0xA0000) == 0xCF);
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

    // A new image takes the place of an old one, which stays if that fails.
    auto start = [&] {
        auto image = fb::DiskImage::openFloppy(floppy, true, error);
        return image && image->read(39, 1, 9, in.data()) ? int(in[0]) : -1;
    };
    CHECK(!fb::DiskImage::replace(floppy, {2'000'000'000, 255, 63}, error) && !error.empty());
    CHECK(start() == 0xE5);
    CHECK(fb::DiskImage::replace(floppy, {40, 2, 9}, error));
    CHECK(start() == 0);
#ifdef Q_OS_WIN  // other systems let go of the name of an open file
    {
        const auto open = fb::DiskImage::openFloppy(floppy, false, error);
        CHECK(open && !fb::DiskImage::replace(floppy, {80, 2, 9}, error));
    }
    CHECK(std::filesystem::file_size(floppy) == 368640);
#endif
    CHECK(fb::DiskImage::replace(toPath(dir.filePath("fresh.img")), {80, 2, 9}, error));
    CHECK(dir.entryList({"*.new*"}).isEmpty());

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

    c = {};
    c.machine = fb::MachineType::Generic386;
    c.bios = fb::defaultBios(c.machine);
    c.video = fb::VideoType::Vga;
    c.ramKb = 65536;
    c.floppyDrives = 0;
    CHECK(c.bios == fb::BiosVersion::SeaBios && fb::validate(c).empty() && c.clockMhz() == 33);
    c.cpuMhz = 40;
    CHECK(!hasFatal(c));
    c.cpuMhz = 12;
    CHECK(hasFatal(c));
    c.cpuMhz = 0;
    c.ramKb = 640;
    CHECK(hasFatal(c));  // SeaBIOS needs some extended memory
    c.ramKb = 1024;
    c.video = fb::VideoType::Cga;
    CHECK(hasFatal(c));  // and an adapter with a ROM
    c.bios = fb::BiosVersion::Atlas286;
    CHECK(!hasFatal(c));
    c.machine = fb::MachineType::Generic286;
    c.bios = fb::BiosVersion::SeaBios;
    c.video = fb::VideoType::Vga;
    CHECK(hasFatal(c));  // 32-bit code
    c.machine = fb::MachineType::Generic386;
    c.bios = fb::BiosVersion::At1985Nov;
    c.floppyDrives = 1;
    CHECK(hasFatal(c) && fb::validate(c).size() == 1);  // only for another machine; it has no speeds to suggest

    c = {};
    c.machine = fb::MachineType::Generic486;
    c.bios = fb::defaultBios(c.machine);
    c.video = fb::VideoType::Vga;
    c.ramKb = 65536;
    c.ps2Mouse = true;
    c.soundBlaster.fitted = true;
    CHECK(c.bios == fb::BiosVersion::SeaBios && fb::validate(c).empty() && c.clockMhz() == 66 && c.hasPs2Mouse());
    c.cpuMhz = 100;
    CHECK(!hasFatal(c));
    c.cpuMhz = 40;
    CHECK(hasFatal(c));
    c.cpuMhz = 0;
    c.serial[0].type = fb::SerialType::Mouse;
    CHECK(hasFatal(c));  // two mice
    c.ps2Mouse = false;
    CHECK(!hasFatal(c));
    c.soundBlaster = {true, 0x230, 5};
    CHECK(fb::validate(c).empty());
    c.soundBlaster.irq = 2;
    CHECK(!hasFatal(c) && fb::validate(c).size() == 1);  // a note about the VGA
    c.soundBlaster.irq = 4;
    CHECK(hasFatal(c));
    c.soundBlaster = {true, 0x300, 5};
    CHECK(hasFatal(c));
    c.soundBlaster.fitted = false;
    CHECK(!hasFatal(c));
    c.bios = fb::BiosVersion::Atlas286;
    CHECK(hasFatal(c));
    c = {};
    c.machine = fb::MachineType::Generic486;
    c.bios = fb::defaultBios(c.machine);
    c.video = fb::VideoType::Vga;
    c.ramKb = 4096;
    c.ps2Mouse = c.soundBlaster.fitted = c.network.fitted = true;
    CHECK(fb::validate(c).empty());
    for (int irq : {2, 7, 12}) {  // the VGA, the Sound Blaster and the mouse have them
        c.network.irq = irq;
        CHECK(!hasFatal(c) && fb::validate(c).size() == 1);
    }
    c.network.irq = 6;
    CHECK(hasFatal(c));
    c.network = {true, 0x310, 10};
    CHECK(hasFatal(c));
    c.network = {true, 0x360, 15};
    CHECK(fb::validate(c).empty());
    c.cdrom.fitted = true;
    CHECK(hasFatal(c));  // both have port 376h
    c.network.port = 0x300;
    CHECK(!hasFatal(c) && fb::validate(c).size() == 1);  // and the interrupt
    c.network.irq = 10;
    CHECK(fb::validate(c).empty() && c.hasCdrom());
    c = {};
    c.network = {true, 0x320, 4};
    CHECK(fb::validate(c).empty());
    c.serial[0].type = fb::SerialType::Open;
    CHECK(!hasFatal(c) && fb::validate(c).size() == 1);
    c.hardDisks[0].image = "a.img";  // whose adapter has the same ports
    CHECK(hasFatal(c));
    c.network = {true, 0x300, 10};  // not in an 8-bit slot
    CHECK(hasFatal(c));

    c = {};
    c.ps2Mouse = true;  // an XT has nowhere to connect it
    c.soundBlaster.fitted = true;
    c.cdrom.fitted = true;  // nor this
    CHECK(!hasFatal(c) && !c.hasPs2Mouse() && !c.hasCdrom());

    c = {};
    c.machine = fb::MachineType::Generic386;
    c.bios = fb::BiosVersion::Compaq1988May;
    c.floppies[0].type = fb::FloppyType::M1_44;
    c.ramKb = 8192;
    CHECK(fb::validate(c).empty() && c.clockMhz() == 16 && c.hasCompaqBoard());
    c.bios = fb::BiosVersion::Compaq1986Sep;
    CHECK(!hasFatal(c) && fb::validate(c).size() == 1);  // a note about the drive
    c.ramKb = 16384;
    CHECK(hasFatal(c));
    c.ramKb = 1024;
    c.customBios = "other.bin";
    CHECK(!c.hasCompaqBoard());
    c.customBios.clear();
    c.machine = fb::MachineType::Generic286;
    CHECK(hasFatal(c));
}

// The heads step twice as fast at 500 kbit/s as at 250.
void testFloppySeek()
{
    auto seekMs = [](bool highDensity, int rate) {
        fb::Dma8237 dma;
        fb::Fdc765 fdc(dma);
        fdc.setHighDensity(highDensity);
        fdc.setDriveType(0, fb::FloppyType::M1_44);
        fdc.reset();
        fdc.write(2, 0x1C);
        fdc.write(7, uint8_t(rate));
        for (int i = 0; i < 4; ++i) {  // the interrupts of the reset
            fdc.write(5, 0x08);
            fdc.read(5);
            fdc.read(5);
        }
        for (int v : {0x03, 0xDF, 0x02, 0x0F, 0x00, 0x14})  // step rate Dh, seek to cylinder 20
            fdc.write(5, uint8_t(v));
        CHECK(!fdc.irq());
        int ms = 0;
        for (; !fdc.irq() && ms < 1000; ++ms)
            fdc.tick(fb::Fdc765::kClockHz / 1000);
        return ms;
    };
    CHECK(seekMs(true, 0) == 61);
    CHECK(seekMs(true, 1) == 101);
    CHECK(seekMs(true, 2) == 121);
    CHECK(seekMs(false, 0) == 121);  // the PC's adapter has one rate only
}

// The memory controller of the Deskpro 386, driven like Compaq's BIOS does it.
void testCompaqBoard()
{
    static const uint8_t program[] = {
        0xFA,                                            // cli
        0x66, 0x2E, 0x0F, 0x01, 0x16, 0x80, 0x00,        // lgdt cs:[80h]
        0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0,  // protected mode
        0xEB, 0x00,
        0xB8, 0x08, 0x00, 0x8E, 0xD8, 0x8E, 0xC0,        // ds = es = all 4 GB
        0x66, 0xBE, 0x00, 0x00, 0x0F, 0x00,              // copy the ROM from F0000h
        0x66, 0xBF, 0x00, 0x00, 0xFF, 0x00,              // to FF0000h
        0x66, 0xB9, 0x00, 0x40, 0x00, 0x00,
        0xFC, 0x67, 0xF3, 0x66, 0xA5,
        0x67, 0xC6, 0x05, 0x34, 0x12, 0xFF, 0x00, 0x5A,  // mov byte [FF1234h], 5Ah
        0x67, 0xC6, 0x05, 0x00, 0x00, 0xC0, 0x80, 0xFC,  // the copy replaces the ROM, write-protected
        0x67, 0xC6, 0x05, 0x34, 0x12, 0x0F, 0x00, 0x77,  // mov byte [F1234h], 77h: no effect
        0xB0, 0xD1, 0xE6, 0x64, 0xB0, 0xDD, 0xE6, 0x60,  // close the A20 gate
        0x90, 0x67, 0xA0, 0x34, 0x12, 0xFF, 0x00,        // mov al, [FF1234h]
        0x67, 0xA2, 0x00, 0x05, 0x00, 0x00,              // mov [500h], al
        0x67, 0xC6, 0x05, 0x00, 0x05, 0x10, 0x00, 0x33,  // mov byte [100500h], 33h: wraps to 500h
        0x67, 0xA2, 0x01, 0x05, 0x00, 0x00,              // mov [501h], al
        0xF4, 0xEB, 0xFD,
    };
    static_assert(sizeof program <= 0x80);
    static const uint8_t table[] = {0x0F, 0, 0x90, 0, 0x0F, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                    0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0};
    static const uint8_t start[] = {0xEA, 0x00, 0x00, 0x00, 0xF0};
    for (bool recompiler : {false, true}) {
        fb::MachineConfig c;
        c.machine = fb::MachineType::Generic386;
        c.bios = fb::BiosVersion::Compaq1988May;
        c.recompiler = recompiler;
        c.ramKb = 2048;
        fb::SystemRoms roms;
        roms.system.assign(0x20000, 0xFF);
        roms.present.assign(16, true);
        std::copy(std::begin(program), std::end(program), roms.segmentF());
        std::copy(std::begin(table), std::end(table), roms.segmentF() + 0x80);
        std::copy(std::begin(start), std::end(start), roms.segmentF() + 0xFFF0);
        fb::Machine m(c, std::move(roms));
        CHECK(m.peek(0xF1234) == 0xFF && m.peek(0x80C00001) == 0xFA);  // two boards of 1 MB
        m.run(fb::Machine::kClockHz / 10);
        CHECK(m.peek(0xF1234) == 0x5A && m.peek(0xFF1234) == 0x5A && m.peek(0xF0000) == 0xFA);
        CHECK(m.peek(0x500) == 0x33 && m.peek(0x501) == 0x5A);
        CHECK(m.peek(0x100500) == 0 && m.peek(0x1FFFFF) == 0 && m.peek(0x200000) == 0xFF);
    }
}

// SeaBIOS expects the memory refresh to be going already. DOS's KEYB waits for it in port 61h.
void testRefresh()
{
    static const uint8_t program[] = {
        0xFA, 0x31, 0xC0, 0x8E, 0xD8,              // cli; ds = 0
        0xB9, 0xE8, 0x03,                          // mov cx, 1000
        0xE4, 0x61, 0x24, 0x10, 0x38, 0xE0,        // wait until bit 4 of port 61h changes
        0x74, 0xF8, 0x88, 0xC4, 0xE2, 0xF4,
        0xC6, 0x06, 0x00, 0x05, 0x5A, 0xF4,        // mov byte [500h], 5Ah; hlt
    };
    static const uint8_t start[] = {0xEA, 0x00, 0x00, 0x00, 0xF0};
    for (const fb::MachineType machine : {fb::MachineType::Generic386, fb::MachineType::Generic486}) {
        fb::MachineConfig c;
        c.machine = machine;
        c.bios = fb::BiosVersion::SeaBios;
        c.ramKb = 1024;
        fb::SystemRoms roms;
        roms.system.assign(0x20000, 0xFF);
        roms.present.assign(16, true);
        std::copy(std::begin(program), std::end(program), roms.segmentF());
        std::copy(std::begin(start), std::end(start), roms.segmentF() + 0xFFF0);
        fb::Machine m(c, std::move(roms));
        m.run(fb::Machine::kClockHz / 1000 * 14);
        CHECK(m.peek(0x500) == 0);  // once in 15.1 us
        m.run(fb::Machine::kClockHz / 1000 * 3);
        CHECK(m.peek(0x500) == 0x5A);
    }
}

// What makes the settings dialog offer to restart a running machine.
void testSameHardware()
{
    fb::MachineConfig a;
    a.machine = fb::MachineType::Generic386;
    a.hardDisks[0] = {"a.img", 306, 4, 17};
    auto same = [&a](auto change) {
        fb::MachineConfig b = a;
        change(b);
        return fb::sameHardware(a, b);
    };
    using Config = fb::MachineConfig;
    CHECK(same([](Config &) {}));
    CHECK(same([](Config &c) { c.floppies[0].image = "b.img"; }));
    CHECK(!same([](Config &c) { c.machine = fb::MachineType::Generic286; }));
    CHECK(!same([](Config &c) { c.cpuMhz = 40; }));
    CHECK(!same([](Config &c) { c.fpu = true; }));
    CHECK(!same([](Config &c) { c.recompiler = true; }));
    CHECK(!same([](Config &c) { c.ramKb = 4096; }));
    CHECK(!same([](Config &c) { c.video = fb::VideoType::Vga; }));
    CHECK(!same([](Config &c) { c.floppies[1].type = fb::FloppyType::M1_44; }));
    CHECK(!same([](Config &c) { c.hardDisks[0].heads = 5; }));
    CHECK(!same([](Config &c) { c.serial[1].type = fb::SerialType::Mouse; }));
    CHECK(!same([](Config &c) { c.machine = fb::MachineType::Generic486; }));
    CHECK(!same([](Config &c) { c.ps2Mouse = true; }));
    CHECK(!same([](Config &c) { c.soundBlaster.fitted = true; }));
    CHECK(same([](Config &c) { c.soundBlaster.irq = 5; }));  // of a card that is not there
    CHECK(!same([](Config &c) { c.network.fitted = true; }));
    CHECK(!same([](Config &c) { c.cdrom.fitted = true; }));
    CHECK(same([](Config &c) { c.cdrom.image = "a.iso"; }));
    CHECK(same([](Config &c) { c.network.port = 0x340; }));
    a.machine = fb::MachineType::Xt5160;  // has nothing to recompile
    CHECK(same([](Config &c) { c.recompiler = true; }));
    CHECK(same([](Config &c) { c.cdrom.fitted = true; }));
    CHECK(same([](Config &c) { c.ps2Mouse = true; }));
}

void testPacing()
{
    constexpr int64_t kClockHz = fb::Machine::kClockHz;
    constexpr qint64 kSecond = 1'000'000'000;
    CHECK(EmulatorThread::clocksOwed(0, kSecond / 100, 100) == kClockHz / 100);
    CHECK(EmulatorThread::clocksOwed(500, kSecond / 100, 200) == 500 + kClockHz / 100 * 2);
    CHECK(EmulatorThread::clocksOwed(-500, 0, 100) == -500);
    // After a pause it catches up on a tenth of a second at most. The computer can
    // have been asleep for any time.
    for (qint64 minutes : {1, 30, 33, 45, 60, 100, 480, 60 * 24 * 30}) {
        CHECK(EmulatorThread::clocksOwed(0, minutes * 60 * kSecond, 100) == kClockHz / 10);
        CHECK(EmulatorThread::clocksOwed(0, minutes * 60 * kSecond, 1000) == kClockHz / 10 * 10);
    }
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
    CHECK(b.machine.ramKb == 384 && !b.machine.fpu && b.machine.video == fb::VideoType::Mda);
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
    at.machine.fpu = true;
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
    CHECK(b.machine.cpuMhz == 6 && b.machine.fpu && b.machine.ramKb == 2048 && b.machine.video == fb::VideoType::Ega);
    CHECK(fromPath(b.machine.customVideoBios) == dir.filePath("ega.bin"));
    CHECK(b.machine.floppies[0].type == fb::FloppyType::M1_44 && b.machine.floppies[1].type == fb::FloppyType::M1_2);
    CHECK(b.machine.hardDisks[0].sectors == 63);
    CHECK(b.machine.serial[0].type == fb::SerialType::Mouse && b.machine.serial[1].type == fb::SerialType::File);
    CHECK(fromPath(b.machine.serial[1].file) == dir.filePath("com2.txt"));
    CHECK(loadConfig(file, b, error));

    EmulatorConfig clone;
    clone.machine.machine = fb::MachineType::Generic386;
    clone.machine.bios = fb::BiosVersion::SeaBios;
    clone.machine.cpuMhz = 40;
    clone.machine.recompiler = true;
    clone.machine.ramKb = 16384;
    clone.machine.video = fb::VideoType::Vga;
    const QString cloneFile = dir.filePath("386.fluxbox");
    CHECK(saveConfig(cloneFile, clone, error) && loadConfig(cloneFile, b, error));
    CHECK(b.machine.machine == fb::MachineType::Generic386 && b.machine.bios == fb::BiosVersion::SeaBios);
    CHECK(b.machine.recompiler);
    CHECK(b.machine.cpuMhz == 40 && b.machine.ramKb == 16384 && b.machine.video == fb::VideoType::Vga);
    CHECK(!b.machine.ps2Mouse && !b.machine.soundBlaster.fitted && !b.machine.network.fitted && !b.machine.cdrom.fitted);
    clone.machine.machine = fb::MachineType::Generic486;
    clone.machine.cpuMhz = 100;
    clone.machine.ps2Mouse = true;
    clone.machine.soundBlaster = {true, 0x240, 5};
    clone.machine.network = {true, 0x340, 11, false};
    clone.machine.cdrom.fitted = true;
    CHECK(saveConfig(cloneFile, clone, error) && loadConfig(cloneFile, b, error));
    CHECK(b.machine.machine == fb::MachineType::Generic486 && b.machine.cpuMhz == 100 && b.machine.ps2Mouse);
    CHECK(b.machine.soundBlaster.fitted && b.machine.soundBlaster.port == 0x240 && b.machine.soundBlaster.irq == 5);
    CHECK(b.machine.network.fitted && b.machine.network.port == 0x340 && b.machine.network.irq == 11
          && !b.machine.network.connected);
    CHECK(b.machine.cdrom.fitted && b.machine.cdrom.image.empty());
    clone.machine.cdrom.image = toPath(dir.filePath("discs/a.iso"));
    CHECK(saveConfig(cloneFile, clone, error) && loadConfig(cloneFile, b, error));
    CHECK(b.machine.cdrom.fitted && fromPath(b.machine.cdrom.image) == dir.filePath("discs/a.iso"));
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
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "xt", "video": "xga"})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "at", "video": "cga", "ramKb": 640, "cpuMhz": 12})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "xt", "video": "cga", "serial": [{"device": "modem"}]})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "xt", "video": "cga", "ramKb": 9999})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "xt", "video": "cga", "soundBlaster": {"port": "300"}})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "xt", "video": "cga", "networkCard": {"irq": 10}})"));
    CHECK(rejects(R"({"fluxBoxConfig": 1, "machine": "pc", "bios": "xt-1982-11-08", "video": "cga"})"));
    CHECK(!loadConfig(dir.filePath("absent.fluxbox"), b, error));
}

void testRoms()
{
    const uint8_t text[] = "123456789";
    CHECK(fb::crc32(text, 9) == 0xCBF43926u);
    const fb::RomLibrary empty;
    CHECK(!fb::selectRoms(empty, {}).ok());

    // SeaBIOS comes with a VGA ROM, which is for a 386 only.
    fb::RomLibrary sea;
    sea.scan(FLUXBOX_SEABIOS_DIR);
    fb::MachineConfig c;
    c.machine = fb::MachineType::Generic386;
    c.bios = fb::BiosVersion::SeaBios;
    c.ramKb = 4096;
    c.video = fb::VideoType::Vga;
    const fb::SystemRoms roms = fb::selectRoms(sea, c);
    CHECK(roms.ok() && roms.shadow && roms.system.size() == 0x20000 && !roms.video.empty());
    c.video = fb::VideoType::Ega;
    CHECK(!fb::selectRoms(sea, c).ok());
    c.machine = fb::MachineType::Generic286;
    c.bios = fb::BiosVersion::Atlas286;
    c.video = fb::VideoType::Vga;
    const auto missing = fb::selectRoms(sea, c).missing;
    CHECK(missing.size() == 2);  // Atlas, and IBM's VGA ROM
}

// A geometry that was entered for one disk image must not be used for another.
void testSettingsDialog(const QDir &dir)
{
    EmulatorConfig c;
    c.machine.hardDisks[0] = {toPath(dir.filePath("small.img")), 306, 4, 17};
    const SettingsDialog dialog(c);
    auto disk = [&dialog] { return dialog.config().machine.hardDisks[0]; };
    QLineEdit *path = nullptr;
    for (QLineEdit *edit : dialog.findChildren<QLineEdit *>())
        if (edit->text() == QDir::toNativeSeparators(dir.filePath("small.img")))
            path = edit;
    CHECK(path);
    if (!path)
        return;
    CHECK(disk().cylinders == 306 && disk().heads == 4 && disk().sectors == 17);
    SettingsDialog::setChosenPath(path, dir.filePath("small.img"));
    CHECK(disk().cylinders == 306 && disk().heads == 4 && disk().sectors == 17);
    SettingsDialog::setChosenPath(path, dir.filePath("big.img"));
    CHECK(fromPath(disk().image) == dir.filePath("big.img"));
    CHECK(disk().cylinders == 0 && disk().heads == 0 && disk().sectors == 0);

    // A ROM folder is searched when it is complete, not after every key.
    QLineEdit *folder = nullptr;
    for (QLineEdit *edit : dialog.findChildren<QLineEdit *>())
        if (edit->placeholderText() == "Automatic")
            folder = edit;
    const QString typed = QDir::toNativeSeparators(dir.filePath("typed")), chosen = QDir::toNativeSeparators(dir.filePath("chosen"));
    auto searched = [&dialog](const QString &name) {
        for (const QLabel *label : dialog.findChildren<QLabel *>())
            if (label->text().contains("Searched folders:"))
                return label->text().contains(name);
        return false;
    };
    CHECK(folder);
    if (!folder)
        return;
    folder->setText(typed);
    CHECK(!searched(typed) && fromPath(dialog.config().machine.romDirectory) == QDir::fromNativeSeparators(typed));
    QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(folder, &enter);
    CHECK(searched(typed));
    SettingsDialog::setChosenPath(folder, chosen);
    CHECK(searched(chosen) && !searched(typed));

    // The network card keeps its settings, but an 8-bit slot has fewer interrupts.
    c = {};
    c.machine.machine = fb::MachineType::Generic486;
    c.machine.bios = fb::BiosVersion::SeaBios;
    c.machine.network = {true, 0x340, 11, false};
    c.machine.cdrom = {true, "a.cue"};
    const SettingsDialog networked(c);
    const auto card = [&networked] { return networked.config().machine.network; };
    CHECK(card().fitted && card().port == 0x340 && card().irq == 11 && !card().connected);
    CHECK(networked.config().machine.hasCdrom() && networked.config().machine.cdrom.image == "a.cue");
    for (QComboBox *box : networked.findChildren<QComboBox *>())
        if (const int i = box->findText("5160", Qt::MatchContains); i >= 0)
            box->setCurrentIndex(i);
    CHECK(card().fitted && card().port == 0x340 && card().irq == 3);

    // The usual speed is the machine's, whichever BIOS it has.
    c = {};
    c.machine.machine = fb::MachineType::Generic386;
    c.machine.bios = fb::BiosVersion::SeaBios;
    const SettingsDialog clone(c);
    CHECK(clone.config().machine.clockMhz() == 33);
    for (QComboBox *box : clone.findChildren<QComboBox *>())
        if (const int i = box->findText("Atlas", Qt::MatchContains); i >= 0)
            box->setCurrentIndex(i);
    CHECK(clone.config().machine.bios == fb::BiosVersion::Atlas286 && clone.config().machine.clockMhz() == 33);
    c.machine.bios = fb::BiosVersion::Atlas286;
    CHECK(SettingsDialog(c).config().machine.clockMhz() == 33);
}

void testKeymap()
{
    auto code = [](int key, quint32 native, Qt::KeyboardModifiers modifiers = {}) {
        return int(pcScancode(QKeyEvent(QEvent::KeyPress, key, modifiers, native, 0, 0)));
    };
    // Without hardware codes, by Qt key.
    CHECK(code(Qt::Key_A, 0) == 0x1E);
    CHECK(code(Qt::Key_ParenLeft, 0, Qt::ShiftModifier) == 0x0A);
    CHECK(code(Qt::Key_F10, 0) == 0x44);
    CHECK(code(Qt::Key_F11, 0) == 0);
    CHECK(code(Qt::Key_Up, 0) == 0x148);
    CHECK(code(Qt::Key_Up, 0, Qt::KeypadModifier) == 0x48);
    CHECK(code(Qt::Key_8, 0, Qt::KeypadModifier) == 0x48);
    CHECK(code(Qt::Key_Pause, 0) == 0x145);
    CHECK(code(Qt::Key_8, 0) == 0x09);
#ifdef Q_OS_WIN
    CHECK(code(Qt::Key_Q, 0x1E) == 0x1E);  // AZERTY: position wins over the letter
    CHECK(code(Qt::Key_Shift, 0x36) == 0x36);
    CHECK(code(Qt::Key_Shift, 0x136) == 0x36);
    CHECK(code(Qt::Key_Up, 0x148) == 0x148 && code(Qt::Key_Up, 0x48, Qt::KeypadModifier) == 0x48);
    CHECK(code(Qt::Key_Control, 0x11D) == 0x11D);
    CHECK(code(Qt::Key_Enter, 0x11C) == 0x11C);
    CHECK(code(Qt::Key_Less, 0x56) == 0x56);
    CHECK(code(Qt::Key_NumLock, 0x145) == 0x45 && code(Qt::Key_Pause, 0x45) == 0x145);
    CHECK(code(Qt::Key_VolumeUp, 0x130) == 0 && code(Qt::Key_Meta, 0x15B) == 0);
    CHECK(code(Qt::Key_F11, 0x57) == 0 && code(Qt::Key_F12, 0x58) == 0);  // host shortcuts
    CHECK(code(Qt::Key_Cancel, 0x146, Qt::ControlModifier) == 0x146);     // Ctrl+Break
#endif
}

} // namespace

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    const QApplication application(argc, argv);
    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        std::puts("cannot create a temporary folder");
        return 2;
    }
    const QDir dir(temporary.path());
    testPic();
    testPit();
    testPitSkip();
    testQuietClocks(dir);
    testScheduling(false);
    testScheduling(true);
    testClock();
    testFpu();
    testFpu387();
    testCoprocessorBus();
    testLoadAll();
    testStringPrivilege();
    testInvalidatedCode();
    test486();
    testPaging();
    testKeyboardController();
    testPs2();
    testSoundBlaster();
    testSerial();
    testAtDisk(dir);
    testEga();
    testVga();
    testDiskImages(dir);
    testValidation();
    testFloppySeek();
    testCompaqBoard();
    testRefresh();
    testSameHardware();
    testPacing();
    testConfigFiles(dir);
    testRoms();
    testSettingsDialog(dir);
    testKeymap();
    std::printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}

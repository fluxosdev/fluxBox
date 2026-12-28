// Runs random programs on the interpreter of the 80386 or 80486 and on its recompiler at
// the same time and compares registers, flags, clocks, memory and port accesses.
//
//   recompiler_test [--cpu 386|486] [--programs N] [--seed N] [--mode real|flat|segments|paging|user]
//
// Prints what went wrong first, with the program; exits non-zero if anything did.
#include "core/cpu386.h"
#include "core/recompiler386.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace {

using fb::Cpu386;

constexpr uint32_t kRam = 0x120000;
constexpr uint32_t kCode = 0x10000, kCodeSize = 0x3000;
constexpr uint32_t kTables = 0x100000;  // descriptors, page tables, handlers
constexpr uint32_t kIdt = kTables + 0x1000, kPages = kTables + 0x2000;
constexpr uint32_t kDevice = 0xA0000, kRom = 0xC0000, kRomEnd = 0xC8000;

struct Bus final : fb::CpuBus {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRam);
    uint64_t log = 0;  // of everything that devices saw
    bool pending = false;

    void note(uint64_t v) { log = (log ^ v) * 0x100000001B3u; }
    static bool device(uint32_t a) { return a >= kRam || (a >= kDevice && a < kRom); }
    uint8_t memRead(uint32_t a) override
    {
        if (!device(a))
            return ram[a];
        note(a);
        return uint8_t(a * 7 >> 3);
    }
    void memWrite(uint32_t a, uint8_t v) override
    {
        if (device(a)) note(uint64_t(a) << 8 | v);
        else if (a < kRom || a >= kRomEnd) ram[a] = v;
    }
    uint8_t ioRead(uint16_t port) override { note(port); return uint8_t(log >> 40); }
    void ioWrite(uint16_t port, uint8_t v) override { note(uint64_t(port) << 8 | v); }
    bool interruptPending() override { return pending; }
    uint8_t interruptAcknowledge() override { pending = false; return 0x20; }
    uint8_t *directPage(uint32_t a, bool write) override
    {
        return device(a) || (write && a >= kRom && a < kRomEnd) ? nullptr : &ram[a];
    }
};

// User is flat as well, but not privileged; an 80486 may insist on aligned operands there.
enum class Mode { Real, Flat, Segments, Paging, User };
const char *const kModes[] = {"real", "flat", "segments", "paging", "user"};
constexpr int kModeCount = 5;

constexpr bool isBig(Mode mode) { return mode == Mode::Flat || mode == Mode::Paging || mode == Mode::User; }

// Writes a program: mostly common instructions, with loops, changes to itself and,
// now and then, any bytes at all.
class Generator {
public:
    Generator(uint32_t seed, Mode mode, bool is486) : random_(seed), is486_(is486), big_(isBig(mode)) {}

    std::vector<uint8_t> program()
    {
        while (out_.size() < 2000 && blocks_ < 40) {
            ++blocks_;
            const bool loop = chance(50);
            // Another block may change the counter, but most of the time it works.
            if (loop) {
                prefix(true);
                byte(0xB9), dword(1 + below(chance(20) ? 60 : 8));
            }
            const size_t start = out_.size();
            for (int n = 1 + int(below(9)); n-- > 0;)
                instruction(loop);
            if (loop && out_.size() - start < 120) {
                if (chance(30)) {
                    if (!big_) byte(0x67);
                    byte(uint8_t(0xE0 + below(3)));
                } else {
                    prefix(true);
                    byte(0x49), byte(0x75);
                }
                byte(uint8_t(start - out_.size() - 1));
            }
        }
        for (int i = 0; i < 40; ++i)
            byte(0xF4);
        return out_;
    }

    uint32_t below(uint32_t n) { return uint32_t(random_() % n); }
    bool chance(int percent) { return int(below(100)) < percent; }
    uint32_t number()
    {
        static constexpr uint32_t edges[] = {0, 1, 2, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF};
        return chance(35) ? edges[below(12)] : chance(50) ? below(256) : uint32_t(random_());
    }
    uint32_t place()  // an address that is worth using
    {
        const uint32_t a = chance(6) ? kDevice + below(0x28000) : chance(8) ? kCode + below(kCodeSize) : 0x20000 + below(0x4000);
        return chance(80) ? a & ~3u : a;
    }

private:
    void byte(uint8_t v) { out_.push_back(v); }
    void word(uint32_t v) { byte(uint8_t(v)), byte(uint8_t(v >> 8)); }
    void dword(uint32_t v) { word(v), word(v >> 16); }
    // Gives the next instruction 32-bit (or 16-bit) operands.
    void prefix(bool wide) { if (wide != big_) byte(0x66); }
    void sized(uint32_t v, bool wide) { wide ? dword(v) : word(v); }

    // A ModR/M byte with what follows, and the address size prefix is up to the caller.
    void modRm(int reg, bool address32, int memory = 60)
    {
        const int rm = int(below(8));
        if (!chance(memory)) {
            byte(uint8_t(0xC0 | reg << 3 | rm));
            return;
        }
        const int mod = int(below(3));
        byte(uint8_t(mod << 6 | reg << 3 | rm));
        int base = rm;
        if (address32 && rm == 4) {
            const uint8_t sib = uint8_t(below(256));
            base = sib & 7;
            byte(sib);
        }
        if (mod == 1) byte(uint8_t(below(256)));
        else if (address32 && (mod == 2 || base == 5)) dword(mod == 2 ? below(0x200) * 4 : place());
        else if (!address32 && (mod == 2 || rm == 6)) word(uint32_t(random_()));
    }

    void segmentPrefix()
    {
        static constexpr uint8_t prefixes[] = {0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65};
        if (chance(8)) byte(prefixes[below(6)]);
    }

    void instruction(bool inLoop)
    {
        const bool wide = chance(75) == big_;
        bool address32 = big_;
        const int what = int(below(100));
        const bool keepCounter = inLoop && chance(90);
        auto reg = [&] {
            int r = int(below(8));
            return keepCounter && r == 1 ? 3 : r == 4 && chance(80) ? 6 : r;
        };
        if (what < 7) {  // a useful pointer
            prefix(true);
            byte(uint8_t(0xB8 + (chance(50) ? 6 + int(below(2)) : reg())));
            dword(big_ ? place() : uint32_t(random_()) & (chance(80) ? 0xFFFC : 0xFFFF));
            return;
        }
        if (what < 10 && !patches_.empty()) {  // changes an operand elsewhere in the program
            const uint32_t at = patches_[below(uint32_t(patches_.size()))];
            const uint32_t base = big_ ? kCode : 0;
            const int r = int(below(4));
            if (chance(60)) byte(0x2E);
            if (!big_) { byte(0x88), byte(uint8_t(r << 3 | 6)), word(at + base); }
            else if (chance(50)) { byte(0x89), byte(uint8_t(r << 3 | 5)), dword(at + base); }
            else { byte(0x88), byte(uint8_t(r << 3 | 5)), dword(at + base); }
            return;
        }
        if (what < 12) {  // anything
            for (int n = 1 + int(below(4)); n-- > 0;)
                byte(uint8_t(random_()));
            return;
        }
        if (is486_ && chance(6)) {
            new486(wide, address32);
            return;
        }
        segmentPrefix();
        if (chance(big_ ? 4 : 12)) {
            byte(0x67);
            address32 = !address32;
        }
        prefix(wide);
        if (what < 30) {  // arithmetic
            const int op = int(below(6));
            byte(uint8_t(below(8) << 3 | uint32_t(op)));
            if (op < 4) modRm(reg(), address32);
            else if (op == 4) byte(uint8_t(number()));
            else { note(); sized(number(), wide); }
        } else if (what < 38) {
            const int op = int(below(4));
            byte(uint8_t(0x80 + op));
            modRm(int(below(8)), address32);
            if (op == 1) { note(); sized(number(), wide); }
            else byte(uint8_t(number()));
        } else if (what < 43) {
            byte(uint8_t(0x40 + 8 * below(2) + uint32_t(reg())));
        } else if (what < 49) {
            byte(uint8_t(0x50 + 8 * below(2) + uint32_t(reg())));
        } else if (what < 58) {
            byte(uint8_t(0x88 + below(4)));
            modRm(reg(), address32, 75);
        } else if (what < 61) {
            byte(uint8_t(0x84 + below(4)));
            modRm(reg(), address32);
        } else if (what < 63) {
            byte(0x8D);
            modRm(reg(), address32, 100);
        } else if (what < 66) {
            const bool narrow = chance(40);
            byte(uint8_t((narrow ? 0xB0 : 0xB8) + reg()));
            if (narrow) byte(uint8_t(number()));
            else { note(); sized(number(), wide); }
        } else if (what < 72) {  // shifts
            static constexpr uint8_t ops[] = {0xC0, 0xC1, 0xD0, 0xD1, 0xD2, 0xD3};
            const uint8_t op = ops[below(6)];
            byte(op);
            modRm(int(below(8)), address32, 40);
            if (op < 0xD0) byte(uint8_t(below(chance(80) ? 32 : 256)));
        } else if (what < 77) {
            const bool narrow = chance(40);
            const int op = int(below(chance(70) ? 6 : 8));
            byte(narrow ? 0xF6 : 0xF7);
            modRm(op, address32, 40);
            if (op < 2) narrow ? byte(uint8_t(number())) : sized(number(), wide);
        } else if (what < 79) {
            const int op = int(below(3));
            if (op == 2) byte(0x0F), byte(0xAF);
            else byte(op ? 0x6B : 0x69);
            modRm(reg(), address32, 40);
            if (op == 0) sized(number(), wide);
            else if (op == 1) byte(uint8_t(number()));
        } else if (what < 81) {
            byte(uint8_t(0xFE + below(2)));
            modRm(chance(80) ? int(below(2)) : 6, address32);
        } else if (what < 84) {  // over a few bytes that are never reached
            const int length = int(below(5));
            byte(chance(80) ? uint8_t(0x70 + below(16)) : 0xEB);
            byte(uint8_t(length));
            for (int i = 0; i < length; ++i)
                byte(uint8_t(0x90 + below(8)));
        } else if (what < 86) {  // a call, a function and its return
            const int length = 3 + int(below(3));
            byte(0xE8), sized(2, wide);
            byte(0xEB), byte(uint8_t(length));
            for (int i = 1; i < length - 1; ++i)
                byte(uint8_t(0x40 + below(4)));
            prefix(wide);
            if (wide == big_) byte(0x90);
            byte(0xC3);
        } else if (what < 89) {  // strings
            static constexpr uint8_t ops[] = {0xA4, 0xA5, 0xA6, 0xA7, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF};
            if (chance(35)) byte(uint8_t(0xF2 + below(2)));
            byte(ops[below(10)]);
        } else if (what < 93) {
            static constexpr uint8_t ops[] = {0xB6, 0xB7, 0xBE, 0xBF, 0xA3, 0xAB, 0xB3, 0xBB, 0xBC, 0xBD, 0xA4, 0xA5, 0xAC, 0xAD, 0xBA};
            const uint8_t op = chance(30) ? uint8_t(0x90 + below(16)) : ops[below(15)];
            byte(0x0F), byte(op);
            modRm(op == 0xBA ? 4 + int(below(4)) : reg(), address32, 40);
            if (op == 0xBA || op == 0xA4 || op == 0xAC) byte(uint8_t(below(40)));
        } else if (what < 97) {
            static constexpr uint8_t ops[] = {0x98, 0x99, 0x9C, 0x9E, 0x9F, 0xF5, 0xF8, 0xF9, 0xFC, 0xFD, 0xFA, 0xFB, 0x60, 0x61,
                                              0x06, 0x0E, 0x16, 0x1E, 0x27, 0x2F, 0x37, 0x3F, 0xD6, 0xD7, 0xC9, 0x91, 0x92, 0x93, 0x96, 0xEC, 0xEE};
            byte(ops[below(31)]);
        } else if (what < 98) {
            byte(uint8_t(0xA0 + below(4)));
            const uint32_t at = place();
            address32 ? dword(at) : word(at);
        } else if (what < 99) {
            byte(uint8_t(0xC6 + below(2)));
            const bool narrow = !(out_.back() & 1);
            modRm(0, address32);
            narrow ? byte(uint8_t(number())) : sized(number(), wide);
        } else if (chance(50)) {  // the coprocessor
            byte(uint8_t(0xD8 + below(8)));
            modRm(int(below(8)), address32, 30);
        } else {  // PUSH and POP of a data segment, or a load that may fail
            static constexpr uint8_t ops[] = {0x06, 0x1E};
            const uint8_t op = ops[below(2)];
            byte(op);
            prefix(wide);
            byte(uint8_t(op + 1));
        }
    }
    void new486(bool wide, bool address32)
    {
        static constexpr uint8_t ops[] = {0xB0, 0xB1, 0xB1, 0xC0, 0xC1, 0xC1};
        const int what = int(below(20));
        if (what < 9) {  // BSWAP
            prefix(chance(90));
            byte(0x0F), byte(uint8_t(0xC8 + below(8)));
        } else if (what < 18) {  // CMPXCHG and XADD
            const bool lock = chance(20);
            if (lock) byte(0xF0);
            prefix(wide);
            byte(0x0F), byte(ops[below(6)]);
            modRm(int(below(8)), address32, lock ? 100 : 60);
        } else if (what == 18) {
            static constexpr uint8_t system[] = {0x08, 0x09, 0xA2};  // INVD, WBINVD, CPUID
            byte(0x0F), byte(system[below(3)]);
        } else {  // INVLPG
            byte(0x0F), byte(0x01);
            modRm(7, address32, 100);
        }
    }
    void note() { patches_.push_back(uint32_t(out_.size())); }

    std::mt19937 random_;
    const bool is486_;
    const bool big_;
    int blocks_ = 0;
    std::vector<uint8_t> out_;
    std::vector<uint32_t> patches_;
};

struct Side {
    explicit Side(bool is486 = false) : fpu(is486 ? fb::Fpu::Model::I80486 : fb::Fpu::Model::I80387)
    {
        if (is486)
            cpu.become486(0x0435);
    }
    Bus bus;
    fb::Fpu fpu;
    Cpu386 cpu{bus};
    int64_t clocks = 0;
};

void put32(Bus &bus, uint32_t a, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        bus.ram[a + uint32_t(i)] = uint8_t(v >> (i * 8));
}

void putDescriptor(Bus &bus, uint32_t a, uint32_t base, uint32_t limit, uint8_t access, bool big)
{
    const bool pages = limit > 0xFFFFF;
    const uint32_t l = pages ? limit >> 12 : limit;
    put32(bus, a, (l & 0xFFFF) | base << 16);
    put32(bus, a + 4, (base >> 16 & 0xFF) | uint32_t(access) << 8 | (l & 0xF0000) | (big ? 0x400000 : 0) | (pages ? 0x800000 : 0) | (base & 0xFF000000));
}

void prepare(Side &side, uint32_t seed, Mode mode, const std::vector<uint8_t> &program)
{
    Cpu386 &cpu = side.cpu;
    Generator g(seed ^ 0x5A5A5A5A, mode, cpu.is486());
    Bus &bus = side.bus;
    std::mt19937 noise(seed);
    for (uint32_t a = 0; a < kRam; a += 4)
        put32(bus, a, a >= 0x28000 && a < kTables ? a * 0x9E3779B9u : uint32_t(noise()));
    std::copy(program.begin(), program.end(), bus.ram.begin() + kCode);
    bus.log = 0;
    bus.pending = false;

    side.fpu.reset();
    side.clocks = 0;
    cpu.attach(seed % 3 ? &side.fpu : nullptr);
    cpu.setWaitStates(int(seed / 2 % 2));
    cpu.reset();
    for (int r = 0; r < 8; ++r)
        cpu.s.regs[r] = g.chance(70) ? g.place() : g.number();
    cpu.s.regs[Cpu386::ESP] = mode == Mode::Real || mode == Mode::Segments ? 0x8000 : 0x26000;
    cpu.s.regs[Cpu386::EDX] &= 0xFFFF;
    cpu.s.eflags = Cpu386::AlwaysSet | (g.number() & 0x8D5) | (g.chance(50) ? uint32_t(Cpu386::IF) : 0);

    if (cpu.is486() && seed % 4 > 1)
        cpu.s.cr0 |= Cpu386::NE;
    if (cpu.is486() && seed % 4 & 1)
        cpu.s.cr0 |= Cpu386::WP;

    // Faults end the program. Interrupt 20h counts and returns.
    const bool protectedMode = mode != Mode::Real, big = isBig(mode);
    const uint32_t handlers = protectedMode ? kTables + 0x800 : 0x800;
    for (int i = 0; i < 16; ++i)
        bus.ram[handlers + uint32_t(i)] = 0xF4;
    bus.ram[handlers + 0x10] = 0x40;  // INC (E)AX: visible, and changes flags that IRET restores
    bus.ram[handlers + 0x11] = 0xCF;
    if (!protectedMode) {
        for (uint32_t v = 0; v < 256; ++v)
            put32(bus, v * 4, v == 0x20 ? 0x810 : 0x800);
        cpu.loadRealSegment(Cpu386::CS, uint16_t(kCode >> 4));
        for (int seg : {int(Cpu386::DS), int(Cpu386::ES), int(Cpu386::FS), int(Cpu386::GS), int(Cpu386::SS)})
            cpu.loadRealSegment(seg, uint16_t(g.chance(20) ? kCode >> 4 : g.chance(10) ? 0xA000 : 0x2000 + g.below(0x100)));
        cpu.loadRealSegment(Cpu386::SS, 0x2800);
        cpu.s.eip = 0;
        return;
    }

    putDescriptor(bus, kTables, 0, 0, 0, false);
    putDescriptor(bus, kTables + 0x08, 0, 0xFFFFFFFF, 0x9B, true);    // flat code, for the handlers
    putDescriptor(bus, kTables + 0x10, 0, 0xFFFFFFFF, 0x93, true);
    putDescriptor(bus, kTables + 0x18, kCode, seed % 5 ? 0xFFFF : uint32_t(program.size()) - 21, 0x9B, false);
    putDescriptor(bus, kTables + 0x20, 0x20000, 0x9FFF, 0x93, false);
    putDescriptor(bus, kTables + 0x28, 0x20000, 0x1FFF, 0x91, false);  // read-only
    putDescriptor(bus, kTables + 0x30, 0x20000, 0x3FFF, 0x97, seed & 8);  // grows down
    for (uint32_t v = 0; v < 48; ++v) {
        const uint32_t to = handlers + (v == 0x20 ? 0x10 : 0);
        put32(bus, kIdt + v * 8, 0x080000 | (to & 0xFFFF));
        put32(bus, kIdt + v * 8 + 4, (to & 0xFFFF0000) | 0x8E00);
    }
    putDescriptor(bus, kTables + 0x38, 0, 0xFFFFFFFF, 0xFB, true);  // the same for the user
    putDescriptor(bus, kTables + 0x40, 0, 0xFFFFFFFF, 0xF3, true);
    putDescriptor(bus, kTables + 0x48, kTables + 0x900, 0x67, 0x8B, false);  // task state
    put32(bus, kTables + 0x904, 0x27000);  // ESP0 and SS0
    put32(bus, kTables + 0x908, 0x10);
    cpu.s.gdt = {kTables, 0x4F};
    cpu.s.idt = {kIdt, 48 * 8 - 1};
    cpu.s.cr0 |= Cpu386::PE;
    if (big) {
        cpu.s.seg[Cpu386::CS] = {0x08, 0x9B, true, 0, 0xFFFFFFFF};
        for (int seg : {int(Cpu386::DS), int(Cpu386::ES), int(Cpu386::FS), int(Cpu386::GS), int(Cpu386::SS)})
            cpu.s.seg[seg] = {0x10, 0x93, true, 0, 0xFFFFFFFF};
        cpu.s.eip = kCode;
        if (mode == Mode::User) {
            cpu.s.seg[Cpu386::CS] = {0x3B, 0xFB, true, 0, 0xFFFFFFFF};
            for (int seg : {int(Cpu386::DS), int(Cpu386::ES), int(Cpu386::FS), int(Cpu386::GS), int(Cpu386::SS)})
                cpu.s.seg[seg] = {0x43, 0xF3, true, 0, 0xFFFFFFFF};
            cpu.s.task = {0x48, 0x8B, false, kTables + 0x900, 0x67};
            cpu.s.cpl = 3;
            cpu.s.eflags |= Cpu386::IOPL;
            if (cpu.is486() && seed % 3) {
                cpu.s.cr0 |= Cpu386::AM;
                cpu.s.eflags |= Cpu386::AC;
            }
        }
    } else {
        cpu.s.seg[Cpu386::CS] = {0x18, 0x9B, false, kCode, seed % 5 ? 0xFFFF : uint32_t(program.size()) - 21};
        cpu.s.seg[Cpu386::DS] = {0x20, 0x93, false, 0x20000, 0x9FFF};
        cpu.s.seg[Cpu386::ES] = seed & 1 ? Cpu386::Segment{0x20, 0x93, false, 0x20000, 0x9FFF}
                                         : Cpu386::Segment{0x30, 0x97, bool(seed & 8), 0x20000, 0x3FFF};
        cpu.s.seg[Cpu386::FS] = {0x28, 0x91, false, 0x20000, 0x1FFF};
        cpu.s.seg[Cpu386::GS] = {0, 0, false, 0, 0};
        cpu.s.seg[Cpu386::SS] = {0x20, 0x93, false, 0x20000, 0x9FFF};
        cpu.s.eip = 0;
    }
    if (mode == Mode::Paging) {
        // Everything where it is, except some data pages: moved, read-only or missing.
        put32(bus, kPages, (kPages + 0x1000) | 7);
        for (uint32_t i = 1; i < 1024; ++i)
            put32(bus, kPages + i * 4, 0);
        for (uint32_t i = 0; i < 1024; ++i) {
            uint32_t entry = i << 12 | 7;
            if (i >= 0x21 && i < 0x24 && g.chance(40))
                entry = g.chance(60) ? (0x30 + g.below(16)) << 12 | 7 : g.chance(50) ? i << 12 | 5 : 0;
            if (i >= kTables >> 12 && i < (kTables >> 12) + 5 && i != (kTables >> 12))
                entry = i << 12 | 1;
            put32(bus, kPages + 0x1000 + i * 4, entry);
        }
        cpu.s.cr3 = kPages;
        cpu.s.cr0 |= Cpu386::PG;
        cpu.flushTlb();
    }
}

std::string difference(Side &a, Side &b, bool clocks)
{
    static const char *const names[] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    static const char *const segments[] = {"es", "cs", "ss", "ds", "fs", "gs"};
    std::string out;
    auto compare = [&out](const char *name, uint64_t want, uint64_t got) {
        if (want == got)
            return;
        char text[100];
        std::snprintf(text, sizeof text, " %s=%llX want %llX", name, static_cast<unsigned long long>(got),
                      static_cast<unsigned long long>(want));
        out += text;
    };
    const Cpu386::State &x = a.cpu.s, &y = b.cpu.s;
    for (int i = 0; i < 8; ++i)
        compare(names[i], x.regs[i], y.regs[i]);
    compare("eip", x.eip, y.eip);
    compare("eflags", x.eflags, y.eflags);
    for (int i = 0; i < 6; ++i) {
        compare(segments[i], x.seg[i].selector, y.seg[i].selector);
        compare("base", x.seg[i].base, y.seg[i].base);
        compare("limit", x.seg[i].limit, y.seg[i].limit);
    }
    compare("cr0", x.cr0, y.cr0);
    compare("cr2", x.cr2, y.cr2);
    compare("cpl", x.cpl, y.cpl);
    compare("halted", a.cpu.halted(), b.cpu.halted());
    compare("shutdown", a.cpu.isShutdown(), b.cpu.isShutdown());
    compare("rep", a.cpu.midRep(), b.cpu.midRep());
    compare("device log", a.bus.log, b.bus.log);
    // The end of a program is not reached at the same time.
    const unsigned status = clocks ? 0xFFFF : 0x7FFF;
    compare("fpu status", a.fpu.statusWord() & status, b.fpu.statusWord() & status);
    compare("fpu st", a.fpu.st(0).sig, b.fpu.st(0).sig);
    if (clocks)
        compare("clocks", uint64_t(a.clocks), uint64_t(b.clocks));
    return out;
}

struct Totals { int64_t instructions = 0, halts = 0; };

bool runProgram(Side &reference, Side &tested, uint32_t seed, Mode mode, Totals &totals)
{
    Generator generator(seed, mode, tested.cpu.is486());
    const std::vector<uint8_t> program = generator.program();
    for (Side *side : {&reference, &tested})
        prepare(*side, seed, mode, program);
    std::mt19937 random(seed * 7 + 1);
    // With paging, the interpreter looks up the page of the code at other times.
    const bool exact = mode != Mode::Paging;
    std::string why;
    uint32_t lastEip = 0, sliceStart = 0;

    auto stepReference = [&] {
        lastEip = reference.cpu.s.eip;
        const int clocks = reference.cpu.step();
        reference.fpu.tick(clocks);
        reference.clocks += clocks;
        ++totals.instructions;
    };
    for (int slice = 0; slice < 1500 && why.empty(); ++slice) {
        const uint32_t from = tested.cpu.s.eip;
        sliceStart = tested.cpu.s.seg[Cpu386::CS].base + from - kCode;
        tested.clocks += tested.cpu.run(1 + int(random() % (slice % 4 ? 200 : 20)));
        const bool ended = tested.cpu.halted() || tested.cpu.isShutdown();
        if (!exact && !ended)
            continue;  // only the end can be compared
        if (ended) {
            int steps = 0;
            while (!reference.cpu.halted() && !reference.cpu.isShutdown() && ++steps < 2'000'000)
                stepReference();
            why = difference(reference, tested, false);
            ++totals.halts;
            break;
        }
        while (reference.clocks < tested.clocks)
            stepReference();
        why = difference(reference, tested, true);
        if (!why.empty()) {
            char text[80];
            std::snprintf(text, sizeof text, " (slice %d from %X, last instruction at %X)", slice, from, lastEip);
            why += text;
        }
        if (random() % 16 == 0)
            reference.bus.pending = tested.bus.pending = true;
        if (random() % 32 == 0) {  // DMA, into the program
            const uint32_t at = kCode + uint32_t(random() % program.size());
            const uint8_t v = random() % 4 ? reference.bus.ram[at] : uint8_t(random());
            reference.bus.ram[at] = tested.bus.ram[at] = v;
            tested.cpu.memoryWritten(&tested.bus.ram[at & ~0xFFFu], at & 0xFFF);
        }
    }
    if (why.empty() && (exact || tested.cpu.halted() || tested.cpu.isShutdown()) && reference.bus.ram != tested.bus.ram) {
        const auto at = std::mismatch(reference.bus.ram.begin(), reference.bus.ram.end(), tested.bus.ram.begin());
        char text[80];
        std::snprintf(text, sizeof text, " memory at %X is %02X, want %02X", unsigned(at.first - reference.bus.ram.begin()),
                      *at.second, *at.first);
        why = text;
    }
    if (why.empty())
        return true;
    std::printf("FAILED: --cpu %s --mode %s --seed %u:%s\n", tested.cpu.is486() ? "486" : "386", kModes[int(mode)], seed,
                why.c_str());
    std::printf("  the program there:");
    for (uint32_t i = 0; i < 40 && sliceStart + i < kCodeSize; ++i)
        std::printf(" %02X", reference.bus.ram[kCode + sliceStart + i]);
    std::printf("\n");
    return false;
}

// Instructions that cross a page are not translated, but looked at again now and
// then. That must not take more memory every time.
bool staysSmall()
{
    const auto side = std::make_unique<Side>();
    Cpu386 &cpu = side->cpu;
    if (!cpu.enableRecompiler())
        return false;
    cpu.reset();
    constexpr uint32_t kCrossings = 8;
    for (uint32_t i = 0; i < kCrossings; ++i) {
        const uint32_t end = kCode + (i + 1) * 0x1000, next = kCode + ((i + 1) % kCrossings + 1) * 0x1000 - 2;
        side->bus.ram[end - 2] = 0xB8;  // MOV EAX,0
        put32(side->bus, end - 1, 0);
        side->bus.ram[end + 3] = 0xE9;  // JMP next
        put32(side->bus, end + 4, next - (end + 8));
    }
    cpu.s.cr0 |= Cpu386::PE;
    cpu.s.seg[Cpu386::CS] = {0x08, 0x9B, true, 0, 0xFFFFFFFF};
    cpu.s.eip = kCode + 0x1000 - 2;
    auto run = [&](int64_t clocks) {
        for (const int64_t end = side->clocks + clocks; side->clocks < end;)
            side->clocks += cpu.run(1000);
        return cpu.recompiler()->storedBlocks();
    };
    const size_t before = run(1'000'000), after = run(50'000'000);
    if (before && after == before)
        return true;
    std::printf("FAILED: %zu blocks have become %zu\n", before, after);
    return false;
}

} // namespace

int main(int argc, char **argv)
{
    int programs = 1500;
    uint32_t first = 1;
    int only = -1;
    bool is486 = false;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string option = argv[i], value = argv[i + 1];
        if (option == "--programs") programs = std::atoi(value.c_str());
        else if (option == "--seed") first = uint32_t(std::strtoul(value.c_str(), nullptr, 10));
        else if (option == "--cpu") is486 = value == "486";
        else if (option == "--mode") {
            for (int m = 0; m < kModeCount; ++m)
                if (value == kModes[m]) only = m;
        }
    }
    if (!Cpu386::canRecompile()) {
        std::puts("skipped: no recompiler for this processor");
        return 0;
    }
    const auto reference = std::make_unique<Side>(is486), tested = std::make_unique<Side>(is486);
    if (!tested->cpu.enableRecompiler()) {
        std::puts("FAILED: the system does not allow generated code");
        return 1;
    }
    int failures = !staysSmall();
    for (int mode = 0; mode < kModeCount; ++mode) {
        if (only >= 0 && mode != only)
            continue;
        Totals totals;
        for (int i = 0; i < programs && failures < 10; ++i)
            failures += !runProgram(*reference, *tested, first + uint32_t(i), Mode(mode), totals);
        std::printf("%s: %lld instructions, %lld of %d programs ran to their end\n", kModes[mode],
                    static_cast<long long>(totals.instructions), static_cast<long long>(totals.halts), programs);
    }
    return failures ? 1 : 0;
}

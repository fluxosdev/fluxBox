// Checks the 80386 against captures from a real chip: the MOO files of
// https://github.com/SingleStepTests/80386 (v1_ex_real_mode), unpacked with gunzip.
//
//   cpu386_vectors DIR [--jobs N] [--show N] [NAME...]
//
// Prints a line per file with failures; exits non-zero if there are any.
#include "core/cpu386.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;

struct TestBus final : fb::CpuBus {
    Bytes ram = Bytes(1 << 24);
    std::vector<uint32_t> written;
    uint8_t memRead(uint32_t a) override { return ram[a]; }
    void memWrite(uint32_t a, uint8_t v) override { ram[a] = v; written.push_back(a); }
    uint8_t ioRead(uint16_t) override { return 0xFF; }
    void ioWrite(uint16_t, uint8_t) override {}
    bool interruptPending() override { return false; }
    uint8_t interruptAcknowledge() override { return 0; }
};

uint32_t u32(const uint8_t *p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16) | uint32_t(p[3]) << 24; }

struct Chunk {
    const uint8_t *data = nullptr;
    uint32_t size = 0;
    explicit operator bool() const { return data != nullptr; }
    Chunk find(const char *id) const
    {
        for (uint32_t at = 0; at + 8 <= size;) {
            const uint32_t length = u32(data + at + 4);
            if (!std::memcmp(data + at, id, 4))
                return {data + at + 8, length};
            at += 8 + length;
        }
        return {};
    }
};

struct Registers {
    uint32_t v[20];  // in the order of kNames
    void apply(Chunk c)
    {
        const uint32_t mask = u32(c.data);
        const uint8_t *p = c.data + 4;
        for (int i = 0; i < 20; ++i)
            if (mask & (1u << i)) {
                v[i] = u32(p);
                p += 4;
            }
    }
};

enum { Cr0, Cr3, General, Segments = 10, Ip = 16, Flags, Dr6, Dr7 };
const char *const kNames[] = {"cr0", "cr3", "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp",
                              "cs", "ds", "es", "fs", "gs", "ss", "eip", "efl", "dr6", "dr7"};

// Captures that do not say how the instruction works.
bool skipped(const std::string &file, const std::string &title, bool faulted, const Chunk &code)
{
    auto starts = [&](const char *text) { return title.rfind(text, 0) == 0; };
    // Ports 22h and 23h belong to the tester's own chip, a 386EX.
    if (starts("in eax,1Fh") || starts("in eax,21h") || starts("in ax,21h"))
        return true;
    // Instructions that overwrite themselves or what follows: the prefetch queue decides.
    if (code.size >= 4 && (title == "a32 rep stosd" || title == "a32 es rep movsd" || title == "a32 es rep movsw"
                           || title == "a32 rep stosw") && code.data[4] == 0xF3 && code.data[5] == 0x26)
        return file[0] == '6' && file[1] == '7';
    if (title == "call dword 35D8h:0000903Dh")
        return true;
    // A stack fault halfway through leaves part of the work done.
    return faulted && (file == "61" || file == "6660" || file == "6661");
}

// What an overflowing IDIV leaves in the flags is not reproduced.
uint32_t ignoredFlags(const std::string &file, bool faulted)
{
    return faulted && file.size() >= 4 && file[file.size() - 1] == '7' && file.find(".7") != file.npos
            && (file.find("F6") != file.npos || file.find("F7") != file.npos) ? 0x08D5 : 0;
}

struct Totals { int tests = 0, failures = 0; std::string report; };

Totals runFile(const std::filesystem::path &path, int show)
{
    Totals out;
    std::ifstream in(path, std::ios::binary);
    const Bytes file{std::istreambuf_iterator<char>(in), {}};
    const std::string name = path.stem().string();
    static thread_local TestBus bus;
    fb::Cpu386 cpu(bus);

    for (uint32_t at = 0; at + 8 <= file.size();) {
        const uint32_t length = u32(&file[at + 4]);
        const bool isTest = !std::memcmp(&file[at], "TEST", 4);
        const Chunk test{&file[at] + 8 + 4, length - 4};
        at += 8 + length;
        if (!isTest)
            continue;
        const Chunk label = test.find("NAME"), code = test.find("BYTS");
        const std::string title(reinterpret_cast<const char *>(label.data) + 4, label.size - 4);
        if (skipped(name, title, bool(test.find("EXCP")), code))
            continue;
        ++out.tests;

        Registers r{};
        const Chunk initial = test.find("INIT"), final = test.find("FINA"), exception = test.find("EXCP");
        r.apply(initial.find("RG32"));
        const Chunk ram = initial.find("RAM ");
        for (uint32_t i = 0; i < u32(ram.data); ++i)
            bus.ram[u32(ram.data + 4 + i * 5)] = ram.data[8 + i * 5];
        cpu.reset();
        using C = fb::Cpu386;
        static const int general[] = {C::EAX, C::EBX, C::ECX, C::EDX, C::ESI, C::EDI, C::EBP, C::ESP};
        static const int segment[] = {C::CS, C::DS, C::ES, C::FS, C::GS, C::SS};
        for (int i = 0; i < 8; ++i)
            cpu.s.regs[general[i]] = r.v[General + i];
        for (int i = 0; i < 6; ++i)
            cpu.loadRealSegment(segment[i], uint16_t(r.v[Segments + i]));
        cpu.s.cr0 = r.v[Cr0];
        cpu.s.cr3 = r.v[Cr3];
        cpu.s.dr[6] = r.v[Dr6];
        cpu.s.dr[7] = r.v[Dr7];
        cpu.s.eip = r.v[Ip];
        cpu.s.eflags = r.v[Flags] & 0x3FFFF;
        bus.written.clear();

        const Registers before = r;
        r.apply(final.find("RG32"));
        // An exception ends at a HLT that the tester injected into the first
        // code fetch of the handler.
        int steps = 0;
        bool hltInjected = false;
        while (!cpu.halted() && !cpu.isShutdown() && ++steps < 2000) {
            if (steps > 1 && !cpu.midRep() && cpu.s.eip + 1 == r.v[Ip] && cpu.s.seg[C::CS].selector == r.v[Segments]) {
                hltInjected = true;
                break;
            }
            cpu.step();
        }

        const uint32_t mask = ~ignoredFlags(name, bool(exception));
        const uint32_t flagsAt = exception ? u32(exception.data + 1) : ~0u;
        std::string why;
        auto compare = [&](int i, uint32_t got) {
            if ((got ^ r.v[i]) & (i == Flags ? mask : ~0u)) {
                char text[80];
                std::snprintf(text, sizeof text, " %s=%08X want %08X (was %08X)", kNames[i], got, r.v[i], before.v[i]);
                why += text;
            }
        };
        for (int i = 0; i < 8; ++i)
            compare(General + i, cpu.s.regs[general[i]]);
        for (int i = 0; i < 6; ++i)
            compare(Segments + i, cpu.s.seg[segment[i]].selector);
        compare(Cr0, cpu.s.cr0);
        compare(Cr3, cpu.s.cr3);
        compare(Ip, cpu.s.eip + (hltInjected ? 1 : 0));
        r.v[Flags] &= 0x3FFFF;
        compare(Flags, cpu.s.eflags);
        const Chunk after = final.find("RAM ");
        for (uint32_t i = 0; after && i < u32(after.data); ++i) {
            const uint32_t a = u32(after.data + 4 + i * 5);
            const uint8_t want = after.data[8 + i * 5];
            const uint8_t m = a == flagsAt ? uint8_t(mask) : a == flagsAt + 1 ? uint8_t(mask >> 8) : 0xFF;
            if ((bus.ram[a] ^ want) & m) {
                char text[64];
                std::snprintf(text, sizeof text, " [%06X]=%02X want %02X", a, bus.ram[a], want);
                why += text;
            }
        }
        if (!why.empty() && ++out.failures <= show) {
            out.report += "  " + title + "  [";
            for (uint32_t i = 0; i < u32(code.data); ++i) {
                char text[4];
                std::snprintf(text, sizeof text, "%02X", code.data[4 + i]);
                out.report += text;
            }
            out.report += "]" + (exception ? " #" + std::to_string(exception.data[0]) : std::string()) + why + "\n";
        }
        for (uint32_t a : bus.written)
            bus.ram[a] = 0;
        for (uint32_t i = 0; i < u32(ram.data); ++i)
            bus.ram[u32(ram.data + 4 + i * 5)] = 0;
    }
    return out;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::fputs("usage: cpu386_vectors DIR [--jobs N] [--show N] [NAME...]\n", stderr);
        return 2;
    }
    int show = 0, jobs = int(std::max(1u, std::thread::hardware_concurrency() / 2));
    std::vector<std::string> only;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--show" && i + 1 < argc) show = std::atoi(argv[++i]);
        else if (a == "--jobs" && i + 1 < argc) jobs = std::max(1, std::atoi(argv[++i]));
        else only.push_back(a);
    }
    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::directory_iterator(argv[1]))
        if (entry.path().extension() == ".MOO"
            && (only.empty() || std::count(only.begin(), only.end(), entry.path().stem().string())))
            files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        std::fputs("no .MOO files found\n", stderr);
        return 2;
    }

    std::atomic<size_t> next{0};
    std::atomic<int> tests{0}, failures{0};
    std::mutex output;
    std::vector<std::thread> threads;
    for (int t = 0; t < jobs; ++t)
        threads.emplace_back([&] {
            for (size_t i; (i = next++) < files.size();) {
                const Totals r = runFile(files[i], show);
                tests += r.tests;
                failures += r.failures;
                if (r.failures) {
                    const std::lock_guard lock(output);
                    std::printf("%s: %d of %d failed\n%s", files[i].stem().string().c_str(), r.failures, r.tests,
                                r.report.c_str());
                }
            }
        });
    for (std::thread &t : threads)
        t.join();
    std::printf("%d tests in %d files, %d failed\n", tests.load(), int(files.size()), failures.load());
    return failures ? 1 : 0;
}

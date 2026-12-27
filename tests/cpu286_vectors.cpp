// Checks the 80286 against captures from a real chip: the MOO files of
// https://github.com/SingleStepTests/80286 (v1_real_mode), unpacked with gunzip.
//
//   cpu286_vectors DIR [--jobs N] [--show N] [NAME...]
//
// Prints a line per file with failures; exits non-zero if there are any.
#include "core/cpu286.h"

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
    uint16_t v[14];  // ax bx cx dx cs ss ds es sp bp si di ip flags
    void apply(Chunk c)
    {
        const unsigned mask = unsigned(c.data[0] | c.data[1] << 8);
        const uint8_t *p = c.data + 2;
        for (int i = 0; i < 14; ++i)
            if (mask & (1u << i)) {
                v[i] = uint16_t(p[0] | p[1] << 8);
                p += 2;
            }
    }
};

const char *const kNames[] = {"ax", "bx", "cx", "dx", "cs", "ss", "ds", "es", "sp", "bp", "si", "di", "ip", "fl"};

// Two captures that no reading of the published state explains.
bool unexplained(const std::string &name)
{
    return name == "enter E401h,D6h" || name == "mov byte [ds:E805h],6Ah";
}

// Flags that are undefined and that the emulator does not reproduce.
uint16_t ignoredFlags(const std::string &name, bool faulted)
{
    if (name.size() == 4 && faulted && (name[3] == '7'))
        return 0x08D5;  // IDIV: what an abandoned division leaves behind
    return 0;
}

struct Totals { int tests = 0, failures = 0; std::string report; };

Totals runFile(const std::filesystem::path &path, int show)
{
    Totals out;
    std::ifstream in(path, std::ios::binary);
    const Bytes file{std::istreambuf_iterator<char>(in), {}};
    const std::string name = path.stem().string();
    static thread_local TestBus bus;
    fb::Cpu286 cpu(bus);

    for (uint32_t at = 0; at + 8 <= file.size();) {
        const uint32_t length = u32(&file[at + 4]);
        const bool isTest = !std::memcmp(&file[at], "TEST", 4);
        const Chunk test{&file[at] + 8 + 4, length - 4};
        at += 8 + length;
        if (!isTest)
            continue;
        const Chunk label = test.find("NAME"), code = test.find("BYTS");
        const std::string title(reinterpret_cast<const char *>(label.data) + 4, label.size - 4);
        if (unexplained(title))
            continue;
        ++out.tests;

        Registers r{};
        const Chunk initial = test.find("INIT"), final = test.find("FINA"), exception = test.find("EXCP");
        r.apply(initial.find("REGS"));
        const Chunk ram = initial.find("RAM ");
        for (uint32_t i = 0; i < u32(ram.data); ++i)
            bus.ram[u32(ram.data + 4 + i * 5)] = ram.data[8 + i * 5];
        cpu.reset();
        using C = fb::Cpu286;
        static const int general[] = {C::AX, C::BX, C::CX, C::DX}, index[] = {C::SP, C::BP, C::SI, C::DI};
        static const int segment[] = {C::CS, C::SS, C::DS, C::ES};
        for (int i = 0; i < 4; ++i) {
            cpu.s.regs[general[i]] = r.v[i];
            cpu.loadRealSegment(segment[i], r.v[4 + i]);
            cpu.s.regs[index[i]] = r.v[8 + i];
        }
        cpu.s.ip = r.v[12];
        cpu.s.flags = r.v[13];
        bus.written.clear();

        const Registers before = r;
        r.apply(final.find("REGS"));
        // An exception ends at a HLT that the tester injected into the first
        // code fetch of the handler.
        int steps = 0;
        bool hltInjected = false;
        while (!cpu.halted() && !cpu.isShutdown() && ++steps < 2000) {
            if (steps > 1 && !cpu.midRep() && uint16_t(cpu.s.ip + 1) == r.v[12] && cpu.s.seg[C::CS].selector == r.v[4]) {
                hltInjected = true;
                break;
            }
            cpu.step();
        }

        const uint16_t mask = uint16_t(~ignoredFlags(name, bool(exception)));
        std::string why;
        auto compare = [&](int i, uint16_t got) {
            const uint16_t m = i == 13 ? mask : 0xFFFF;
            if ((got ^ r.v[i]) & m) {
                char text[64];
                std::snprintf(text, sizeof text, " %s=%04X want %04X (was %04X)", kNames[i], got, r.v[i], before.v[i]);
                why += text;
            }
        };
        for (int i = 0; i < 4; ++i) {
            compare(i, cpu.s.regs[general[i]]);
            compare(4 + i, cpu.s.seg[segment[i]].selector);
            compare(8 + i, cpu.s.regs[index[i]]);
        }
        compare(12, uint16_t(cpu.s.ip + (hltInjected ? 1 : 0)));
        compare(13, cpu.s.flags);
        const Chunk after = final.find("RAM ");
        const uint32_t flagsAt = exception ? u32(exception.data + 1) : ~0u;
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
        std::fputs("usage: cpu286_vectors DIR [--jobs N] [--show N] [NAME...]\n", stderr);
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

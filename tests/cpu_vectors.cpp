// Runs hardware-captured 8088 test vectors (see convert_vectors.py).
//   cpu_vectors <vectors.bin> [-t]     -t also prints average clock counts
#include "core/cpu8088.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

struct FlatBus : fb::CpuBus {
    std::vector<uint8_t> mem = std::vector<uint8_t>(1 << 20, 0x90);
    uint8_t memRead(uint32_t a) override { return mem[a]; }
    void memWrite(uint32_t a, uint8_t v) override { mem[a] = v; }
    uint8_t ioRead(uint16_t) override { return 0xFF; }  // floating bus on the test rig
    void ioWrite(uint16_t, uint8_t) override {}
    bool interruptPending() override { return false; }
    uint8_t interruptAcknowledge() override { return 0; }
};

struct Reader {
    const std::vector<char> &data;
    size_t pos = 0;
    template <typename T> T get()
    {
        T v{};
        if (pos + sizeof v > data.size()) {
            std::fprintf(stderr, "vector file is truncated\n");
            std::exit(2);
        }
        std::memcpy(&v, &data[pos], sizeof v);
        pos += sizeof v;
        return v;
    }
};

const char *const kRegNames[] = {"ax", "cx", "dx", "bx", "sp", "bp", "si",
                                 "di", "es", "cs", "ss", "ds", "ip", "flags"};

} // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: cpu_vectors <vectors.bin> [-t]\n");
        return 2;
    }
    const bool timing = argc > 2 && std::string(argv[2]) == "-t";
    std::ifstream in(argv[1], std::ios::binary);
    const std::vector<char> data{std::istreambuf_iterator<char>(in), {}};
    Reader r{data};
    if (data.size() < 8 || r.get<uint32_t>() != 0x38384246) {
        std::fprintf(stderr, "not a vector file\n");
        return 2;
    }

    FlatBus bus;
    fb::Cpu8088 cpu(bus);
    long total = 0, failed = 0, realClocks = 0, ourClocks = 0;
    int badOpcodes = 0;

    for (uint32_t op = r.get<uint32_t>(); op; --op) {
        char name[9] = {};
        for (int i = 0; i < 8; ++i)
            name[i] = r.get<char>();
        const uint16_t mask = r.get<uint16_t>();
        const uint32_t count = r.get<uint32_t>();
        long bad = 0, real = 0, ours = 0;
        std::string firstFailure;

        for (uint32_t t = 0; t < count; ++t) {
            uint16_t init[14], want[14];
            for (uint16_t &v : init) v = r.get<uint16_t>();
            for (uint16_t &v : want) v = r.get<uint16_t>();
            real += r.get<uint16_t>();
            std::vector<uint32_t> touched;
            for (int n = r.get<uint16_t>(); n; --n) {
                const uint32_t a = r.get<uint32_t>();
                bus.mem[a] = r.get<uint8_t>();
                touched.push_back(a);
            }
            cpu.reset();
            for (int i = 0; i < 8; ++i) cpu.regs[i] = init[i];
            for (int i = 0; i < 4; ++i) cpu.sregs[i] = init[8 + i];
            cpu.ip = init[12];
            cpu.setFlags(uint16_t(init[13] & ~fb::Cpu8088::TF));
            cpu.fillPrefetchQueue();

            do
                ours += cpu.step();
            while (cpu.midRep());

            std::string diff;
            char buf[96];
            uint16_t got[14];
            for (int i = 0; i < 8; ++i) got[i] = cpu.regs[i];
            for (int i = 0; i < 4; ++i) got[8 + i] = cpu.sregs[i];
            got[12] = cpu.ip;
            got[13] = cpu.flags();
            for (int i = 0; i < 14; ++i) {
                const uint16_t m = i == 13 ? mask : 0xFFFF;
                if ((got[i] & m) != (want[i] & m)) {
                    std::snprintf(buf, sizeof buf, " %s=%04X want %04X (was %04X)", kRegNames[i],
                                  got[i], want[i], init[i]);
                    diff += buf;
                }
            }
            // Flags pushed by a divide exception carry the undefined bits too.
            const uint32_t pushed = ((uint32_t(want[10]) << 4) + want[4] + 4) & 0xFFFFF;
            const bool exception = want[4] == uint16_t(init[4] - 6);
            for (int n = r.get<uint16_t>(); n; --n) {
                const uint32_t a = r.get<uint32_t>();
                const uint8_t v = r.get<uint8_t>();
                uint8_t m = 0xFF;
                if (exception && a == pushed) m = uint8_t(mask);
                if (exception && a == pushed + 1) m = uint8_t(mask >> 8);
                if ((bus.mem[a] & m) != (v & m)) {
                    std::snprintf(buf, sizeof buf, " [%05X]=%02X want %02X", a, bus.mem[a], v);
                    diff += buf;
                }
                touched.push_back(a);
            }
            for (uint32_t a : touched) bus.mem[a] = 0x90;
            if (!diff.empty()) {
                ++bad;
                if (firstFailure.empty())
                    firstFailure = "#" + std::to_string(t) + diff;
            }
        }
        total += count;
        failed += bad;
        realClocks += real;
        ourClocks += ours;
        if (bad) {
            ++badOpcodes;
            std::printf("%-6s %5ld/%u failed  %s\n", name, bad, count, firstFailure.c_str());
        }
        if (timing && count)
            std::printf("%-6s clocks: real %6.1f  ours %6.1f\n", name, double(real) / count,
                        double(ours) / count);
    }
    std::printf("%ld vectors, %ld failed in %d opcodes; clocks vs hardware %.3f\n", total, failed,
                badOpcodes, realClocks ? double(ourClocks) / double(realClocks) : 0.0);
    return failed ? 1 : 0;
}

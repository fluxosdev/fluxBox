// Runs a machine without a window, driven by a small script. Used by the tests.
//
//   fluxbox-headless --roms DIR [options] action...
//
// Options: --pc | --xt | --clone, --bios KEY, --ram KB, --mda | --cga, --drives N,
//          --fda FILE, --fdb FILE, --protect, --hd0 FILE, --hd1 FILE
// Actions, run in order:
//   wait=SECONDS          emulate for that long
//   until=TEXT[@SECONDS]  run until TEXT is on screen; fail after SECONDS (60)
//   type=TEXT             type TEXT; \n is Enter, \e is Esc, \pN is F-key N (1-9)
//   expect-ram=KB         check the BIOS's memory size word (0040:0013)
//   expect-disks=N        check the BIOS's hard disk count (0040:0075)
//   text                  print the text screen
//   ppm=FILE              save the display as a PPM image
//   fda=FILE              swap the disk in drive A
//   eject                 empty drive A
//   ctrl-alt-del          warm reboot
//   reset                 power cycle
#include "core/ascii_keys.h"
#include "core/machine.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {

[[noreturn]] void fail(const std::string &message)
{
    std::fprintf(stderr, "%s\n", message.c_str());
    std::exit(1);
}

std::string screenText(const fb::Machine &m)
{
    std::string out;
    for (const auto &row : m.video().textScreen()) {
        std::string line;
        for (uint8_t c : row)
            line += c >= 32 && c < 127 ? char(c) : c == 0 || c == 255 ? ' ' : '#';
        line.erase(line.find_last_not_of(' ') + 1);
        out += line + "\n";
    }
    while (out.size() > 1 && out[out.size() - 2] == '\n')
        out.pop_back();
    return out;
}

void runSeconds(fb::Machine &m, double s) { m.run(int64_t(s * fb::Machine::kClockHz)); }

void tap(fb::Machine &m, uint8_t code, bool shift = false)
{
    if (shift) m.key(0x2A, true);
    m.key(code, true);
    runSeconds(m, 0.03);
    m.key(code, false);
    if (shift) m.key(0x2A, false);
    runSeconds(m, 0.05);
}

void typeText(fb::Machine &m, const std::string &text)
{
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            const char next = text[i + 1];
            if (next == 'n' || next == 'e') {
                c = next == 'n' ? '\n' : '\x1b';
                ++i;
            } else if (next == 'p' && i + 2 < text.size()) {
                tap(m, uint8_t(0x3B + text[i + 2] - '1'));
                i += 2;
                continue;
            }
        }
        const fb::AsciiKey k = fb::asciiKey(c);
        if (k.scancode)
            tap(m, k.scancode, k.shift);
    }
}

void savePpm(const fb::Machine &m, const std::string &file, bool mono)
{
    static const uint8_t rgbi[16][3] = {
        {0, 0, 0}, {0, 0, 170}, {0, 170, 0}, {0, 170, 170}, {170, 0, 0}, {170, 0, 170},
        {170, 85, 0}, {170, 170, 170}, {85, 85, 85}, {85, 85, 255}, {85, 255, 85},
        {85, 255, 255}, {255, 85, 85}, {255, 85, 255}, {255, 255, 85}, {255, 255, 255}};
    static const uint8_t green[3][3] = {{0, 0, 0}, {0, 170, 0}, {85, 255, 85}};
    const fb::Frame &f = m.video().frame();
    std::ofstream out(file, std::ios::binary);
    out << "P6\n" << f.width << " " << f.height << "\n255\n";
    for (uint8_t p : f.pixels)
        out.write(reinterpret_cast<const char *>(mono ? green[p % 3] : rgbi[p & 15]), 3);
}

} // namespace

int main(int argc, char **argv)
{
    fb::MachineConfig config;
    bool protect = false, drivesSet = false, biosSet = false;
    int i = 1;
    for (; i < argc && std::string(argv[i]).rfind("--", 0) == 0; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) fail(a + " needs a value");
            return argv[++i];
        };
        if (a == "--pc") config.machine = fb::MachineType::Pc5150;
        else if (a == "--xt") config.machine = fb::MachineType::Xt5160;
        else if (a == "--clone") config.machine = fb::MachineType::XtClone;
        else if (a == "--mda") config.video = fb::VideoType::Mda;
        else if (a == "--cga") config.video = fb::VideoType::Cga;
        else if (a == "--ram") config.ramKb = std::atoi(value().c_str());
        else if (a == "--drives") { config.floppyDrives = std::atoi(value().c_str()); drivesSet = true; }
        else if (a == "--protect") protect = true;
        else if (a == "--roms") config.romDirectory = value();
        else if (a == "--fda") config.floppies[0].image = value();
        else if (a == "--fdb") config.floppies[1].image = value();
        else if (a == "--hd0") config.hardDisks[0].image = value();
        else if (a == "--hd1") config.hardDisks[1].image = value();
        else if (a == "--bios") {
            const std::string key = value();
            for (const fb::BiosInfo &b : fb::biosList())
                if (key == b.key) { config.bios = b.version; biosSet = true; }
            if (!biosSet) fail("unknown BIOS " + key);
        } else fail("unknown option " + a);
    }
    if (!biosSet) config.bios = fb::defaultBios(config.machine);
    if (!drivesSet && !config.floppies[1].image.empty()) config.floppyDrives = 2;
    for (fb::FloppyConfig &f : config.floppies) f.writeProtect = protect;

    for (const fb::ConfigIssue &issue : fb::validate(config)) {
        std::fprintf(stderr, "%s: %s\n", issue.fatal ? "error" : "warning", issue.message.c_str());
        if (issue.fatal) return 1;
    }
    fb::RomLibrary library;
    library.scan(config.romDirectory);
    fb::SystemRoms roms = fb::selectRoms(library, config);
    for (const std::string &m : roms.missing) std::fprintf(stderr, "missing ROM: %s\n", m.c_str());
    for (const std::string &m : roms.warnings) std::fprintf(stderr, "warning: %s\n", m.c_str());
    if (!roms.ok()) return 1;

    fb::Machine m(config, std::move(roms));
    for (const std::string &e : m.diskErrors()) fail(e);

    for (; i < argc; ++i) {
        const std::string a = argv[i];
        const size_t eq = a.find('=');
        const std::string verb = a.substr(0, eq), arg = eq == std::string::npos ? "" : a.substr(eq + 1);
        if (verb == "wait") {
            runSeconds(m, std::atof(arg.c_str()));
        } else if (verb == "until") {
            const size_t at = arg.rfind('@');
            const std::string text = arg.substr(0, at);
            const double limit = at == std::string::npos ? 60 : std::atof(arg.c_str() + at + 1);
            const int64_t start = m.clock();
            while (screenText(m).find(text) == std::string::npos) {
                if (double(m.clock() - start) / fb::Machine::kClockHz > limit) {
                    std::printf("%s", screenText(m).c_str());
                    std::printf("CS:IP %04X:%04X\n", m.cpu().sregs[fb::Cpu8088::CS], m.cpu().ip);
                    fail("FAILED: \"" + text + "\" did not appear");
                }
                runSeconds(m, 0.1);
            }
            std::printf("[%6.1fs] saw \"%s\"\n", double(m.clock()) / fb::Machine::kClockHz, text.c_str());
        } else if (verb == "type") {
            typeText(m, arg);
        } else if (verb == "expect-ram" || verb == "expect-disks") {
            const bool ram = verb == "expect-ram";
            const int got = ram ? m.peek(0x413) | m.peek(0x414) << 8 : m.peek(0x475);
            if (got != std::atoi(arg.c_str()))
                fail("FAILED: " + a + ", got " + std::to_string(got));
            std::printf("%s ok\n", a.c_str());
        } else if (verb == "text") {
            std::printf("%s", screenText(m).c_str());
        } else if (verb == "ppm") {
            savePpm(m, arg, config.video == fb::VideoType::Mda);
        } else if (verb == "fda") {
            std::string error;
            if (!m.insertFloppy(0, arg, protect, error)) fail(error);
        } else if (verb == "eject") {
            m.ejectFloppy(0);
        } else if (verb == "ctrl-alt-del") {
            for (uint8_t code : {0x1D, 0x38, 0x53}) m.key(code, true);
            runSeconds(m, 0.1);
            for (uint8_t code : {0x53, 0x38, 0x1D}) m.key(code, false);
        } else if (verb == "reset") {
            m.reset();
        } else {
            fail("unknown action " + a);
        }
    }
    return 0;
}

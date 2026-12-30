// Runs a machine without a window, driven by a small script. Used by the tests.
//
//   fluxbox-headless --roms DIR [options] action...
//
// Options: --pc | --xt | --clone | --at | --286 | --386 | --486, --bios KEY | --bios-file FILE, --mhz N, --ram KB,
//          --mda | --cga | --ega | --vga, --video-bios FILE, --drives N, --fda FILE, --fdb FILE, --protect,
//          --drive-type 360|720|1200|1440 (both drives), --hd0 FILE, --hd1 FILE,
//          --cd FILE|none (a CD-ROM drive, and what is in it),
//          --fpu (8087, 80287, 80387 or an 80486DX), --recompiler (for the 80386 and 80486), --mouse 1|2, --ps2-mouse,
//          --serial 1|2 (nothing attached), --record 1|2=FILE, --sb PORT,IRQ (a Sound Blaster, such as 220,7),
//          --net PORT,IRQ (a network card, such as 300,10, with access to the host's network), --cmos FILE
// Actions, run in order:
//   wait=SECONDS          emulate for that long
//   until=TEXT[@SECONDS]  run until TEXT is on screen; fail after SECONDS (60)
//   type=TEXT             type TEXT; \n is Enter, \e is Esc, \pN is F-key N (1-9)
//   expect-ram=KB         check the BIOS's memory size word (0040:0013)
//   expect-disks=N        check the BIOS's hard disk count (0040:0075)
//   expect-fpu=0|1        check the coprocessor bit of the BIOS's equipment word (0040:0010)
//   expect-post=HH         check the last value an AT BIOS wrote to port 80h
//   mouse=DX,DY[,BUTTONS] move the mouse
//   key=HEX               press and release a key by its scancode, plus 100 for the extended ones
//   expect-sound          fail if the last second was silent
//   text                  print the text screen
//   ppm=FILE              save the display as a PPM image
//   fda=FILE              swap the disk in drive A
//   eject                 empty drive A
//   cd=FILE               put another disc into the CD-ROM drive
//   eject-cd              empty it
//   ctrl-alt-del          warm reboot
//   reset                 power cycle
#include "core/ascii_keys.h"
#include "core/machine.h"

#include <algorithm>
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

void tap(fb::Machine &m, uint16_t code, bool shift = false)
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

void savePpm(const fb::Machine &m, const std::string &file, fb::VideoType type)
{
    static const uint8_t rgbi[16][3] = {
        {0, 0, 0}, {0, 0, 170}, {0, 170, 0}, {0, 170, 170}, {170, 0, 0}, {170, 0, 170},
        {170, 85, 0}, {170, 170, 170}, {85, 85, 85}, {85, 85, 255}, {85, 255, 85},
        {85, 255, 255}, {255, 85, 85}, {255, 85, 255}, {255, 255, 85}, {255, 255, 255}};
    static const uint8_t green[3][3] = {{0, 0, 0}, {0, 170, 0}, {85, 255, 85}};
    static const uint8_t level[4] = {0, 85, 170, 255};
    const fb::Frame &f = m.video().frame();
    std::ofstream out(file, std::ios::binary);
    out << "P6\n" << f.width << " " << f.height << "\n255\n";
    for (uint32_t p : f.rgb)
        out.put(char(p >> 16)).put(char(p >> 8)).put(char(p));
    for (uint8_t p : f.pixels) {
        uint8_t ega[3];
        for (int c = 0; c < 3; ++c)
            ega[c] = level[(p >> (2 - c) & 1) * 2 + (p >> (5 - c) & 1)];
        out.write(reinterpret_cast<const char *>(type == fb::VideoType::Mda   ? green[p % 3]
                                                 : type == fb::VideoType::Cga ? rgbi[p & 15]
                                                                              : ega), 3);
    }
}

} // namespace

int main(int argc, char **argv)
{
    fb::MachineConfig config;
    bool protect = false, drivesSet = false, biosSet = false, ramSet = false;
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
        else if (a == "--at") config.machine = fb::MachineType::At5170;
        else if (a == "--286") config.machine = fb::MachineType::Generic286;
        else if (a == "--386") config.machine = fb::MachineType::Generic386;
        else if (a == "--486") config.machine = fb::MachineType::Generic486;
        else if (a == "--bios-file") config.customBios = value();
        else if (a == "--video-bios") config.customVideoBios = value();
        else if (a == "--mhz") config.cpuMhz = std::atoi(value().c_str());
        else if (a == "--fpu") config.fpu = true;
        else if (a == "--recompiler") config.recompiler = true;
        else if (a == "--ps2-mouse") config.ps2Mouse = true;
        else if (a == "--sb") {
            unsigned port = 0;
            if (std::sscanf(value().c_str(), "%x,%d", &port, &config.soundBlaster.irq) != 2) fail(a + " needs PORT,IRQ");
            config.soundBlaster.port = int(port);
            config.soundBlaster.fitted = true;
        }
        else if (a == "--net") {
            unsigned port = 0;
            if (std::sscanf(value().c_str(), "%x,%d", &port, &config.network.irq) != 2) fail(a + " needs PORT,IRQ");
            config.network.port = int(port);
            config.network.fitted = true;
        }
        else if (a == "--ega") config.video = fb::VideoType::Ega;
        else if (a == "--vga") config.video = fb::VideoType::Vga;
        else if (a == "--cmos") config.cmosFile = value();
        else if (a == "--drive-type") {
            const std::string kb = value();
            for (fb::FloppyConfig &f : config.floppies)
                f.type = kb == "360" ? fb::FloppyType::K360 : kb == "720" ? fb::FloppyType::K720
                         : kb == "1440" ? fb::FloppyType::M1_44 : fb::FloppyType::M1_2;
        }
        else if (a == "--mouse" || a == "--serial" || a == "--record") {
            const std::string v = value();
            if (v[0] != '1' && v[0] != '2') fail(a + " needs port 1 or 2");
            fb::SerialConfig &s = config.serial[size_t(v[0] - '1')];
            s.type = a == "--mouse" ? fb::SerialType::Mouse : a == "--serial" ? fb::SerialType::Open : fb::SerialType::File;
            if (v.size() > 2) s.file = v.substr(2);
        }
        else if (a == "--mda") config.video = fb::VideoType::Mda;
        else if (a == "--cga") config.video = fb::VideoType::Cga;
        else if (a == "--ram") { config.ramKb = std::atoi(value().c_str()); ramSet = true; }
        else if (a == "--drives") { config.floppyDrives = std::atoi(value().c_str()); drivesSet = true; }
        else if (a == "--protect") protect = true;
        else if (a == "--roms") config.romDirectory = value();
        else if (a == "--fda") config.floppies[0].image = value();
        else if (a == "--fdb") config.floppies[1].image = value();
        else if (a == "--hd0") config.hardDisks[0].image = value();
        else if (a == "--hd1") config.hardDisks[1].image = value();
        else if (a == "--cd") {
            config.cdrom.fitted = true;
            if (const std::string v = value(); v != "none") config.cdrom.image = v;
        }
        else if (a == "--bios") {
            const std::string key = value();
            for (const fb::BiosInfo &b : fb::biosList())
                if (key == b.key) { config.bios = b.version; biosSet = true; }
            if (!biosSet) fail("unknown BIOS " + key);
        } else fail("unknown option " + a);
    }
    if (!biosSet) config.bios = fb::defaultBios(config.machine);
    if (config.isAt() && !ramSet) config.ramKb = config.is32Bit() ? 4096 : 640;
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
                    std::printf("CS:IP %04X:%04X, POST code %02X\n", m.codeSegment(), m.instructionPointer(), m.postCode());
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
        } else if (verb == "expect-fpu") {
            const int got = m.peek(0x410) >> 1 & 1;
            if (got != std::atoi(arg.c_str()))
                fail("FAILED: " + a + ", got " + std::to_string(got));
            std::printf("%s ok\n", a.c_str());
        } else if (verb == "expect-post") {
            if (m.postCode() != std::strtol(arg.c_str(), nullptr, 16)) {
                char got[8];
                std::snprintf(got, sizeof got, "%02X", m.postCode());
                fail("FAILED: " + a + ", got " + got);
            }
            std::printf("%s ok\n", a.c_str());
        } else if (verb == "mouse") {
            int dx = 0, dy = 0, buttons = 0;
            std::sscanf(arg.c_str(), "%d,%d,%d", &dx, &dy, &buttons);
            m.moveMouse(dx, dy, buttons);
        } else if (verb == "key") {
            tap(m, uint16_t(std::strtoul(arg.c_str(), nullptr, 16)));
        } else if (verb == "expect-sound") {
            m.takeAudio();
            runSeconds(m, 1);
            const std::vector<int16_t> samples = m.takeAudio();
            const auto [low, high] = std::minmax_element(samples.begin(), samples.end());
            if (samples.empty() || *high - *low < 1000) fail("FAILED: it is silent");
            std::printf("sound from %d to %d\n", *low, *high);
        } else if (verb == "text") {
            std::printf("%s", screenText(m).c_str());
        } else if (verb == "ppm") {
            savePpm(m, arg, config.video);
        } else if (verb == "fda") {
            std::string error;
            if (!m.insertFloppy(0, arg, protect, error)) fail(error);
        } else if (verb == "eject") {
            m.ejectFloppy(0);
        } else if (verb == "cd" || verb == "eject-cd") {
            std::string error;
            if (!config.hasCdrom()) fail(a + " needs --cd");
            if (verb == "eject-cd") m.ejectCd();
            else if (!m.insertCd(arg, error)) fail(error);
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

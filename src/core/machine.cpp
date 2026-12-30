#include "machine.h"

#include "ega.h"
#include "slirp_network.h"
#include "vga.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <utility>

namespace fb {

namespace {
constexpr uint32_t kVideoRomBase = 0xC0000;
constexpr uint32_t kFixedDiskRomBase = 0xC8000;
constexpr uint32_t kShadowBase = 0xC8000;
constexpr uint32_t kExtendedBase = 0x100000;
// The Deskpro 386 has 1 MB on its first memory board. The part that adapters and ROM hide
// shows below 16 MB, and its last 128 KB can take the place of the ROM.
constexpr uint32_t kCompaqUpperBase = 0xFA0000;
constexpr uint32_t kCompaqUpperEnd = 0x1000000;
constexpr uint32_t kCompaqRomBase = 0xE0000;
constexpr uint32_t kCompaqRegisters = 0x80C00000;
constexpr size_t kDriveTable = 0x3FF;  // drive types in the 62X0822 ROM
constexpr size_t kDriveEntry = 16;
constexpr size_t kAtDriveTable = 0xE401;  // drive types in an AT BIOS, from type 1
// How far the recompiler may get ahead of the devices, in bus clocks: about 3 microseconds.
constexpr int kBatchClocks = 16;

// What an 80486 says about itself: a DX up to 33 MHz, a DX2 to 66 MHz or a DX4; without a
// coprocessor an SX or SX2.
uint16_t signature486(int mhz, bool fpu)
{
    if (!fpu)
        return mhz < 50 ? 0x0423 : 0x045B;
    return mhz < 50 ? 0x0414 : mhz < 100 ? 0x0435 : 0x0480;
}
} // namespace

Machine::Machine(const MachineConfig &config, SystemRoms roms)
    : config_(config),
      roms_(std::move(roms)),
      at_(config.isAt()),
      cpu32_(config.is32Bit()),
      ram_(size_t(config.ramKb) * 1024, 0),
      baseBytes_(std::min(ram_.size(), size_t(640) * 1024)),
      compaq_(config.hasCompaqBoard()),
      extendedAt_(compaq_ ? size_t(kExtendedBase) : baseBytes_),
      cpu_(*this),
      cpu286_(*this),
      cpu386_(*this),
      fdc_(dma_),
      hdc_(dma_)
{
    if (config_.video == VideoType::Mda)
        video_ = std::make_unique<Mda>(roms_.font);
    else if (config_.video == VideoType::Cga)
        video_ = std::make_unique<Cga>(roms_.font);
    else if (config_.video == VideoType::Ega)
        video_ = std::make_unique<Ega>();
    else
        video_ = std::make_unique<Vga>();
    if (roms_.shadow)
        shadow_.resize(kExtendedBase - kShadowBase);

    dma_.connect([this](uint32_t a) { return busRead(a); },
                 [this](uint32_t a, uint8_t v) { busWrite(a, v); });

    if (config_.is486())
        cpu386_.become486(signature486(config_.clockMhz(), config_.fpu));
    if (config_.fpu) {
        // The AT runs its 80287 at two thirds of the processor's clock.
        fpu_ = cpu32_ ? std::make_unique<Fpu>(config_.is486() ? Fpu::Model::I80486 : Fpu::Model::I80387)
               : at_ ? std::make_unique<Fpu>(Fpu::Model::I80287, 3, 2) : std::make_unique<Fpu>(Fpu::Model::I8087);
        cpu_.attach(fpu_.get());
        cpu286_.attach(fpu_.get());
        cpu386_.attach(fpu_.get());
    }

    if (at_) {
        cpuHz_ = config_.clockMhz() * 1000000;
        cpu286_.setWaitStates(1);
        // Boards for the faster 386s came with a cache.
        cpu386_.setWaitStates(config_.clockMhz() > 20 ? 0 : 1);
        batch_ = int(int64_t(kBatchClocks) * cpuHz_ / kClockHz);
        if (cpu32_ && config_.recompiler) {
            recompiling_ = cpu386_.enableRecompiler();
            if (!recompiling_)
                diskErrors_.push_back("The recompiler does not work on this computer. The processor is interpreted instead.");
        }
        // 8-bit cycles take four extra clocks of an 8 MHz bus, 16-bit ones just one.
        ioWait_ = std::max(4, config_.clockMhz() / 2);
        fdc_.setHighDensity(true);
        // Keyboard not locked, no manufacturing jumper, all planar memory fitted;
        // the display switch says which IBM adapter is the primary one.
        // Compaq's also has lines that are low for a Weitek coprocessor and for an 80387.
        kbc_.setInputPort(uint8_t((config_.video == VideoType::Mda ? 0xF0 : 0xB0)
                                  | (compaq_ ? 0x08 | (config_.fpu ? 0 : 0x04) : 0)));
        kbc_.setEnhancedKeyboard(cpu32_);
        kbc_.setMouse(config_.hasPs2Mouse());
        loadCmos();
    } else {
        setSwitches();
    }

    fdc_.setDriveCount(config_.floppyDrives);
    for (int i = 0; i < config_.floppyDrives; ++i) {
        const FloppyConfig &f = config_.floppies[size_t(i)];
        fdc_.setDriveType(i, config_.floppyType(i));
        std::string error;
        if (!f.image.empty() && !insertFloppy(i, f.image, f.writeProtect, error))
            diskErrors_.push_back(std::string("Floppy ") + char('A' + i) + ": " + error);
    }
    attachSerialPorts();
    if (config_.soundBlaster.fitted)
        sound_ = std::make_unique<SoundBlaster>(dma_);
    if (config_.network.fitted) {
        std::unique_ptr<SlirpNetwork> link;
        if (config_.network.connected) {
            link = std::make_unique<SlirpNetwork>();
            if (!link->ok())
                diskErrors_.push_back("The network does not work on this computer.");
        }
        network_ = std::make_unique<Ne2000>(at_, std::move(link));
    }
    if (config_.hasCdrom()) {
        cdrom_ = std::make_unique<CdromAtapi>();
        std::string error;
        if (!config_.cdrom.image.empty() && !insertCd(config_.cdrom.image, error))
            diskErrors_.push_back("CD-ROM: " + error);
    }
    if (at_)
        attachAtHardDisks();
    else if (config_.hasHardDisk())
        attachHardDisks();
    reset();
}

Machine::~Machine()
{
    if (!at_ || config_.cmosFile.empty())
        return;
    std::ofstream out(config_.cmosFile, std::ios::binary);
    for (int i = 0; i < CmosRtc::kSize; ++i)
        out.put(char(cmos_.byte(i)));
}

// System board DIP switches (a switch in the OFF position reads as 1).
void Machine::setSwitches()
{
    // An EGA has its own switches; the board's say that no IBM planar video exists.
    const int videoBits = config_.video == VideoType::Mda ? 3 : config_.video == VideoType::Cga ? 2 : 0;
    const int driveBits = std::max(0, config_.floppyDrives - 1);
    const int fpuBit = config_.fpu ? 0x02 : 0;
    if (config_.machine == MachineType::Pc5150) {
        const int planarKb = std::min(config_.ramKb, 64);
        const int expansion = (config_.ramKb - planarKb) / 32;
        switches1_ = uint8_t((config_.floppyDrives ? 1 : 0) | fpuBit | (planarKb / 16 - 1) << 2
                             | videoBits << 4 | driveBits << 6);
        switches2_ = uint8_t(expansion);
        return;
    }
    // Planar memory: 64-256 KB on the first board, 256-640 KB on the 1986
    // one. The BIOS finds anything beyond that by itself.
    int bank = std::min(config_.ramKb, 256) / 64 - 1;
    if (config_.customBios.empty() && config_.bios != BiosVersion::Xt1982Nov)
        bank = config_.ramKb >= 640 ? 3 : config_.ramKb >= 576 ? 2 : config_.ramKb >= 512 ? 1 : 0;
    switches1_ = uint8_t(0x01 | fpuBit | bank << 2 | videoBits << 4 | driveBits << 6);
}

// The AT has no DIP switches: its setup program stores the configuration in the
// CMOS memory. fluxBox knows the hardware, so it fills those fields in itself and
// leaves the rest, such as a BIOS's own preferences, as they were.
void Machine::loadCmos()
{
    if (!config_.cmosFile.empty()) {
        std::ifstream in(config_.cmosFile, std::ios::binary);
        std::array<char, CmosRtc::kSize> saved{};
        if (in.read(saved.data(), saved.size()))
            for (int i = 0; i < CmosRtc::kSize; ++i)
                cmos_.setByte(i, uint8_t(saved[size_t(i)]));
    }

    cmos_.setByte(0x0A, 0x26);  // clock running, 1024 Hz periodic rate
    cmos_.setByte(0x0B, 0x02);  // 24-hour BCD time
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    if (const std::tm *t = std::localtime(&now)) {
        cmos_.setTime(t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, t->tm_wday + 1, t->tm_hour, t->tm_min,
                      std::min(t->tm_sec, 59));
        const int century = (t->tm_year + 1900) / 100;
        cmos_.setByte(0x32, uint8_t(century / 10 << 4 | century % 10));
    }
    cmos_.setByte(0x0E, 0);  // no configuration errors
    cmos_.setByte(0x0F, 0);  // a cold start, not a return from protected mode

    auto driveCode = [this](int i) {
        if (i >= config_.floppyDrives)
            return 0;
        switch (config_.floppyType(i)) {
        case FloppyType::K360: return 1;
        case FloppyType::K720: return 3;
        case FloppyType::M1_44: return 4;
        default: return 2;
        }
    };
    cmos_.setByte(0x10, uint8_t(driveCode(0) << 4 | driveCode(1)));
    const int display = config_.video == VideoType::Mda ? 0x30 : config_.video == VideoType::Cga ? 0x20 : 0;
    const int drives = config_.floppyDrives ? 0x01 | (config_.floppyDrives - 1) << 6 : 0;
    cmos_.setByte(0x14, uint8_t(display | drives | (config_.fpu ? 0x02 : 0) | (config_.hasPs2Mouse() ? 0x04 : 0)));

    const int baseKb = int(baseBytes_ / 1024), extendedKb = config_.ramKb - int(extendedAt_ / 1024);
    cmos_.setByte(0x15, uint8_t(baseKb));
    cmos_.setByte(0x16, uint8_t(baseKb >> 8));
    for (int at : {0x17, 0x30}) {
        cmos_.setByte(at, uint8_t(extendedKb));
        cmos_.setByte(at + 1, uint8_t(extendedKb >> 8));
    }
    // Set when the memory expansion option that ends at 640 KB is present.
    cmos_.setByte(0x33, uint8_t((cmos_.byte(0x33) & 0x7F) | (baseKb > 512 ? 0x80 : 0)));
    cmos_.updateChecksum();

    // SeaBIOS as built for emulators: no memory above 16 MB listed apart, translation
    // of large disks by their size, start from the diskette, then the CD and then the hard disk.
    if (roms_.shadow) {
        for (int at : {0x34, 0x35, 0x38, 0x39})
            cmos_.setByte(at, 0);
        cmos_.setByte(0x3D, config_.hasCdrom() ? 0x31 : 0x21);
        if (config_.hasCdrom())
            cmos_.setByte(0x38, 0x20);
        return;
    }

    // Atlas keeps its preferences at 38h-3Dh. Without a valid set it would load
    // defaults over everything, including the drive types above.
    if (!config_.customBios.empty() || !isAtlas(config_.bios))
        return;
    auto sum = [this] {
        unsigned s = 0;
        for (int i = 0x38; i <= 0x3D; ++i)
            s += cmos_.byte(i);
        return s;
    };
    if (cmos_.byte(0x38) != 0xA2 || sum() != unsigned(cmos_.byte(0x3E) << 8 | cmos_.byte(0x3F))) {
        const uint8_t defaults[] = {0xA2, 0x01, 0, 0, 0, 0x41};  // boots from A:, then C:
        for (int i = 0; i < 6; ++i)
            cmos_.setByte(0x38 + i, defaults[i]);
        cmos_.setByte(0x34, cmos_.byte(0x34) | 0x01);  // its board's turbo switch: fast
        cmos_.setByte(0x3E, uint8_t(sum() >> 8));
        cmos_.setByte(0x3F, uint8_t(sum()));
    }
}

void Machine::attachSerialPorts()
{
    for (size_t i = 0; i < uart_.size(); ++i) {
        const SerialConfig &s = config_.serial[i];
        if (s.type == SerialType::Mouse) {
            auto mouse = std::make_unique<SerialMouse>();
            mouse_ = mouse.get();
            uart_[i].attach(std::move(mouse));
        } else if (s.type == SerialType::File) {
            auto file = std::make_unique<SerialFile>(s.file);
            if (!file->isOpen())
                diskErrors_.push_back("COM" + std::to_string(i + 1) + ": the output file cannot be opened.");
            uart_[i].attach(std::move(file));
        }
    }
}

void Machine::attachHardDisks()
{
    // The adapter's switches choose one of four drive types per drive. An
    // image that matches none of them gets a table entry of its own, much as
    // owners of other drives burned a modified ROM.
    Bytes &rom = roms_.fixedDisk;
    auto entry = [&rom](size_t type) { return &rom[kDriveTable + type * kDriveEntry]; };
    std::array<int, HdcXebec::kDrives> type{0, 0};
    std::array<bool, 4> used{};
    std::array<DiskGeometry, HdcXebec::kDrives> custom{};

    for (size_t i = 0; i < config_.hardDisks.size(); ++i) {
        const HardDiskConfig &d = config_.hardDisks[i];
        if (d.image.empty())
            continue;
        DiskGeometry g{0, 0, 17};
        if (d.cylinders && d.heads)
            g = {d.cylinders, d.heads, 17};
        std::string error;
        auto image = DiskImage::openHardDisk(d.image, g, error);
        if (!image) {
            diskErrors_.push_back("Hard disk " + std::to_string(i + 1) + ": " + error);
            continue;
        }
        g = image->geometry();
        type[i] = -1;
        for (size_t t = 0; t < 4; ++t) {
            const uint8_t *e = entry(t);
            if ((e[0] | e[1] << 8) == g.cylinders && e[2] == g.heads) {
                type[i] = int(t);
                used[t] = true;
                break;
            }
        }
        if (type[i] < 0)
            custom[i] = g;
        hdc_.attach(int(i), std::move(image));
    }

    bool patched = false;
    for (size_t i = 0; i < custom.size(); ++i) {
        if (!custom[i].valid())
            continue;
        const size_t slot = size_t(std::find(used.begin(), used.end(), false) - used.begin());
        used[slot] = true;
        type[i] = int(slot);
        uint8_t *e = entry(slot);
        std::copy_n(entry(1), kDriveEntry, e);  // start from the 612-cylinder timings
        e[0] = uint8_t(custom[i].cylinders);
        e[1] = uint8_t(custom[i].cylinders >> 8);
        e[2] = uint8_t(custom[i].heads);
        e[3] = e[0];  // no reduced write current
        e[4] = e[1];
        e[12] = e[0];  // landing zone
        e[13] = e[1];
        patched = true;
    }
    if (patched) {
        uint8_t sum = 0;
        for (size_t i = 0; i + 1 < rom.size(); ++i)
            sum = uint8_t(sum + rom[i]);
        rom.back() = uint8_t(0 - sum);
    }
    hdc_.setSwitches(uint8_t(0xF0 | type[0] << 2 | type[1]));
}


void Machine::attachAtHardDisks()
{
    uint8_t *rom = roms_.segmentF();
    auto entry = [rom](int type) { return rom + kAtDriveTable + size_t(type - 1) * kDriveEntry; };
    auto shape = [&entry](int type) {
        const uint8_t *e = entry(type);
        return DiskGeometry{e[0] | e[1] << 8, e[2], e[14]};
    };
    // Atlas and SeaBIOS ask the drives themselves. Other AT BIOSes have a table of drive
    // types at a fixed address, starting with the PC/XT's 10 MB drive.
    const bool atlas = config_.customBios.empty() && isAtlas(config_.bios);
    const bool table = !atlas && shape(1) == DiskGeometry{306, 4, 17};
    std::array<int, HdcAta::kDrives> type{0, 0};
    std::array<DiskGeometry, HdcAta::kDrives> custom{};

    for (size_t i = 0; i < config_.hardDisks.size(); ++i) {
        const HardDiskConfig &d = config_.hardDisks[i];
        if (d.image.empty())
            continue;
        std::string error;
        DiskGeometry wanted{d.cylinders, d.heads, d.sectors};
        if (wanted.cylinders && wanted.heads && !wanted.sectors)
            wanted.sectors = 17;
        auto image = DiskImage::openHardDisk(d.image, wanted, error);
        if (image && table && image->geometry().cylinders > 1024) {
            error = "This BIOS only handles disks of up to 1024 cylinders. Atlas can use larger ones.";
            image.reset();
        }
        if (!image) {
            diskErrors_.push_back("Hard disk " + std::to_string(i + 1) + ": " + error);
            continue;
        }
        const DiskGeometry g = image->geometry();
        ata_.attach(int(i), std::move(image));
        type[i] = 47;  // the user-defined type of later BIOSes
        if (!table)
            continue;
        // Types above 14 came with the second BIOS; type 15 means "see elsewhere".
        const int last = config_.customBios.empty() && config_.bios == BiosVersion::At1984Jan ? 14 : 47;
        type[i] = 0;
        for (int t = 1; t <= last && !type[i]; ++t) {
            if (t != 15 && !shape(t).valid())
                break;
            if (t != 15 && shape(t) == g)
                type[i] = t;
        }
        if (!type[i])
            custom[i] = g;
    }
    // A drive the table lacks takes over the entry of an unused type.
    for (size_t i = 0; i < custom.size(); ++i) {
        if (!custom[i].valid())
            continue;
        int t = 14;
        while (t == type[0] || t == type[1])
            --t;
        type[i] = t;
        uint8_t *e = entry(t);
        uint8_t before[2] = {}, after[2] = {};
        auto sum = [e](uint8_t (&s)[2]) { for (size_t k = 0; k < kDriveEntry; ++k) s[k & 1] = uint8_t(s[k & 1] + e[k]); };
        sum(before);
        std::fill_n(e, kDriveEntry, uint8_t(0));
        e[0] = e[12] = uint8_t(custom[i].cylinders);  // and the landing zone
        e[1] = e[13] = uint8_t(custom[i].cylinders >> 8);
        e[2] = uint8_t(custom[i].heads);
        e[5] = e[6] = 0xFF;  // no write precompensation
        e[8] = custom[i].heads > 8 ? 0x08 : 0;
        e[14] = uint8_t(custom[i].sectors);
        // Two reserved bytes keep the checksum of each ROM chip right.
        sum(after);
        for (size_t k = 0; k < 2; ++k)
            e[10 + k] = uint8_t(before[k] - after[k]);
    }

    if (atlas)
        return;
    auto nibble = [](int t) { return t > 14 ? 15 : t; };
    cmos_.setByte(0x12, uint8_t(nibble(type[0]) << 4 | nibble(type[1])));
    cmos_.setByte(0x19, uint8_t(type[0] > 14 ? type[0] : 0));
    cmos_.setByte(0x1A, uint8_t(type[1] > 14 ? type[1] : 0));
    cmos_.updateChecksum();
}

void Machine::reset()
{
    // Before the processor, which reads the ROM through them.
    if (!shadow_.empty()) {
        std::fill(shadow_.begin(), shadow_.end(), uint8_t(0));
        std::copy(roms_.system.begin(), roms_.system.end(), shadow_.end() - std::ptrdiff_t(roms_.system.size()));
    }
    compaqRelocation_ = 0xFF;
    compaqSetup_ = 0x40;  // cache on
    port92_ = 0;
    gateOpen_ = false;
    cpu_.reset();
    resetProcessor();
    if (fpu_)
        fpu_->reset();
    fpuInterrupt_ = fpuLatch_ = nmiEnabled_ = false;
    holdBusy(false);
    pic_.reset();
    pic2_.reset();
    pit_.reset(at_);
    if (cpu32_ && !compaq_) {
        // The memory is being refreshed from the start on these boards. SeaBIOS counts on that.
        pit_.write(3, 0x54);
        pit_.write(1, 18);
    }
    dma_.reset();
    dma2_.reset();
    keyboard_.reset();
    kbc_.reset();
    cmos_.reset();
    fdc_.reset();
    hdc_.reset();
    ata_.reset();
    if (cdrom_)
        cdrom_->reset();
    for (Uart8250 &u : uart_)
        u.reset();
    if (sound_)
        sound_->reset();
    if (network_)
        network_->reset();
    video_->reset();
    std::fill(ram_.begin(), ram_.end(), uint8_t(0));
    pages_ = {};
    portB_ = 0;
    ppiControl_ = 0x9B;
    pitPhase_ = waitStates_ = 0;
    cpuPhase_ = 0;
    timer0Out_ = timer1Out_ = refreshToggle_ = false;
    owed_ = videoSeen_ = quiet_ = 0;
    pit_.setGate(2, false);
}

bool Machine::insertFloppy(int drive, const std::filesystem::path &path, bool writeProtect,
                           std::string &error)
{
    auto image = DiskImage::openFloppy(path, writeProtect, error, config_.floppyType(drive));
    if (!image)
        return false;
    fdc_.insert(drive, std::move(image));
    return true;
}

bool Machine::insertCd(const std::filesystem::path &path, std::string &error)
{
    auto disc = CdImage::open(path, error);
    if (!disc)
        return false;
    cdrom_->insert(std::move(disc));
    return true;
}

void Machine::key(uint16_t scancode, bool pressed)
{
    if (at_)
        kbc_.keyEvent(scancode, pressed);
    else
        keyboard_.keyEvent(scancode, pressed);
}

void Machine::moveMouse(int dx, int dy, int buttons)
{
    if (mouse_)
        mouse_->move(dx, dy, buttons);
    else
        kbc_.moveMouse(dx, dy, buttons);
}

// The speaker, the Sound Blaster and the CD-ROM drive make samples at the same rate, but one of
// them may be a sample ahead.
std::vector<int16_t> Machine::takeAudio()
{
    if (!sound_ && !cdrom_)
        return speaker_.take();
    std::vector<std::vector<int16_t> *> parts;
    const auto add = [&parts](std::vector<int16_t> &waiting, const std::vector<int16_t> &more) {
        waiting.insert(waiting.end(), more.begin(), more.end());
        parts.push_back(&waiting);
    };
    add(beeps_, speaker_.take());
    if (sound_)
        add(music_, sound_->take());
    if (cdrom_)
        add(cdMusic_, cdrom_->take());
    size_t size = SIZE_MAX;
    for (const auto *part : parts)
        size = std::min(size, part->size());
    std::vector<int16_t> out(size);
    for (size_t i = 0; i < size; ++i) {
        int sum = 0;
        for (const auto *part : parts)
            sum += (*part)[i];
        out[i] = int16_t(std::clamp(sum, -32768, 32767));
    }
    for (auto *part : parts)
        part->erase(part->begin(), part->begin() + std::ptrdiff_t(size));
    return out;
}

// ---------------------------------------------------------------------------
// Time
// ---------------------------------------------------------------------------

void Machine::resetProcessor()
{
    cpu286_.reset();
    cpu386_.reset();
}

void Machine::holdBusy(bool on)
{
    cpu286_.holdBusy(on);
    cpu386_.holdBusy(on);
}

uint16_t Machine::codeSegment() const
{
    if (cpu32_)
        return cpu386_.s.seg[Cpu386::CS].selector;
    return at_ ? cpu286_.s.seg[Cpu286::CS].selector : cpu_.sregs[Cpu8088::CS];
}

void Machine::run(int64_t clocks)
{
    const int64_t end = clock_ + clocks;
    quiet_ = 0;  // there may be new input
    while (clock_ < end) {
        const bool idle = halted();
        int elapsed, ran;
        if (at_) {
            ran = recompiling_ ? cpu386_.run(batch_) : cpu32_ ? cpu386_.step() : cpu286_.step();
            const int waits = std::exchange(waitStates_, 0), cpuClocks = ran + waits;
            if (fpu_)
                updateFpu(recompiling_ ? waits : cpuClocks);  // the recompiler has ticked it already
            cpuPhase_ += int64_t(cpuClocks) * kClockHz;
            elapsed = 0;
            if (cpuPhase_ >= cpuHz_) {
                if (cpuPhase_ < 2 * int64_t(cpuHz_)) {  // no need for a slow division
                    elapsed = 1;
                    cpuPhase_ -= cpuHz_;
                } else {
                    elapsed = int(cpuPhase_ / cpuHz_);
                    cpuPhase_ -= int64_t(elapsed) * cpuHz_;
                }
            }
            elapsed += dma_.takeStolenClocks();
            // Software leaves protected mode by resetting the processor, either
            // through the keyboard controller or by making it shut down.
            if ((quiet_ == 0 && kbc_.takeCpuReset()) || (cpu32_ ? cpu386_.isShutdown() : cpu286_.isShutdown()))
                resetProcessor();
            if (quiet_ == 0 && a20() != gateOpen_) {  // after a port access
                gateOpen_ = !gateOpen_;
                cpu286_.flushMemory();
                cpu386_.flushTlb();
            }
            if (elapsed == 0)
                continue;
        } else {
            ran = cpu_.step();
            elapsed = ran + std::exchange(waitStates_, 0) + dma_.takeStolenClocks();
            if (fpu_)
                updateFpu(elapsed);
        }
        clock_ += elapsed;
        if (owed_ + elapsed < quiet_) {
            owed_ += elapsed;
            // Without a device's interrupt, a halted processor stays so.
            if (idle && halted() && !pic_.pending())
                skipIdle(recompiling_ ? std::max(batch_, 16) : ran, end);
            continue;
        }
        // Something happens during this instruction. Interrupts and lost bus clocks
        // depend on where instructions end, so its clocks are passed on separately.
        catchUp();
        tickDevices(elapsed, elapsed);
        quiet_ = quietClocks();
    }
    catchUp();
}

// Holds the processor up for a number of bus clocks.
void Machine::wait(int busClocks)
{
    waitStates_ += at_ ? int((int64_t(busClocks) * cpuHz_ + kClockHz / 2) / kClockHz) : busClocks;
}

// Does what the main loop would do with a halted processor, whose steps all take
// `stepClocks`, until just before a device needs attention or the loop ends.
void Machine::skipIdle(int stepClocks, int64_t end)
{
    const int64_t room = std::min<int64_t>(quiet_ - owed_, end - clock_);  // elapsed has to stay below
    if (room <= 1)
        return;
    int64_t steps, elapsed;
    if (at_) {
        const int64_t phase = int64_t(stepClocks) * kClockHz;
        steps = (room * cpuHz_ - 1 - cpuPhase_) / phase;
        cpuPhase_ += steps * phase;
        elapsed = cpuPhase_ / cpuHz_;
        cpuPhase_ -= elapsed * cpuHz_;
        cpu386_.idled(steps * stepClocks);
    } else {
        steps = (room - 1) / stepClocks;
        elapsed = steps * stepClocks;
    }
    if (fpu_)
        updateFpu(int(std::min<int64_t>(steps * stepClocks, INT32_MAX)));
    owed_ += int(elapsed);
    clock_ += elapsed;
}

// For how many bus clocks no device needs attention; see quiet.h.
int Machine::quietClocks() const
{
    int quiet = std::min({at_ ? kbc_.quietClocks() : keyboard_.quietClocks(),
                          at_ ? cmos_.quietClocks() : hdc_.quietClocks(),
                          at_ ? ata_.quietClocks() : kQuiet, fdc_.quietClocks(), video_->quietClocks()});
    for (size_t i = 0; i < uart_.size(); ++i)
        if (config_.serial[i].type != SerialType::None)
            quiet = std::min(quiet, uart_[i].quietClocks());
    if (sound_)
        quiet = std::min(quiet, sound_->quietClocks());
    if (network_)
        quiet = std::min(quiet, network_->quietClocks());
    if (cdrom_)
        quiet = std::min(quiet, cdrom_->quietClocks());
    // Of the timer's outputs, the board watches the first for interrupts and the second
    // for memory refresh. The speaker can wait.
    if (timer0Out_ != pit_.out(0) || timer1Out_ != pit_.out(1))
        return 0;
    const int ticks = std::min(pit_.quietTicks(0), pit_.ticksBeforeRise(1));
    return std::min(quiet, (ticks + 1) * 4 - pitPhase_);
}

// Passes on the clocks owed to the devices, during which nothing happens.
void Machine::catchUp()
{
    if (!owed_)
        return;
    const int clocks = std::exchange(owed_, 0);
    quiet_ -= clocks;
    tickDevices(clocks, clocks - std::exchange(videoSeen_, 0));
}

// The same for the video card only, before a program changes the display memory.
void Machine::tickVideo()
{
    if (owed_ != videoSeen_)
        video_->tick(owed_ - std::exchange(videoSeen_, owed_));
}

// Programs may see and change anything about the devices through their ports.
void Machine::beforePortAccess()
{
    catchUp();
    quiet_ = 0;
}

void Machine::tickTimer(int ticks)
{
    while (ticks > 0) {
        if (timer0Out_ == pit_.out(0) && timer1Out_ == pit_.out(1)) {
            if (const int quiet = std::min(ticks, pit_.quietTicks())) {
                pit_.skip(quiet);
                speaker_.tick((portB_ & 0x02) && pit_.out(2), quiet);
                ticks -= quiet;
                continue;
            }
        }
        --ticks;
        pit_.tick();
        speaker_.tick((portB_ & 0x02) && pit_.out(2));
        const bool out = pit_.out(1);
        if (out && !timer1Out_) {
            if (at_) {  // the board refreshes memory itself, and shows it in port 61h
                refreshToggle_ = !refreshToggle_;
                waitStates_ += 4;
            } else {
                dma_.refresh();
            }
        }
        timer1Out_ = out;
        timer0Out_ = pit_.out(0);
        pic_.setLine(0, timer0Out_);
    }
}

void Machine::tickDevices(int clocks, int videoClocks)
{
    pitPhase_ += clocks;
    tickTimer(pitPhase_ / 4);
    pitPhase_ %= 4;
    if (at_) {
        kbc_.tick(clocks);
        cmos_.tick(clocks);
        ata_.tick(clocks);
    } else {
        keyboard_.tick(clocks);
        hdc_.tick(clocks);
    }
    fdc_.tick(clocks);
    for (size_t i = 0; i < uart_.size(); ++i)
        if (config_.serial[i].type != SerialType::None)
            uart_[i].tick(clocks);
    if (sound_)
        sound_->tick(clocks);
    if (network_)
        network_->tick(clocks);
    if (cdrom_)
        cdrom_->tick(clocks);
    if (videoClocks)
        video_->tick(videoClocks);
    updateIrqs();
}

// Lets the coprocessor work and passes on its errors: as an NMI on the PC and XT,
// as IRQ 13 on the AT. An 80486 can be told to keep them to itself.
void Machine::updateFpu(int cpuClocks)
{
    fpu_->tick(cpuClocks);
    const bool interrupt = fpu_->interrupt() && !cpu386_.handlesFpuErrors();
    if (interrupt && !fpuInterrupt_) {
        if (at_) {
            fpuLatch_ = true;
            holdBusy(true);
            quiet_ = 0;  // for its interrupt line
        } else if (nmiEnabled_) {
            cpu_.raiseNmi();
        }
    }
    fpuInterrupt_ = interrupt;
}

void Machine::updateIrqs()
{
    const int sound = sound_ && sound_->irq() ? config_.soundBlaster.irq : 0;
    const int network = network_ && network_->irq() ? config_.network.irq : 0;
    const auto card = [=](int irq) { return sound == irq || network == irq; };
    pic_.setLine(3, uart_[1].irq() || card(3));
    pic_.setLine(4, uart_[0].irq() || card(4));
    pic_.setLine(6, fdc_.irq());
    pic_.setLine(7, card(7));
    if (!at_) {
        pic_.setLine(1, keyboard_.irq());
        pic_.setLine(2, video_->irq() || card(2));
        pic_.setLine(5, hdc_.irq() || card(5));
        return;
    }
    pic_.setLine(1, kbc_.irq());
    pic_.setLine(5, card(5));
    pic2_.setLine(0, cmos_.irq());
    pic2_.setLine(1, video_->irq() || card(2));  // IRQ 9 stands in for the PC's IRQ 2
    pic2_.setLine(2, card(10));
    pic2_.setLine(3, card(11));
    pic2_.setLine(4, kbc_.mouseIrq() || card(12));
    pic2_.setLine(5, fpuLatch_);
    pic2_.setLine(6, ata_.irq());
    pic2_.setLine(7, (cdrom_ && cdrom_->irq()) || card(15));
    pic_.setLine(2, pic2_.pending());
}

uint8_t Machine::interruptAcknowledge()
{
    if (!at_ || pic_.pendingIrq() != 2)
        return pic_.acknowledge();
    pic_.acknowledge();
    const uint8_t vector = pic2_.acknowledge();
    // The slave drops its request during the acknowledge cycle.
    pic_.setLine(2, false);
    pic_.setLine(2, pic2_.pending());
    return vector;
}

// ---------------------------------------------------------------------------
// Memory
// ---------------------------------------------------------------------------

size_t Machine::ramAt(uint32_t addr, bool write) const
{
    if (addr < baseBytes_)
        return addr;
    if (compaq_) {
        const bool writable = !write || (compaqRelocation_ & 0x02);
        if (addr >= kCompaqRomBase && addr < kExtendedBase)
            return !(compaqRelocation_ & 0x01) && writable ? addr : kNoRam;
        if (addr >= kCompaqUpperBase && addr < kCompaqUpperEnd) {
            const uint32_t at = addr - (kCompaqUpperEnd - kExtendedBase);
            return at < kCompaqRomBase || writable ? at : kNoRam;
        }
    }
    if (addr >= kExtendedBase && addr - kExtendedBase + extendedAt_ < ram_.size())
        return addr - kExtendedBase + extendedAt_;
    return kNoRam;
}

// The Deskpro 386's memory controller. Reading the first two registers tells which memory is
// fitted, writing the first one moves the ROM's copy in RAM into place.
uint8_t Machine::readCompaqRegister(uint32_t addr) const
{
    switch (addr - kCompaqRegisters) {
    case 0: return 0x8F;  // 640 KB of base memory, no parity errors
    case 1:  // two bits for each board, from the first: 1 = 4 MB, 2 = 1 MB, 3 = none
        switch (config_.ramKb / 1024) {
        case 1: return 0xFE;
        case 2: return 0xFA;
        case 3: return 0xEA;
        case 4: return 0xFD;
        default: return 0xF5;
        }
    case 2: return compaqSetup_;
    case 3: return 0xFC;
    default: return 0xFF;
    }
}

void Machine::writeCompaqRegister(uint32_t addr, uint8_t value)
{
    if (addr == kCompaqRegisters) {
        compaqRelocation_ = value;
        cpu386_.flushTlb();
    } else if (addr == kCompaqRegisters + 2) {
        compaqSetup_ = value;  // which boards answer where; here all memory always does
    }
}

uint8_t Machine::peek(uint32_t addr) const
{
    if (const size_t at = ramAt(addr, false); at != kNoRam)
        return ram_[at];
    if (addr >= 0xA0000 && addr < kVideoRomBase)
        return video_->decodesMemory(addr) ? video_->memPeek(addr) : 0xFF;
    const Bytes &rom = roms_.system;
    if (addr >= kExtendedBase) {
        if (compaq_ && addr >= kCompaqRegisters && addr < kCompaqRegisters + 0x1000)
            return readCompaqRegister(addr);
        // The ROM also shows at the top of the address space, where the processor
        // starts. For an 80286 that must work with the A20 line held low, too.
        if (cpu32_)
            return 0u - addr <= rom.size() ? rom[rom.size() - (0u - addr)] : 0xFF;
        return (addr & 0xEF0000) == 0xEF0000 ? rom[addr & 0xFFFF] : 0xFF;
    }
    if (addr >= kShadowBase && !shadow_.empty())
        return shadow_[addr - kShadowBase];
    if (addr >= kExtendedBase - rom.size())
        return rom[addr - (kExtendedBase - rom.size())];
    if (addr >= kVideoRomBase && addr - kVideoRomBase < roms_.video.size())
        return roms_.video[addr - kVideoRomBase];
    if (addr >= kFixedDiskRomBase && addr - kFixedDiskRomBase < roms_.fixedDisk.size())
        return roms_.fixedDisk[addr - kFixedDiskRomBase];
    return 0xFF;
}

// Memory without side effects, which the 80386 may then use without asking.
uint8_t *Machine::directPage(uint32_t addr, bool write)
{
    addr = gated(addr);
    auto within = [addr](Bytes &bytes, uint32_t base) {
        return addr >= base && size_t(addr - base) + 0x1000 <= bytes.size() ? &bytes[addr - base] : nullptr;
    };
    if (const size_t at = ramAt(addr, write); at != kNoRam)
        return at + 0x1000 <= ram_.size() ? &ram_[at] : nullptr;
    if (addr < 0xA0000 || addr >= kExtendedBase)
        return nullptr;
    if (uint8_t *page = within(shadow_, kShadowBase))
        return page;
    if (write)
        return nullptr;
    if (uint8_t *page = within(roms_.system, kExtendedBase - uint32_t(roms_.system.size())))
        return page;
    return within(roms_.video, kVideoRomBase);
}

int Machine::takeWaitClocks() { return std::exchange(waitStates_, 0); }

uint8_t Machine::busRead(uint32_t addr)
{
    if (addr >= 0xA0000 && addr < kVideoRomBase) {
        wait(video_->memoryWaitStates());
        return video_->decodesMemory(addr) ? video_->memRead(addr) : 0xFF;
    }
    return peek(addr);
}

void Machine::busWrite(uint32_t addr, uint8_t value)
{
    auto store = [&](Bytes &bytes, size_t at) {
        bytes[at] = value;
        cpu386_.memoryWritten(&bytes[at & ~size_t(0xFFF)], uint32_t(at & 0xFFF));
    };
    if (const size_t at = ramAt(addr, true); at != kNoRam) {
        store(ram_, at);
    } else if (addr >= kExtendedBase) {
        if (compaq_)
            writeCompaqRegister(addr, value);
    } else if (addr >= kShadowBase && !shadow_.empty()) {
        store(shadow_, addr - kShadowBase);
    } else if (addr >= 0xA0000 && addr < kVideoRomBase && video_->decodesMemory(addr)) {
        wait(video_->memoryWaitStates());
        tickVideo();
        video_->memWrite(addr, value);
    }
}

uint8_t Machine::memRead(uint32_t addr)
{
    return busRead(gated(addr));
}

void Machine::memWrite(uint32_t addr, uint8_t value)
{
    busWrite(gated(addr), value);
}

// ---------------------------------------------------------------------------
// I/O
// ---------------------------------------------------------------------------

uint8_t Machine::readPortA() const
{
    // On the PC, PB7 swaps the keyboard latch for switch block 1.
    if (config_.machine == MachineType::Pc5150 && (portB_ & 0x80))
        return switches1_;
    return keyboard_.data();
}

uint8_t Machine::readPortC() const
{
    const bool timer = pit_.out(2);
    uint8_t v = timer ? 0x20 : 0;
    if (config_.machine == MachineType::Pc5150) {
        v |= portB_ & 0x04 ? switches2_ & 0x0F : (switches2_ >> 4) & 0x01;
        // With no cassette recorder attached the input follows the timer,
        // which is what the power-on wrap test checks.
        v |= timer ? 0x10 : 0;
    } else {
        v |= portB_ & 0x08 ? switches1_ >> 4 : switches1_ & 0x0F;
        v |= timer && (portB_ & 0x02) ? 0x10 : 0;
    }
    return v;
}

void Machine::writePortB(uint8_t v)
{
    portB_ = v;
    pit_.setGate(2, v & 0x01);
    keyboard_.setControl(v & 0x40, v & 0x80);
    pic_.setLine(1, keyboard_.irq());
}


uint8_t Machine::readXtBoard(uint16_t port)
{
    switch (port >> 5) {
    case 0: return dma_.read(port & 0x0F);
    case 1: return pic_.read(port & 1);
    case 2: return pit_.read(port & 3);
    case 3:
        switch (port & 3) {
        case 0: return readPortA();
        case 1: return portB_;
        case 2: return readPortC();
        default: return ppiControl_;
        }
    }
    return 0xFF;
}

void Machine::writeXtBoard(uint16_t port, uint8_t v)
{
    switch (port >> 5) {
    case 0: dma_.write(port & 0x0F, v); break;
    case 1: pic_.write(port & 1, v); break;
    case 2: pit_.write(port & 3, v); break;
    case 3:
        if ((port & 3) == 1)
            writePortB(v);
        else if ((port & 3) == 3)
            ppiControl_ = v;
        break;
    case 4:  // DMA page registers; channels 0 and 1 share one
        switch (port & 3) {
        case 1: dma_.setPage(2, v & 0x0F); break;
        case 2: dma_.setPage(3, v & 0x0F); break;
        case 3: dma_.setPage(0, v & 0x0F); dma_.setPage(1, v & 0x0F); break;
        }
        break;
    case 5: {  // A0h: gates the NMI, whose only source here is the 8087
        const bool enable = v & 0x80;
        if (enable && !nmiEnabled_ && fpuInterrupt_)
            cpu_.raiseNmi();
        nmiEnabled_ = enable;
        break;
    }
    default: break;
    }
}

uint8_t Machine::readAtBoard(uint16_t port)
{
    switch (port >> 4) {
    case 0x0: case 0x1: return dma_.read(port & 0x0F);
    case 0x2: case 0x3: return pic_.read(port & 1);
    case 0x4: case 0x5: return ownTimer(port) ? pit_.read(port & 3) : 0xFF;
    case 0x6:
        if (port & 1)
            return uint8_t((portB_ & 0x0F) | (refreshToggle_ ? 0x10 : 0) | (pit_.out(2) ? 0x20 : 0));
        return port & 4 ? kbc_.readStatus() : kbc_.readData();
    case 0x7: return port & 1 ? cmos_.read() : 0xFF;
    case 0x8: return pages_[port & 0x0F];
    case 0x9: return cpu32_ && port == 0x92 ? port92_ : 0xFF;
    case 0xA: case 0xB: return pic2_.read(port & 1);
    case 0xC: case 0xD: return dma2_.read(port >> 1 & 0x0F);
    default: return 0xFF;
    }
}

void Machine::writeAtBoard(uint16_t port, uint8_t v)
{
    switch (port >> 4) {
    case 0x0: case 0x1: dma_.write(port & 0x0F, v); break;
    case 0x2: case 0x3: pic_.write(port & 1, v); break;
    case 0x4: case 0x5:
        if (ownTimer(port))
            pit_.write(port & 3, v);
        break;
    case 0x6:
        if (port & 1) {
            portB_ = v & 0x0F;
            pit_.setGate(2, v & 0x01);
        } else if (port & 4) {
            kbc_.writeCommand(v);
        } else {
            kbc_.writeData(v);
        }
        break;
    case 0x7:
        if (port & 1)
            cmos_.write(v);
        else
            cmos_.select(v);
        break;
    case 0x8:
        pages_[port & 0x0F] = v;
        switch (port & 0x0F) {
        case 0x7: dma_.setPage(0, v); break;
        case 0x3: dma_.setPage(1, v); break;
        case 0x1: dma_.setPage(2, v); break;
        case 0x2: dma_.setPage(3, v); break;
        }
        break;
    case 0x9:
        if (cpu32_ && port == 0x92) {
            if ((v & 0x01) && !(port92_ & 0x01))
                resetProcessor();
            port92_ = v;
        }
        break;
    case 0xA: case 0xB: pic2_.write(port & 1, v); break;
    case 0xC: case 0xD: dma2_.write(port >> 1 & 0x0F, v); break;
    case 0xF:  // F8h-FFh are the 80287's own, used by the ESC instructions only
        if (port <= 0xF1) {  // F0h releases the processor after an error, F1h also resets the 80287
            fpuLatch_ = false;
            holdBusy(false);
        }
        if (port == 0xF1 && fpu_)
            fpu_->reset();
        break;
    default: break;
    }
}

uint8_t Machine::readCard(uint16_t port)
{
    if (video_->decodes(port))
        return video_->ioRead(port);
    if (ownsFm(port))
        return sound_->readFm(port & 1);
    if (ownsSound(port))
        return sound_->read(port & 0x0F);
    if (ownsNetwork(port))
        return network_->read(port % Ne2000::kPorts);
    for (size_t i = 0; i < uart_.size(); ++i)
        if (config_.serial[i].type != SerialType::None && (port & 0x3F8) == (i ? 0x2F8 : 0x3F8))
            return uart_[i].read(port & 7);
    if (at_) {
        // One adapter holds both the diskette and the fixed disk controller.
        if (port > 0x1F0 && port <= 0x1F7)
            return ata_.read(port & 7);
        if (port == 0x1F0)
            return uint8_t(ata_.readData());
        if (port == 0x3F6)
            return ata_.alternateStatus();
        if (cdrom_ && (port & 0x3F8) == 0x170)
            return port & 7 ? cdrom_->read(port & 7) : uint8_t(cdrom_->readData());
        if (cdrom_ && port == 0x376)
            return cdrom_->alternateStatus();
        if (port == 0x3F7)
            return fdc_.read(7) | 0x7F;
        if (port >= 0x3F0 && port <= 0x3F5)
            return fdc_.read(port & 7);
        return 0xFF;
    }
    if (port >= 0x3F0 && port <= 0x3F7 && config_.floppyDrives)
        return fdc_.read(port & 7);
    if (port >= 0x320 && port <= 0x323 && config_.hasHardDisk())
        return hdc_.read(port & 3);
    return 0xFF;
}

void Machine::writeCard(uint16_t port, uint8_t v)
{
    if (video_->decodes(port)) {
        video_->ioWrite(port, v);
        return;
    }
    if (ownsFm(port)) {
        sound_->writeFm(port & 1, v);
        return;
    }
    if (ownsSound(port)) {
        sound_->write(port & 0x0F, v);
        return;
    }
    if (ownsNetwork(port)) {
        network_->write(port % Ne2000::kPorts, v);
        return;
    }
    for (size_t i = 0; i < uart_.size(); ++i)
        if (config_.serial[i].type != SerialType::None && (port & 0x3F8) == (i ? 0x2F8 : 0x3F8)) {
            uart_[i].write(port & 7, v);
            return;
        }
    if (at_) {
        if (port > 0x1F0 && port <= 0x1F7)
            ata_.write(port & 7, v);
        else if (port == 0x1F0)
            ata_.writeData(v);
        else if (port == 0x3F6)
            ata_.writeControl(v);
        else if (cdrom_ && port == 0x170)
            cdrom_->writeData(v);
        else if (cdrom_ && (port & 0x3F8) == 0x170)
            cdrom_->write(port & 7, v);
        else if (cdrom_ && port == 0x376)
            cdrom_->writeControl(v);
        else if (port >= 0x3F0 && port <= 0x3F7)
            fdc_.write(port & 7, v);
        return;
    }
    if (port >= 0x3F0 && port <= 0x3F7 && config_.floppyDrives)
        fdc_.write(port & 7, v);
    else if (port >= 0x320 && port <= 0x323 && config_.hasHardDisk())
        hdc_.write(port & 3, v);
}

uint8_t Machine::ioRead(uint16_t port)
{
    beforePortAccess();
    waitStates_ += ioWait_;
    port &= 0x3FF;  // cards decode ten address lines
    uint8_t v;
    if (port >= 0x100)
        v = readCard(port);
    else
        v = at_ ? readAtBoard(port) : readXtBoard(port);
    updateIrqs();
    return v;
}

void Machine::ioWrite(uint16_t port, uint8_t v)
{
    beforePortAccess();
    waitStates_ += ioWait_;
    port &= 0x3FF;
    if (port >= 0x100)
        writeCard(port, v);
    else if (at_)
        writeAtBoard(port, v);
    else
        writeXtBoard(port, v);
    updateIrqs();
}

// The data ports of the drives and of the NE2000 are the only 16-bit ones.
uint16_t Machine::ioRead16(uint16_t port)
{
    const bool disk = isDiskData(port), cd = isCdData(port);
    if (!disk && !cd && !isNetworkData(port))
        return CpuBus::ioRead16(port);
    beforePortAccess();
    waitStates_ += ioWait_ / 4;
    const uint16_t v = disk ? ata_.readData() : cd ? cdrom_->readData() : network_->readWord();
    updateIrqs();
    return v;
}

void Machine::ioWrite16(uint16_t port, uint16_t value)
{
    const bool disk = isDiskData(port), cd = isCdData(port);
    if (!disk && !cd && !isNetworkData(port)) {
        CpuBus::ioWrite16(port, value);
        return;
    }
    beforePortAccess();
    waitStates_ += ioWait_ / 4;
    if (disk)
        ata_.writeData(value);
    else if (cd)
        cdrom_->writeData(value);
    else
        network_->writeWord(value);
    updateIrqs();
}

} // namespace fb

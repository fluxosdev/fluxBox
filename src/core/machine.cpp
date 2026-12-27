#include "machine.h"

#include <algorithm>
#include <utility>

namespace fb {

namespace {
constexpr uint32_t kFixedDiskRomBase = 0xC8000;
constexpr uint32_t kSystemRomBase = 0xF0000;
constexpr size_t kDriveTable = 0x3FF;  // drive types in the 62X0822 ROM
constexpr size_t kDriveEntry = 16;
} // namespace

Machine::Machine(const MachineConfig &config, SystemRoms roms)
    : config_(config),
      roms_(std::move(roms)),
      ram_(size_t(config.ramKb) * 1024, 0),
      cpu_(*this),
      fdc_(dma_),
      hdc_(dma_)
{
    if (config_.video == VideoType::Mda)
        video_ = std::make_unique<Mda>(roms_.font);
    else
        video_ = std::make_unique<Cga>(roms_.font);

    dma_.connect([this](uint32_t a) { return memRead(a); },
                 [this](uint32_t a, uint8_t v) { memWrite(a, v); });

    // System board DIP switches (a switch in the OFF position reads as 1).
    const int videoBits = config_.video == VideoType::Mda ? 3 : 2;
    const int driveBits = std::max(0, config_.floppyDrives - 1);
    if (config_.machine == MachineType::Pc5150) {
        const int planarKb = std::min(config_.ramKb, 64);
        const int expansion = (config_.ramKb - planarKb) / 32;
        switches1_ = uint8_t((config_.floppyDrives ? 1 : 0) | (planarKb / 16 - 1) << 2
                             | videoBits << 4 | driveBits << 6);
        switches2_ = uint8_t(expansion);
    } else {
        // Planar memory: 64-256 KB on the first board, 256-640 KB on the 1986
        // one. The BIOS finds anything beyond that by itself.
        int bank = std::min(config_.ramKb, 256) / 64 - 1;
        if (config_.customBios.empty() && config_.bios != BiosVersion::Xt1982Nov)
            bank = config_.ramKb >= 640 ? 3 : config_.ramKb >= 576 ? 2 : config_.ramKb >= 512 ? 1 : 0;
        switches1_ = uint8_t(0x01 | bank << 2 | videoBits << 4 | driveBits << 6);
    }

    fdc_.setDriveCount(config_.floppyDrives);
    for (int i = 0; i < config_.floppyDrives; ++i) {
        const FloppyConfig &f = config_.floppies[size_t(i)];
        std::string error;
        if (!f.image.empty() && !insertFloppy(i, f.image, f.writeProtect, error))
            diskErrors_.push_back(std::string("Floppy ") + char('A' + i) + ": " + error);
    }
    if (config_.hasHardDisk())
        attachHardDisks();
    reset();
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
        DiskGeometry g;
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

void Machine::reset()
{
    cpu_.reset();
    pic_.reset();
    pit_.reset();
    dma_.reset();
    keyboard_.reset();
    fdc_.reset();
    hdc_.reset();
    video_->reset();
    std::fill(ram_.begin(), ram_.end(), uint8_t(0));
    portB_ = 0;
    ppiControl_ = 0x9B;
    pitPhase_ = waitStates_ = 0;
    timer1Out_ = false;
    pit_.setGate(2, false);
}

bool Machine::insertFloppy(int drive, const std::filesystem::path &path, bool writeProtect,
                           std::string &error)
{
    auto image = DiskImage::openFloppy(path, writeProtect, error);
    if (!image)
        return false;
    fdc_.insert(drive, std::move(image));
    return true;
}

// ---------------------------------------------------------------------------
// Time
// ---------------------------------------------------------------------------

void Machine::run(int64_t clocks)
{
    const int64_t end = clock_ + clocks;
    while (clock_ < end) {
        int elapsed = cpu_.step();
        elapsed += std::exchange(waitStates_, 0) + dma_.takeStolenClocks();
        clock_ += elapsed;
        tickDevices(elapsed);
    }
}

void Machine::tickDevices(int clocks)
{
    pitPhase_ += clocks;
    while (pitPhase_ >= 4) {
        pitPhase_ -= 4;
        pit_.tick();
        speaker_.tick((portB_ & 0x02) && pit_.out(2));
        const bool out = pit_.out(1);
        if (out && !timer1Out_)
            dma_.refresh();
        timer1Out_ = out;
        pic_.setLine(0, pit_.out(0));
    }
    keyboard_.tick(clocks);
    fdc_.tick(clocks);
    hdc_.tick(clocks);
    video_->tick(clocks);
    updateIrqs();
}

void Machine::updateIrqs()
{
    pic_.setLine(1, keyboard_.irq());
    pic_.setLine(5, hdc_.irq());
    pic_.setLine(6, fdc_.irq());
}

// ---------------------------------------------------------------------------
// Memory
// ---------------------------------------------------------------------------

uint8_t Machine::peek(uint32_t addr) const
{
    if (addr < ram_.size())
        return ram_[addr];
    if (addr >= video_->memoryBase() && addr < video_->memoryBase() + 0x8000)
        return video_->memRead(addr - video_->memoryBase());
    if (addr >= kSystemRomBase)
        return roms_.system[addr - kSystemRomBase];
    if (addr >= kFixedDiskRomBase && addr - kFixedDiskRomBase < roms_.fixedDisk.size())
        return roms_.fixedDisk[addr - kFixedDiskRomBase];
    return 0xFF;
}

uint8_t Machine::memRead(uint32_t addr)
{
    if (addr >= 0xB0000 && addr < 0xC0000)
        waitStates_ += video_->memoryWaitStates();
    return peek(addr);
}

void Machine::memWrite(uint32_t addr, uint8_t value)
{
    if (addr < ram_.size()) {
        ram_[addr] = value;
    } else if (addr >= video_->memoryBase() && addr < video_->memoryBase() + 0x8000) {
        waitStates_ += video_->memoryWaitStates();
        video_->memWrite(addr - video_->memoryBase(), value);
    }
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

uint8_t Machine::ioRead(uint16_t port)
{
    ++waitStates_;  // the system board stretches every I/O cycle by one clock
    port &= 0x3FF;  // the PC decodes ten address lines
    if (port < 0x100) {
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
    uint8_t v = 0xFF;
    if (video_->decodes(port))
        v = video_->ioRead(port);
    else if (port >= 0x3F0 && port <= 0x3F7 && config_.floppyDrives)
        v = fdc_.read(port & 7);
    else if (port >= 0x320 && port <= 0x323 && config_.hasHardDisk())
        v = hdc_.read(port & 3);
    updateIrqs();
    return v;
}

void Machine::ioWrite(uint16_t port, uint8_t v)
{
    ++waitStates_;
    port &= 0x3FF;
    if (port < 0x100) {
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
        case 4: dma_.writePage(port & 3, v); break;
        default: break;  // A0h: the NMI mask has nothing to gate without an 8087
        }
        return;
    }
    if (video_->decodes(port))
        video_->ioWrite(port, v);
    else if (port >= 0x3F0 && port <= 0x3F7 && config_.floppyDrives)
        fdc_.write(port & 7, v);
    else if (port >= 0x320 && port <= 0x323 && config_.hasHardDisk())
        hdc_.write(port & 3, v);
    updateIrqs();
}

} // namespace fb

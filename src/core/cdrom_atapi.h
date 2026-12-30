// A CD-ROM drive for IDE, eight times as fast as the first ones. It is alone on a channel of its own,
// the secondary one, and takes its commands in packets (ATAPI, as in SFF-8020i).
//
// Not emulated: DMA, discs with several sessions, subchannels other than Q, and scanning
// through music. The sound is mixed down to mono, as everything else is.
#pragma once

#include "cd_image.h"
#include "quiet.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace fb {

class CdromAtapi {
public:
    static constexpr int kSampleRate = 48000;  // like the speaker's

    void reset();
    void insert(std::unique_ptr<CdImage> disc);
    void eject();  // even if a program has locked the drive
    const CdImage *disc() const { return disc_.get(); }

    void tick(int clocks);
    int quietClocks() const { return delay_ > 0 ? quietFor(delay_) : kQuiet; }  // see quiet.h
    bool irq() const { return irq_ && selected() && !(control_ & 0x02); }

    uint8_t read(int reg);              // 171h-177h
    void write(int reg, uint8_t v);
    uint16_t readData();                // 170h
    void writeData(uint16_t v);
    uint8_t alternateStatus() const { return selected() ? status_ : 0; }  // 376h
    void writeControl(uint8_t v);

    bool takeActivity() { const bool a = active_; active_ = false; return a; }
    std::vector<int16_t> take()
    {
        std::vector<int16_t> out;
        out.swap(samples_);
        return out;
    }

private:
    enum : uint8_t { Check = 0x01, DataRequest = 0x08, SeekDone = 0x10, Ready = 0x40, Busy = 0x80 };
    enum : uint8_t { IsCommand = 0x01, ToHost = 0x02 };  // in the interrupt reason
    enum class Transfer { None, Packet, In, Out };
    // What happens when the delay is over.
    enum class Next { Nothing, EndReset, AtaCommand, PacketCommand, Block, Sectors, ModeSelect, Complete };
    // With the numbers that READ SUB-CHANNEL has for them.
    enum class Audio : uint8_t { Playing = 0x11, Paused = 0x12, Completed = 0x13, Failed = 0x14, None = 0x15 };

    struct Sense {
        uint8_t key = 0, code = 0, qualifier = 0;
    };

    bool selected() const { return !(driveHead_ & 0x10); }  // the drive is the first of its channel
    bool loaded() const { return disc_ && !trayOpen_; }
    void setDelay(int microseconds, Next next);
    void delayOver();

    // The interface.
    void resetInterface();
    void sign();
    void ataCommand();
    void identify();
    void requestBlock();
    void finish(uint8_t error);

    // The commands.
    void packetCommand();
    void complete();
    void fail(uint8_t key, uint8_t code, uint8_t qualifier = 0);
    void reply(size_t allocated);
    void readToc();
    void readSubChannel();
    void modeSense();
    void modeSelect();
    std::vector<uint8_t> modePage(int page, int control) const;
    void startReading(int64_t sector, int64_t count, bool whole);
    void scheduleSectors();
    void readSectors();
    bool appendSector(int sector);
    void playAudio(int64_t from, int64_t to);
    void stopAudio();
    void putAddress(int sector, bool time, int offset = kCdTimeOffset);

    uint32_t field(size_t at, size_t bytes) const;  // of the packet, high byte first
    int fieldTime(size_t at) const;

    void loadSound();
    int soundSample();
    void finishSample();

    std::unique_ptr<CdImage> disc_;
    bool trayOpen_ = false, locked_ = false;
    bool changed_ = false;              // programs have not been told about the new disc yet

    uint8_t status_ = 0, error_ = 1, control_ = 0;
    uint8_t reason_ = 1;                // also the sector count
    uint8_t sector_ = 1, cylinderLow_ = 0, cylinderHigh_ = 0, driveHead_ = 0xA0;
    uint8_t command_ = 0;
    std::array<uint8_t, 12> packet_{};
    Sense sense_;
    Transfer transfer_ = Transfer::None;
    std::vector<uint8_t> buffer_;
    size_t pos_ = 0, blockEnd_ = 0;     // in the buffer, or the packet
    size_t limit_ = 0;                  // bytes in a block
    int64_t delay_ = 0;
    Next next_ = Next::Nothing;
    bool irq_ = false, active_ = false;

    int head_ = 0;                      // the sector that comes by next
    int at_ = 0, left_ = 0;             // sectors still to read
    int batch_ = 0;                     // of them at once
    bool whole_ = false;                // READ CD, which chooses the parts of a sector itself

    Audio audio_ = Audio::None;
    int playEnd_ = 0;                   // the sector after the last one to play; head_ is where it is
    std::array<uint8_t, kCdRawSize> sound_{};
    size_t soundPos_ = 0;
    std::array<uint8_t, 4> ports_{};    // for each output, the channels it takes and their volume
    int64_t phase_ = 0;                 // of the host's samples
    int step_ = 0;                      // between two of the disc's
    int before_ = 0, after_ = 0;
    std::vector<int16_t> samples_;
};

} // namespace fb

// Creative's first Sound Blaster (CT1310): a YM3812 for FM music, the Game Blaster's two
// SAA1099s, and a signal processor (DSP, version 1.05) that plays digital sound itself or
// by DMA on channel 1. All of it is mono.
//
// The sound input is silent, and there is nothing on the MIDI port. The joystick port is
// not emulated.
#pragma once

#include "opl2.h"
#include "saa1099.h"

#include <array>
#include <cstdint>
#include <deque>
#include <vector>

namespace fb {

class Dma8237;

class SoundBlaster {
public:
    static constexpr int kSampleRate = 48000;  // like the speaker's

    explicit SoundBlaster(Dma8237 &dma) : dma_(dma) {}
    void reset();

    // `reg` is the port's distance from the card's base address.
    uint8_t read(int reg);
    void write(int reg, uint8_t v);
    // Ports 388h and 389h, where the AdLib card has its YM3812.
    uint8_t readFm(int reg) const { return reg & 1 ? 0xFF : fm_.status(); }
    void writeFm(int reg, uint8_t v) { reg & 1 ? fm_.write(v) : fm_.select(v); }

    void tick(int clocks);
    int quietClocks() const;  // see quiet.h
    bool irq() const { return irq_; }

    std::vector<int16_t> take()
    {
        std::vector<int16_t> out;
        out.swap(samples_);
        return out;
    }

private:
    // Exact time: a clock of the bus is 22/105 of a microsecond.
    static constexpr int kClockUnits = 22, kMicrosecondUnits = 105;
    static constexpr int kDmaChannel = 1;

    enum class Transfer { None, Play, Record, Silence };
    // How samples are packed: whole bytes, or differences of 4, 2.6 and 2 bits.
    enum class Format { Pcm, Four, TwoSix, Two };

    void resetDsp();
    void command(uint8_t v);
    void execute();
    void start(Transfer t, Format f, bool reference);
    void nextSample();
    void unpack();
    int period() const;
    // Clocks until the transfer goes on by itself; 0 if it does not.
    int untilNext() const { return !running() || starved_ ? 0 : (due_ + kClockUnits - 1) / kClockUnits; }
    bool running() const { return transfer_ != Transfer::None && !paused_; }
    void finishSample();

    Dma8237 &dma_;
    Opl2 fm_;
    std::array<Saa1099, 2> cms_;

    // The signal processor.
    bool resetLine_ = false;
    int waking_ = 0;                 // clocks until it reports after a reset
    int busy_ = 0;
    uint8_t command_ = 0;
    int expected_ = 0;               // bytes of the command still to come
    std::vector<uint8_t> arguments_;
    std::deque<uint8_t> answers_;
    uint8_t lastAnswer_ = 0;
    bool irq_ = false, speaker_ = false, paused_ = false;
    uint8_t timeConstant_ = 0x83;    // 8 kHz
    uint8_t level_ = 0x80;

    Transfer transfer_ = Transfer::None;
    Format format_ = Format::Pcm;
    int left_ = 0;                   // bytes to transfer, or silent samples
    bool reference_ = false;         // the next byte is not packed
    bool starved_ = false;           // the DMA controller did not answer
    int due_ = 0;                    // units until the next sample
    uint8_t packed_ = 0;
    int packedLeft_ = 0;             // samples in it
    int stepSize_ = 0;

    // The chips make a sample every 96 clocks.
    int chipClocks_ = 0;
    int fmLevel_ = 0, cmsLevel_ = 0;

    // Averages of what comes out, for samples of the host's rate.
    int phase_ = 0, count_ = 0;
    int64_t digitalSum_ = 0, fmSum_ = 0, cmsSum_ = 0;
    float dc_ = 0;
    std::vector<int16_t> samples_;
};

} // namespace fb

// Yamaha YM3812 (OPL2): nine FM channels of two operators, or six and five drums.
//
// The operators work like the chip's, on logarithms from its two small tables, with its
// envelope and modulation steps. Not emulated: the test register and CSM speech mode.
#pragma once

#include <array>
#include <cstdint>

namespace fb {

class Opl2 {
public:
    void reset() { *this = Opl2(); }

    void select(uint8_t reg) { selected_ = reg; }
    void write(uint8_t v);
    uint8_t status() const;

    // One sample at 14.31818 MHz / 288, nearly 50 kHz.
    int sample();

private:
    enum class Stage { Attack, Decay, Sustain, Release };
    struct Operator {
        // As in the registers.
        bool tremolo = false, vibrato = false, holds = false, scalesRate = false;
        uint8_t multiple = 0, levelScale = 0, level = 0;
        uint8_t attack = 0, decay = 0, sustain = 0, release = 0, wave = 0;

        Stage stage = Stage::Release;
        bool key = false;
        int envelope = 511;  // attenuation in steps of 3/16 dB
        uint32_t phase = 0;  // 19 bits, of which the upper 10 count
        int out = 0;
    };
    struct Channel {
        int frequency = 0, block = 0, feedback = 0;
        bool key = false, additive = false;
        int before = 0;  // the first operator's last output but one
    };
    struct Timer {
        uint8_t start = 0;
        bool running = false, masked = false, expired = false;
        int left = 0;
    };

    static constexpr int kChannels = 9;

    Operator &op(int channel, int which) { return ops_[size_t(channel * 2 + which)]; }
    void updateKeys();
    static void setKey(Operator &o, bool on);
    void setTimer(Timer &t, bool on, int samples);
    void tickTimer(Timer &t, int samples);
    void advance(int channel, int which);
    void envelope(Operator &o, int keyCode);
    int attenuation(const Operator &o, const Channel &c) const;
    int calculate(int channel, int which, uint32_t phase, int modulation = 0);
    int drums();

    uint8_t selected_ = 0;
    std::array<Operator, kChannels * 2> ops_{};
    std::array<Channel, kChannels> channels_{};
    std::array<Timer, 2> timers_{};
    bool waveforms_ = false, splitNote_ = false;
    bool deepTremolo_ = false, deepVibrato_ = false, rhythm_ = false;
    uint8_t drumKeys_ = 0;
    uint32_t samples_ = 0;  // since the reset
    int tremolo_ = 0;
    uint32_t noise_ = 1;
};

} // namespace fb

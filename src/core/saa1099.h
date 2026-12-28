// Philips SAA1099: six square waves, two noise and two envelope generators. The Game
// Blaster and the first Sound Blasters have two of them.
#pragma once

#include <array>
#include <cstdint>

namespace fb {

class Saa1099 {
public:
    // The PC's cards run it at 7.16 MHz, which is one and a half clocks of the bus.
    static constexpr int kSampleClocks = 96;

    void reset() { *this = Saa1099(); }
    void select(uint8_t reg);
    void write(uint8_t v);
    // Left and right together, averaged over kSampleClocks clocks of the bus; up to 16 for
    // each step of the volume.
    int sample();

private:
    struct Tone {
        uint8_t volume = 0;  // the lower half is for the left side
        uint8_t frequency = 0, octave = 0;
        bool on = false, noisy = false;
        bool high = false;
        int left = 0;        // half clocks of the chip until it changes
    };
    struct Noise {
        uint8_t rate = 0;
        int left = 0;
        uint32_t bits = 1;
    };
    struct Envelope {
        uint8_t control = 0;
        int position = 0;  // 0-15 in the first ramp, 16-31 in the second or at the end
    };

    void step(Envelope &e);
    static int shape(const Envelope &e, bool right);
    static void step(Noise &n);

    uint8_t selected_ = 0;
    bool enabled_ = false, held_ = false;
    std::array<Tone, 6> tones_{};
    std::array<Noise, 2> noises_{};
    std::array<Envelope, 2> envelopes_{};
};

} // namespace fb

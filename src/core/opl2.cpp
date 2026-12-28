#include "opl2.h"

#include <algorithm>
#include <cmath>

namespace fb {

namespace {
struct Tables {
    uint16_t logSine[256];   // of a quarter wave: -log2, in 1/256
    uint16_t exponent[256];  // 2^x - 1 with 10 bits after the point
    Tables()
    {
        constexpr double pi = 3.14159265358979323846;
        for (int i = 0; i < 256; ++i) {
            logSine[i] = uint16_t(std::lround(-std::log2(std::sin((i + 0.5) * pi / 512)) * 256));
            exponent[i] = uint16_t(std::lround((std::exp2(i / 256.0) - 1) * 1024));
        }
    }
};
const Tables &tables()
{
    static const Tables t;
    return t;
}

// Twice the multiple of the channel's frequency.
constexpr uint8_t kMultiples[] = {1, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 20, 24, 24, 30, 30};
// Level key scaling at the highest block, by the upper four bits of the frequency.
constexpr uint8_t kLevelScale[] = {0, 32, 40, 45, 48, 51, 53, 55, 56, 58, 59, 60, 61, 62, 63, 64};
constexpr int kSilent = 511;

// How far an envelope moves in this sample at a rate from 1 to 63. The slower ones wait
// for a power of two of samples and then step in most of them; the faster ones always
// move, and in some samples twice as far.
int envelopeStep(int rate, uint32_t samples)
{
    // Bit n belongs to the nth of eight turns.
    static constexpr uint8_t steps[4] = {0xAA, 0xBA, 0xEE, 0xFE}, doubles[4] = {0x00, 0x88, 0xAA, 0xEE};
    const int octave = rate >> 2, part = rate & 3;
    if (octave == 15)
        return 4;
    if (octave > 12)
        return (1 + (doubles[part] >> (samples & 7) & 1)) << (octave - 13);
    const int shift = 12 - octave;
    return samples & ((1u << shift) - 1) ? 0 : steps[part] >> (samples >> shift & 7) & 1;
}
} // namespace

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------

uint8_t Opl2::status() const
{
    const bool first = timers_[0].expired, second = timers_[1].expired;
    return uint8_t((first || second ? 0x80 : 0) | (first ? 0x40 : 0) | (second ? 0x20 : 0) | 0x06);
}

void Opl2::setTimer(Timer &t, bool on, int samples)
{
    if (on && !t.running)
        t.left = (256 - t.start) * samples;
    t.running = on;
}

void Opl2::tickTimer(Timer &t, int samples)
{
    if (!t.running || --t.left > 0)
        return;
    t.left = (256 - t.start) * samples;
    if (!t.masked)
        t.expired = true;
}

void Opl2::setKey(Operator &o, bool on)
{
    if (on && !o.key) {
        o.stage = Stage::Attack;
        o.phase = 0;
    } else if (!on && o.key) {
        o.stage = Stage::Release;
    }
    o.key = on;
}

void Opl2::updateKeys()
{
    for (int c = 0; c < kChannels; ++c) {
        // Bass drum, then hi-hat and snare drum, then tom-tom and cymbal.
        static constexpr uint8_t drums[3][2] = {{0x10, 0x10}, {0x01, 0x08}, {0x04, 0x02}};
        for (int which = 0; which < 2; ++which)
            setKey(op(c, which), channels_[size_t(c)].key || (rhythm_ && c >= 6 && (drumKeys_ & drums[c - 6][which])));
    }
}

void Opl2::write(uint8_t v)
{
    const uint8_t reg = selected_;
    const int group = reg & 0xE0, low = reg & 0x0F;
    if (group == 0) {
        switch (reg) {
        case 0x01: waveforms_ = v & 0x20; break;
        case 0x02: timers_[0].start = v; break;
        case 0x03: timers_[1].start = v; break;
        case 0x04:
            if (v & 0x80) {
                timers_[0].expired = timers_[1].expired = false;
                break;
            }
            timers_[0].masked = v & 0x40;
            timers_[1].masked = v & 0x20;
            setTimer(timers_[0], v & 0x01, 4);
            setTimer(timers_[1], v & 0x02, 16);
            break;
        case 0x08: splitNote_ = v & 0x40; break;
        }
        return;
    }
    if (reg == 0xBD) {
        deepTremolo_ = v & 0x80;
        deepVibrato_ = v & 0x40;
        rhythm_ = v & 0x20;
        drumKeys_ = v & 0x1F;
        updateKeys();
        return;
    }
    if (group == 0xA0 || group == 0xC0) {
        if (low >= kChannels || reg >= 0xD0)
            return;
        Channel &c = channels_[size_t(low)];
        if (group == 0xC0) {
            c.feedback = v >> 1 & 7;
            c.additive = v & 1;
        } else if (reg < 0xB0) {
            c.frequency = (c.frequency & 0x300) | v;
        } else {
            c.frequency = (c.frequency & 0xFF) | (v & 3) << 8;
            c.block = v >> 2 & 7;
            c.key = v & 0x20;
            updateKeys();
        }
        return;
    }
    // Operators come in groups of six: three channels' first and then their second ones.
    const int index = reg & 0x1F, position = index & 7;
    if (index >= 0x16 || position >= 6)
        return;
    Operator &o = op((index >> 3) * 3 + position % 3, position / 3);
    switch (group) {
    case 0x20:
        o.tremolo = v & 0x80;
        o.vibrato = v & 0x40;
        o.holds = v & 0x20;
        o.scalesRate = v & 0x10;
        o.multiple = v & 0x0F;
        break;
    case 0x40: o.levelScale = v >> 6; o.level = v & 0x3F; break;
    case 0x60: o.attack = v >> 4; o.decay = v & 0x0F; break;
    case 0x80: o.sustain = v >> 4; o.release = v & 0x0F; break;
    case 0xE0: o.wave = v & 3; break;
    }
}

// ---------------------------------------------------------------------------
// Sound
// ---------------------------------------------------------------------------

void Opl2::envelope(Operator &o, int keyCode)
{
    const int offset = o.scalesRate ? keyCode : keyCode >> 2;
    auto step = [&](int rate) { return rate ? envelopeStep(std::min(rate * 4 + offset, 63), samples_) : 0; };
    switch (o.stage) {
    case Stage::Attack:
        if (o.attack * 4 + offset >= 60 && o.attack)
            o.envelope = 0;
        else
            o.envelope += (~o.envelope * step(o.attack)) >> 3;  // slower towards the top
        if (o.envelope <= 0) {
            o.envelope = 0;
            o.stage = Stage::Decay;
        }
        break;
    case Stage::Decay:
        if (o.envelope >= (o.sustain == 15 ? 31 : o.sustain) << 4)
            o.stage = Stage::Sustain;
        else
            o.envelope += step(o.decay);
        break;
    case Stage::Sustain:
        if (o.holds)
            break;
        [[fallthrough]];
    case Stage::Release:
        o.envelope += step(o.release);
        break;
    }
    o.envelope = std::min(o.envelope, kSilent);
}

void Opl2::advance(int channel, int which)
{
    Operator &o = op(channel, which);
    const Channel &c = channels_[size_t(channel)];
    envelope(o, c.block << 1 | (c.frequency >> (splitNote_ ? 8 : 9) & 1));
    int frequency = c.frequency;
    if (o.vibrato) {
        const int position = samples_ >> 10 & 7;
        int range = frequency >> 7;
        if (!(position & 3))
            range = 0;
        else if (position & 1)
            range >>= 1;
        if (!deepVibrato_)
            range >>= 1;
        frequency += position & 4 ? -range : range;
    }
    o.phase = (o.phase + ((uint32_t(frequency) << c.block >> 1) * kMultiples[o.multiple] >> 1)) & 0x7FFFF;
}

int Opl2::attenuation(const Operator &o, const Channel &c) const
{
    static constexpr int shifts[] = {0, 1, 2, 0};  // 3, 1.5 or 6 dB for each octave
    int out = o.envelope + (o.level << 2);
    if (o.levelScale)
        out += std::max(0, (kLevelScale[c.frequency >> 6] << 2) - ((8 - c.block) << 5)) >> shifts[o.levelScale];
    if (o.tremolo)
        out += tremolo_;
    return out;
}

int Opl2::calculate(int channel, int which, uint32_t phase, int modulation)
{
    Operator &o = op(channel, which);
    const int level = attenuation(o, channels_[size_t(channel)]);
    if (level >= kSilent)
        return o.out = 0;
    phase += uint32_t(modulation);
    const int wave = waveforms_ ? o.wave : 0;
    const bool second = phase & 0x200, falling = phase & 0x100;
    if ((wave == 1 && second) || (wave == 3 && falling))
        return o.out = 0;
    const int at = int(falling && wave != 3 ? ~phase : phase) & 0xFF;
    const int sum = std::min(tables().logSine[at] + (level << 3), 0x1FFF);
    const int size = ((tables().exponent[~sum & 0xFF] | 0x400) << 1) >> (sum >> 8);
    return o.out = wave == 0 && second ? -size : size;
}

// Hi-hat, snare drum, tom-tom and cymbal, whose waves are made from bits of two phases
// and noise.
int Opl2::drums()
{
    const uint32_t hat = op(7, 0).phase >> 9, cymbal = op(8, 1).phase >> 9, noise = noise_ & 1;
    auto bit = [](uint32_t v, int n) { return v >> n & 1; };
    const uint32_t ring = (bit(hat, 2) ^ bit(hat, 7)) | (bit(hat, 3) ^ bit(cymbal, 5)) | (bit(cymbal, 3) ^ bit(cymbal, 5));
    return calculate(7, 0, ring << 9 | (ring ^ noise ? 0xD0 : 0x34))
           + calculate(7, 1, bit(hat, 8) << 9 | (bit(hat, 8) ^ noise) << 8)
           + calculate(8, 0, op(8, 0).phase >> 9)
           + calculate(8, 1, ring << 9 | 0x80);
}

int Opl2::sample()
{
    ++samples_;
    tickTimer(timers_[0], 4);
    tickTimer(timers_[1], 16);
    const int position = int(samples_ / 64 % 210);
    tremolo_ = (position < 105 ? position : 210 - position) >> (deepTremolo_ ? 2 : 4);
    noise_ = noise_ >> 1 | ((noise_ >> 14 ^ noise_) & 1) << 22;

    int out = 0;
    for (int c = 0; c < kChannels; ++c) {
        advance(c, 0);
        advance(c, 1);
        if (rhythm_ && c > 6)
            continue;
        Channel &channel = channels_[size_t(c)];
        Operator &first = op(c, 0);
        const int feedback = channel.feedback ? (first.out + channel.before) >> (9 - channel.feedback) : 0;
        channel.before = first.out;
        const int modulator = calculate(c, 0, first.phase >> 9, feedback);
        const int carrier = calculate(c, 1, op(c, 1).phase >> 9, channel.additive ? 0 : modulator);
        if (rhythm_ && c == 6)
            out += 2 * carrier;  // drums are twice as loud
        else
            out += channel.additive ? modulator + carrier : carrier;
    }
    if (rhythm_)
        out += 2 * drums();
    return std::clamp(out, -32768, 32767);
}

} // namespace fb

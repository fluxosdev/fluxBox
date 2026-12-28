#include "saa1099.h"

#include <algorithm>

namespace fb {

namespace {
constexpr int kUnits = Saa1099::kSampleClocks * 3;  // half clocks of the chip in a sample
}

void Saa1099::select(uint8_t reg)
{
    selected_ = reg & 0x1F;
    // Programs may move the envelopes along themselves.
    if (selected_ == 0x18 || selected_ == 0x19)
        if (Envelope &e = envelopes_[selected_ & 1]; e.control & 0x20)
            step(e);
}

void Saa1099::write(uint8_t v)
{
    const uint8_t reg = selected_;
    if (reg < 0x06) {
        tones_[reg].volume = v;
    } else if (reg >= 0x08 && reg < 0x0E) {
        tones_[reg - 0x08u].frequency = v;
    } else if (reg >= 0x10 && reg < 0x13) {
        tones_[(reg - 0x10u) * 2].octave = v & 7;
        tones_[(reg - 0x10u) * 2 + 1].octave = v >> 4 & 7;
    } else if (reg == 0x14 || reg == 0x15) {
        for (size_t i = 0; i < tones_.size(); ++i)
            (reg == 0x14 ? tones_[i].on : tones_[i].noisy) = v >> i & 1;
    } else if (reg == 0x16) {
        noises_[0].rate = v & 3;
        noises_[1].rate = v >> 4 & 3;
    } else if (reg == 0x18 || reg == 0x19) {
        envelopes_[reg & 1] = {v, 0};
    } else if (reg == 0x1C) {
        enabled_ = v & 1;
        held_ = v & 2;
        if (held_)
            for (Tone &t : tones_)
                t.left = 0, t.high = false;
    }
}

void Saa1099::step(Envelope &e)
{
    const int mode = e.control >> 1 & 7;
    e.position += e.control & 0x10 ? 2 : 1;  // with fewer, larger steps
    if (e.position < 32 && (e.position < 16 || mode == 4 || mode == 5))
        return;
    // The odd ones above 1 start again, the others stay at the end.
    if (mode & 1)
        e.position = 0;
    else
        e.position = 32;
}

// 0 to 16
int Saa1099::shape(const Envelope &e, bool right)
{
    const int at = e.position & 15;
    int level = 0;
    switch (e.control >> 1 & 7) {
    case 0: break;
    case 1: level = 15; break;
    case 2: case 3: level = e.position < 16 ? 15 - at : 0; break;
    case 4: case 5: level = e.position < 16 ? at : e.position < 32 ? 15 - at : 0; break;
    default: level = e.position < 16 ? at : 0; break;
    }
    if (right && (e.control & 1))
        level = 15 - level;
    return level + (level > 0);
}

void Saa1099::step(Noise &n)
{
    n.bits = (n.bits << 1 | ((n.bits >> 17 ^ n.bits >> 10 ^ 1) & 1)) & 0x3FFFF;
}

int Saa1099::sample()
{
    if (!enabled_ || held_)
        return 0;
    int out = 0;
    for (size_t i = 0; i < noises_.size(); ++i) {
        Noise &n = noises_[i];
        if (n.rate == 3)
            continue;  // moved by a tone
        for (n.left -= kUnits; n.left <= 0; n.left += 512 << n.rate)
            step(n);
    }
    for (size_t i = 0; i < tones_.size(); ++i) {
        Tone &t = tones_[i];
        const size_t half = i / 3;
        int high = t.high ? kUnits : 0;
        for (t.left -= kUnits; t.left <= 0; t.left += (511 - t.frequency) << (9 - t.octave)) {
            t.high = !t.high;
            high += t.high ? -t.left : t.left;
            if (i % 3 == 0 && noises_[half].rate == 3)
                step(noises_[half]);
            if (i % 3 == 1 && !(envelopes_[half].control & 0x20))
                step(envelopes_[half]);
        }
        if (!t.on && !t.noisy)
            continue;
        const int noise = noises_[half].bits & 1 ? kUnits : 0;
        const int wave = !t.noisy ? high : !t.on ? noise : (high + noise) / 2;
        for (bool right : {false, true}) {
            const int volume = right ? t.volume >> 4 : t.volume & 0x0F;
            const bool shaped = i % 3 == 2 && (envelopes_[half].control & 0x80);
            out += (shaped ? (volume & 0x0E) * shape(envelopes_[half], right) : volume * 16) * wave / kUnits;
        }
    }
    return out;
}

} // namespace fb

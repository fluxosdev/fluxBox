#include "sound_blaster.h"

#include "dma8237.h"
#include "quiet.h"
#include "speaker.h"

#include <algorithm>
#include <utility>

namespace fb {

namespace {
// The bus runs at four times the timer's clock, so this keeps step with the speaker.
constexpr int kBusHz = 4 * Speaker::kPitRate;
constexpr int kWakingClocks = 480;  // ~100 us
constexpr int kBusyClocks = 50;     // ~10 us for each byte
// The processor cannot keep up with shorter sample periods, in microseconds.
constexpr int kFastestPlaying = 43, kFastestRecording = 76;

int argumentCount(uint8_t command)
{
    switch (command) {
    case 0x10: case 0x38: case 0x40: case 0xE0: case 0xE2: case 0xE4: return 1;
    case 0x14: case 0x16: case 0x17: case 0x24: case 0x48: case 0x80:
    case 0x74: case 0x75: case 0x76: case 0x77: return 2;
    default: return 0;
    }
}
} // namespace

void SoundBlaster::reset()
{
    fm_.reset();
    for (Saa1099 &c : cms_)
        c.reset();
    fmLevel_ = cmsLevel_ = 0;
    resetLine_ = false;
    timeConstant_ = 0x83;
    resetDsp();
    waking_ = 0;  // it only reports when a program asks for the reset
    lastAnswer_ = 0;
}

void SoundBlaster::resetDsp()
{
    waking_ = kWakingClocks;
    busy_ = expected_ = 0;
    arguments_.clear();
    answers_.clear();
    irq_ = speaker_ = paused_ = starved_ = false;
    level_ = 0x80;
    transfer_ = Transfer::None;
    packedLeft_ = stepSize_ = 0;
}

// ---------------------------------------------------------------------------
// Ports
// ---------------------------------------------------------------------------

uint8_t SoundBlaster::read(int reg)
{
    switch (reg) {
    case 0x8: case 0x9: return readFm(reg);
    case 0xA:
        if (!answers_.empty()) {
            lastAnswer_ = answers_.front();
            answers_.pop_front();
        }
        return lastAnswer_;
    case 0xC: return busy_ > 0 || resetLine_ || waking_ > 0 ? 0xFF : 0x7F;
    case 0xE:
        irq_ = false;
        return answers_.empty() ? 0x7F : 0xFF;
    default: return 0xFF;
    }
}

void SoundBlaster::write(int reg, uint8_t v)
{
    switch (reg) {
    case 0x0: case 0x2: cms_[size_t(reg >> 1)].write(v); break;
    case 0x1: case 0x3: cms_[size_t(reg >> 1)].select(v); break;
    case 0x6:
        if (resetLine_ && !(v & 1))
            resetDsp();
        resetLine_ = v & 1;
        break;
    case 0x8: case 0x9: writeFm(reg, v); break;
    case 0xC:
        if (!resetLine_ && waking_ <= 0)
            command(v);
        break;
    }
}

void SoundBlaster::command(uint8_t v)
{
    busy_ = kBusyClocks;
    if (!expected_) {
        command_ = v;
        arguments_.clear();
        expected_ = argumentCount(v);
    } else {
        arguments_.push_back(v);
        --expected_;
    }
    if (!expected_)
        execute();
}

void SoundBlaster::execute()
{
    switch (command_) {
    case 0x10: level_ = arguments_[0]; break;
    case 0x14: start(Transfer::Play, Format::Pcm, false); break;
    case 0x16: case 0x17: start(Transfer::Play, Format::Two, command_ & 1); break;
    case 0x20: answers_.push_back(0x80); break;
    case 0x24: start(Transfer::Record, Format::Pcm, false); break;
    case 0x40: timeConstant_ = arguments_[0]; break;
    case 0x74: case 0x75: start(Transfer::Play, Format::Four, command_ & 1); break;
    case 0x76: case 0x77: start(Transfer::Play, Format::TwoSix, command_ & 1); break;
    case 0x80: start(Transfer::Silence, Format::Pcm, false); break;
    case 0xD0: paused_ = true; break;
    case 0xD4: paused_ = false; break;
    case 0xD1: speaker_ = true; break;
    case 0xD3: speaker_ = false; break;
    case 0xE1:  // version
        answers_.push_back(1);
        answers_.push_back(5);
        break;
    case 0xF2: irq_ = true; break;
    case 0xF8: answers_.push_back(0); break;
    default: break;  // the MIDI port's, those of later versions and invalid ones
    }
}

// ---------------------------------------------------------------------------
// Transfers
// ---------------------------------------------------------------------------

int SoundBlaster::period() const
{
    const int fastest = transfer_ == Transfer::Record ? kFastestRecording : kFastestPlaying;
    return std::max(256 - timeConstant_, fastest) * kMicrosecondUnits;
}

void SoundBlaster::start(Transfer t, Format f, bool reference)
{
    transfer_ = t;
    format_ = f;
    left_ = (arguments_[0] | arguments_[1] << 8) + 1;
    reference_ = reference;
    paused_ = starved_ = false;
    packedLeft_ = 0;
    due_ = period();
    if (t == Transfer::Silence)
        level_ = 0x80;
}

// Takes the next sample out of the byte that holds several. Each is a sign and a size;
// large ones make the steps larger and the smallest make them smaller.
void SoundBlaster::unpack()
{
    static constexpr int twoSixUnits[] = {1, 2, 4, 8, 10};
    int bits, last, larger;
    int sample;
    if (format_ == Format::Four) {
        bits = 3, last = 3, larger = 5;
        sample = packed_ >> 4;
        packed_ = uint8_t(packed_ << 4);
    } else if (format_ == Format::TwoSix) {
        bits = 2, last = 4, larger = 3;
        sample = packed_ >> 5;  // the third has only two bits; the lowest is missing
        packed_ = uint8_t(packed_ << 3);
    } else {
        bits = 1, last = 5, larger = 1;
        sample = packed_ >> 6;
        packed_ = uint8_t(packed_ << 2);
    }
    --packedLeft_;
    stepSize_ = std::min(stepSize_, last);  // a transfer in another format may have left a larger one
    const int size = sample & ((1 << bits) - 1), unit = format_ == Format::TwoSix ? twoSixUnits[stepSize_] : 1 << stepSize_;
    const int change = size * unit + unit / 2;
    level_ = uint8_t(std::clamp(level_ + (sample >> bits ? -change : change), 0, 255));
    if (size >= larger)
        stepSize_ = std::min(stepSize_ + 1, last);
    else if (!size)
        stepSize_ = std::max(stepSize_ - 1, 0);
}

void SoundBlaster::nextSample()
{
    if (packedLeft_) {
        unpack();
        due_ += period();
        return;
    }
    if (!left_) {
        transfer_ = Transfer::None;
        irq_ = true;
        return;
    }
    bool terminal = false;
    uint8_t v = 0x80;
    starved_ = transfer_ == Transfer::Play     ? !dma_.memoryToDevice(kDmaChannel, v, terminal)
               : transfer_ == Transfer::Record ? !dma_.deviceToMemory(kDmaChannel, v, terminal)
                                               : false;
    if (starved_) {  // until a program has set up the controller
        due_ = 0;
        return;
    }
    --left_;
    due_ += period();
    if (transfer_ != Transfer::Play)
        return;
    if (format_ == Format::Pcm || reference_) {
        level_ = v;
        if (std::exchange(reference_, false))
            stepSize_ = 0;
        return;
    }
    packed_ = v;
    packedLeft_ = format_ == Format::Four ? 2 : format_ == Format::TwoSix ? 3 : 4;
    unpack();
}

// ---------------------------------------------------------------------------
// Time and sound
// ---------------------------------------------------------------------------

int SoundBlaster::quietClocks() const
{
    // One that waits for the DMA controller has tried in vain; only a program can help.
    return running() && !starved_ ? quietFor(untilNext()) : kQuiet;
}

void SoundBlaster::tick(int clocks)
{
    busy_ = std::max(0, busy_ - clocks);
    if (waking_ > 0 && (waking_ -= clocks) <= 0)
        answers_.push_back(0xAA);
    if (running() && starved_)
        nextSample();
    while (clocks > 0) {
        int n = std::min({clocks, Saa1099::kSampleClocks - chipClocks_, (kBusHz - phase_ + kSampleRate - 1) / kSampleRate});
        const bool moving = running() && !starved_;
        if (moving)
            n = std::min(n, std::max(untilNext(), 1));
        clocks -= n;

        digitalSum_ += speaker_ ? int64_t(level_ - 0x80) * n : 0;
        fmSum_ += int64_t(fmLevel_) * n;
        cmsSum_ += int64_t(cmsLevel_) * n;
        count_ += n;
        phase_ += n * kSampleRate;
        if (phase_ >= kBusHz)
            finishSample();

        chipClocks_ += n;
        if (chipClocks_ == Saa1099::kSampleClocks) {
            chipClocks_ = 0;
            fmLevel_ = fm_.sample();
            cmsLevel_ = cms_[0].sample() + cms_[1].sample();
        }
        if (moving && (due_ -= n * kClockUnits) <= 0)
            nextSample();
    }
}

void SoundBlaster::finishSample()
{
    phase_ -= kBusHz;
    // Each part alone can be about as loud as the speaker.
    const float x = (float(digitalSum_) * 96.0f + float(fmSum_) * 1.25f + float(cmsSum_) * 3.0f) / float(count_);
    // Neither digital sound nor the Game Blaster's chips are symmetrical.
    dc_ += (x - dc_) * 0.002f;
    if (samples_.size() < size_t(kSampleRate))
        samples_.push_back(int16_t(std::clamp(x - dc_, -32768.0f, 32767.0f)));
    digitalSum_ = fmSum_ = cmsSum_ = 0;
    count_ = 0;
}

} // namespace fb

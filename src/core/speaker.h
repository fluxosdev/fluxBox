// Turns the 1-bit speaker line into PCM by averaging it over each output sample.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace fb {

class Speaker {
public:
    static constexpr int kSampleRate = 48000;
    static constexpr int kPitRate = 1193182;

    // `ticks` clocks of the timer with the line at `level`.
    void tick(bool level, int ticks = 1)
    {
        while (ticks > 0) {
            const int n = std::min(ticks, (kPitRate - phase_ + kSampleRate - 1) / kSampleRate);
            ticks -= n;
            sum_ += level ? n : 0;
            count_ += n;
            phase_ += n * kSampleRate;
            if (phase_ >= kPitRate)
                finishSample();
        }
    }

    std::vector<int16_t> take()
    {
        std::vector<int16_t> out;
        out.swap(samples_);
        return out;
    }

private:
    void finishSample()
    {
        phase_ -= kPitRate;
        const float x = float(sum_) / float(count_);
        // Single-pole DC blocker, like the coupling of the real cone.
        dc_ += (x - dc_) * 0.002f;
        if (samples_.size() < kSampleRate)
            samples_.push_back(int16_t((x - dc_) * 12000.0f));
        sum_ = count_ = 0;
    }

    int sum_ = 0, count_ = 0, phase_ = 0;
    float dc_ = 0;
    std::vector<int16_t> samples_;
};

} // namespace fb

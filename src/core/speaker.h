// Turns the 1-bit speaker line into PCM by averaging it over each output sample.
#pragma once

#include <cstdint>
#include <vector>

namespace fb {

class Speaker {
public:
    static constexpr int kSampleRate = 48000;
    static constexpr int kPitRate = 1193182;

    void tick(bool level)
    {
        sum_ += level;
        ++count_;
        phase_ += kSampleRate;
        if (phase_ < kPitRate)
            return;
        phase_ -= kPitRate;
        const float x = float(sum_) / float(count_);
        // Single-pole DC blocker, like the coupling of the real cone.
        dc_ += (x - dc_) * 0.002f;
        if (samples_.size() < kSampleRate)
            samples_.push_back(int16_t((x - dc_) * 12000.0f));
        sum_ = count_ = 0;
    }

    std::vector<int16_t> take()
    {
        std::vector<int16_t> out;
        out.swap(samples_);
        return out;
    }

private:
    int sum_ = 0, count_ = 0, phase_ = 0;
    float dc_ = 0;
    std::vector<int16_t> samples_;
};

} // namespace fb

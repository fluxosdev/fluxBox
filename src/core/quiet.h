// How devices tell the machine when they next need attention.
//
// Nearly always nothing happens in a device from one instruction to the next except
// that its counters move. Each device therefore has a quietClocks(): as long as the
// clocks passed to tick() from now on add up to LESS than that, it makes no difference
// whether they come in one call or in many, and nothing changes that others see
// without asking: no interrupt line, no DMA cycle, no lost bus clocks. 0 is always a
// correct answer, just a slow one. The answer holds until somebody accesses the
// device in another way.
#pragma once

#include <algorithm>
#include <cstdint>

namespace fb {

// "Until further notice". Small enough to be multiplied by a few clocks.
constexpr int kQuiet = 1 << 20;

// The answer of a device that counts `left` down to 0 and then does something.
constexpr int quietFor(int64_t left) { return int(std::clamp<int64_t>(left, 0, kQuiet)); }

} // namespace fb

// Host keyboard events to scancodes of the PC's keyboards.
#pragma once

#include <cstdint>

class QKeyEvent;

// Returns the XT's code for a key, plus 100h for the keys that the 101-key keyboard has a
// second time or that sends more for them. 0 for keys the machine does not get.
uint16_t pcScancode(const QKeyEvent &event);

// Host keyboard events to 83-key XT scancodes.
#pragma once

#include <cstdint>

class QKeyEvent;

// Returns 0 for keys the original keyboard does not have.
uint8_t xtScancode(const QKeyEvent &event);

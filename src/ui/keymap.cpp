#include "keymap.h"

#include "core/ascii_keys.h"

#include <QHash>
#include <QKeyEvent>

namespace {

// Fallback for platforms without usable hardware scancodes, and the source of
// truth for keys the XT keyboard only has on its numeric pad.
uint8_t fromQtKey(const QKeyEvent &event)
{
    static const QHash<int, uint8_t> keys = {
        {Qt::Key_Escape, 0x01}, {Qt::Key_Backspace, 0x0E}, {Qt::Key_Tab, 0x0F}, {Qt::Key_Backtab, 0x0F},
        {Qt::Key_Return, 0x1C}, {Qt::Key_Enter, 0x1C}, {Qt::Key_Control, 0x1D}, {Qt::Key_Shift, 0x2A},
        {Qt::Key_Print, 0x37}, {Qt::Key_Alt, 0x38}, {Qt::Key_AltGr, 0x38}, {Qt::Key_Space, 0x39},
        {Qt::Key_CapsLock, 0x3A}, {Qt::Key_NumLock, 0x45}, {Qt::Key_ScrollLock, 0x46},
        {Qt::Key_Pause, 0x45}, {Qt::Key_Cancel, 0x46},  // Ctrl+Pause, which is Break: Ctrl+Scroll Lock on the XT
        {Qt::Key_Home, 0x47}, {Qt::Key_Up, 0x48}, {Qt::Key_PageUp, 0x49},
        {Qt::Key_Left, 0x4B}, {Qt::Key_Clear, 0x4C}, {Qt::Key_Right, 0x4D}, {Qt::Key_End, 0x4F},
        {Qt::Key_Down, 0x50}, {Qt::Key_PageDown, 0x51}, {Qt::Key_Insert, 0x52}, {Qt::Key_Delete, 0x53},
    };
    const int key = event.key();
    if (key >= Qt::Key_F1 && key <= Qt::Key_F10)
        return uint8_t(0x3B + key - Qt::Key_F1);
    if (event.modifiers() & Qt::KeypadModifier) {
        static const uint8_t digits[] = {0x52, 0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49};
        if (key >= Qt::Key_0 && key <= Qt::Key_9)
            return digits[key - Qt::Key_0];
        switch (key) {
        case Qt::Key_Minus: return 0x4A;
        case Qt::Key_Plus: return 0x4E;
        case Qt::Key_Period: return 0x53;
        case Qt::Key_Asterisk: return 0x37;
        }
    }
    if (const auto it = keys.find(key); it != keys.end())
        return *it;
    if (key > 0x20 && key < 0x7F)
        return fb::asciiKey(char(key)).scancode;
    return 0;
}

} // namespace

uint8_t xtScancode(const QKeyEvent &event)
{
    quint32 native = event.nativeScanCode();
    bool haveSet1 = false;
#if defined(Q_OS_WIN)
    haveSet1 = native != 0;   // set 1, bit 8 marks extended keys
#elif defined(Q_OS_LINUX)
    if (native > 8) {         // evdev codes offset by 8; 1-83 equal set 1
        native -= 8;
        haveSet1 = true;
    }
#endif
    // Positional mapping for the main block, so every host layout types what
    // the matching XT key would. F11/F12 (57h+) stay with the host.
    if (haveSet1 && native >= 0x01 && native <= 0x53)
        return uint8_t(native);
    if (haveSet1 && (native == 0x57 || native == 0x58))
        return 0;
    return fromQtKey(event);
}

#include "keymap.h"

#include "core/ascii_keys.h"

#include <QHash>
#include <QKeyEvent>

#include <algorithm>
#include <iterator>

namespace {

constexpr uint16_t kNumLock = 0x45, kPause = 0x145, kBreak = 0x146;  // Break is Ctrl+Pause

// For platforms without usable hardware scancodes.
uint16_t fromQtKey(const QKeyEvent &event)
{
    static const QHash<int, uint16_t> keys = {
        {Qt::Key_Escape, 0x01}, {Qt::Key_Backspace, 0x0E}, {Qt::Key_Tab, 0x0F}, {Qt::Key_Backtab, 0x0F},
        {Qt::Key_Return, 0x1C}, {Qt::Key_Enter, 0x11C}, {Qt::Key_Control, 0x1D}, {Qt::Key_Shift, 0x2A},
        {Qt::Key_Print, 0x137}, {Qt::Key_Alt, 0x38}, {Qt::Key_AltGr, 0x138}, {Qt::Key_Space, 0x39},
        {Qt::Key_CapsLock, 0x3A}, {Qt::Key_NumLock, kNumLock}, {Qt::Key_ScrollLock, 0x46},
        {Qt::Key_Pause, kPause}, {Qt::Key_Cancel, kBreak},
        {Qt::Key_Home, 0x147}, {Qt::Key_Up, 0x148}, {Qt::Key_PageUp, 0x149},
        {Qt::Key_Left, 0x14B}, {Qt::Key_Clear, 0x4C}, {Qt::Key_Right, 0x14D}, {Qt::Key_End, 0x14F},
        {Qt::Key_Down, 0x150}, {Qt::Key_PageDown, 0x151}, {Qt::Key_Insert, 0x152}, {Qt::Key_Delete, 0x153},
    };
    const int key = event.key();
    if (key >= Qt::Key_F1 && key <= Qt::Key_F10)
        return uint16_t(0x3B + key - Qt::Key_F1);
    const bool keypad = event.modifiers() & Qt::KeypadModifier;
    if (keypad) {
        static const uint8_t digits[] = {0x52, 0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49};
        if (key >= Qt::Key_0 && key <= Qt::Key_9)
            return digits[key - Qt::Key_0];
        switch (key) {
        case Qt::Key_Minus: return 0x4A;
        case Qt::Key_Plus: return 0x4E;
        case Qt::Key_Period: return 0x53;
        case Qt::Key_Asterisk: return 0x37;
        case Qt::Key_Slash: return 0x135;
        }
    }
    if (const auto it = keys.find(key); it != keys.end())
        return keypad && *it >= 0x147 ? *it & 0xFF : *it;
    if (key > 0x20 && key < 0x7F)
        return fb::asciiKey(char(key)).scancode;
    return 0;
}

// Turns the host's own scancode into the PC's; 0 if there is none for it.
uint16_t fromNative(quint32 native, const QKeyEvent &event)
{
#if defined(Q_OS_WIN)
    // Set 1, where bit 8 marks extended keys, except that these two are the other way round.
    static constexpr uint16_t extended[] = {0x11C, 0x11D, 0x135, 0x137, 0x138, kBreak, 0x147, 0x148, 0x149,
                                            0x14B, 0x14D, 0x14F, 0x150, 0x151, 0x152, 0x153};
    if (native == 0x45)
        return event.key() == Qt::Key_NumLock ? kNumLock : kPause;
    if (native == 0x145)
        return kNumLock;
    if (native == 0x136)  // the right shift key, which is not extended on the wire
        return 0x36;
    if (std::find(std::begin(extended), std::end(extended), native) != std::end(extended))
        return uint16_t(native);
#elif defined(Q_OS_LINUX)
    // evdev codes offset by 8, of which 1 to 88 equal set 1.
    if (native <= 8)
        return 0;
    native -= 8;
    static constexpr uint16_t extended[] = {0x11C, 0x11D, 0x135, 0x137, 0x138, 0, 0x147, 0x148, 0x149,
                                            0x14B, 0x14D, 0x14F, 0x150, 0x151, 0x152, 0x153};
    if (native >= 96 && native < 96 + std::size(extended))
        return extended[native - 96];
    if (native == 119)
        return event.modifiers() & Qt::ControlModifier ? kBreak : kPause;
#else
    return 0;
#endif
    (void)event;
    // 56h is the key next to the left shift key that European keyboards have.
    return (native >= 0x01 && native <= 0x53) || native == 0x56 ? uint16_t(native) : 0;
}

} // namespace

uint16_t pcScancode(const QKeyEvent &event)
{
    // F11 and F12 stay with the host.
    if (event.key() == Qt::Key_F11 || event.key() == Qt::Key_F12)
        return 0;
    // Positional mapping, so that every host layout types what the matching key would.
    if (const uint16_t code = fromNative(event.nativeScanCode(), event))
        return code;
    return fromQtKey(event);
}

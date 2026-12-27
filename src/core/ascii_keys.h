// US-layout ASCII to XT scancode translation, for typing text into the machine.
#pragma once

#include <cstdint>
#include <cstring>

namespace fb {

struct AsciiKey {
    uint8_t scancode = 0;  // 0 = cannot be typed
    bool shift = false;
};

inline AsciiKey asciiKey(char c)
{
    static const char plain[] = "\x1b" "1234567890-=\b\tqwertyuiop[]\n\0asdfghjkl;'`\0\\zxcvbnm,./";
    static const char shifted[] = "\0!@#$%^&*()_+\0\0QWERTYUIOP{}\0\0ASDFGHJKL:\"~\0|ZXCVBNM<>?";
    if (c == '\r')
        c = '\n';
    if (c == ' ')
        return {0x39, false};
    if (c == 0)
        return {};
    if (const void *p = std::memchr(plain, c, sizeof plain - 1))
        return {uint8_t(static_cast<const char *>(p) - plain + 1), false};
    if (const void *p = std::memchr(shifted, c, sizeof shifted - 1))
        return {uint8_t(static_cast<const char *>(p) - shifted + 1), true};
    return {};
}

} // namespace fb

// Motorola MC146818: the AT's real-time clock and its 64 bytes of battery-backed
// memory, where the BIOS keeps the machine's configuration.
#pragma once

#include <array>
#include <cstdint>

namespace fb {

class CmosRtc {
public:
    static constexpr int kSize = 64;

    // Hardware reset: clears the interrupt enables, keeps time and memory.
    void reset();
    void setTime(int year, int month, int day, int weekday, int hour, int minute, int second);

    void select(uint8_t index) { index_ = index & 0x3F; }
    uint8_t read();
    void write(uint8_t v);

    void tick(int clocks);
    int quietClocks() const;  // see quiet.h
    bool irq() const { return flags_ & 0x80; }

    // Direct access to the memory, bypassing the clock registers.
    uint8_t byte(int at) const { return memory_[size_t(at)]; }
    void setByte(int at, uint8_t v) { memory_[size_t(at)] = v; }
    // Stores the checksum the AT BIOS keeps over bytes 10h-2Dh.
    void updateChecksum();

private:
    enum : uint8_t { Periodic = 0x40, Alarm = 0x20, Update = 0x10 };

    void raise(uint8_t cause);
    int64_t periodicClocks() const;
    void advanceSecond();
    bool alarmMatches() const;
    uint8_t encode(int v) const;
    int decode(uint8_t v) const;
    uint8_t encodeHour(int hour) const;
    int decodeHour(uint8_t v) const;

    std::array<uint8_t, kSize> memory_{};
    uint8_t index_ = 0;
    uint8_t flags_ = 0;  // register C
    int second_ = 0, minute_ = 0, hour_ = 0, weekday_ = 1, day_ = 1, month_ = 1, year_ = 0;
    int64_t secondPhase_ = 0;
    int64_t periodicPhase_ = 0;
};

} // namespace fb

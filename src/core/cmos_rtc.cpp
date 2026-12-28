#include "cmos_rtc.h"

#include "quiet.h"

namespace fb {

namespace {
constexpr int64_t kClockHz = 4772727;
constexpr int64_t kUpdateClocks = kClockHz * 2228 / 1000000;  // update-in-progress time

enum Register { A = 0x0A, B = 0x0B, C = 0x0C, D = 0x0D };

int daysInMonth(int month, int year)
{
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2 && year % 4 == 0 ? 29 : days[(month + 11) % 12];  // a program may set month 0
}
} // namespace

void CmosRtc::reset()
{
    memory_[A] = uint8_t(memory_[A] & 0x7F);
    memory_[B] &= 0x87;
    flags_ = 0;
}

void CmosRtc::setTime(int year, int month, int day, int weekday, int hour, int minute, int second)
{
    year_ = year % 100;
    month_ = month;
    day_ = day;
    weekday_ = weekday;
    hour_ = hour;
    minute_ = minute;
    second_ = second;
}

uint8_t CmosRtc::encode(int v) const
{
    return uint8_t(memory_[B] & 0x04 ? v : v / 10 << 4 | v % 10);
}

int CmosRtc::decode(uint8_t v) const
{
    return memory_[B] & 0x04 ? v : (v >> 4) * 10 + (v & 0x0F);
}

uint8_t CmosRtc::encodeHour(int hour) const
{
    if (memory_[B] & 0x02)
        return encode(hour);
    return uint8_t(encode((hour + 11) % 12 + 1) | (hour >= 12 ? 0x80 : 0));
}

int CmosRtc::decodeHour(uint8_t v) const
{
    if (memory_[B] & 0x02)
        return decode(v);
    return decode(v & 0x7F) % 12 + (v & 0x80 ? 12 : 0);
}

uint8_t CmosRtc::read()
{
    switch (index_) {
    case 0x00: return encode(second_);
    case 0x02: return encode(minute_);
    case 0x04: return encodeHour(hour_);
    case 0x06: return encode(weekday_);
    case 0x07: return encode(day_);
    case 0x08: return encode(month_);
    case 0x09: return encode(year_);
    case A: {
        const bool updating = !(memory_[B] & 0x80) && secondPhase_ >= kClockHz - kUpdateClocks;
        return uint8_t(memory_[A] | (updating ? 0x80 : 0));
    }
    case C: {
        const uint8_t v = flags_;
        flags_ = 0;
        return v;
    }
    case D: return 0x80;  // the battery is good
    default: return memory_[index_];
    }
}

void CmosRtc::write(uint8_t v)
{
    switch (index_) {
    case 0x00: second_ = decode(v) % 60; break;
    case 0x02: minute_ = decode(v) % 60; break;
    case 0x04: hour_ = decodeHour(v) % 24; break;
    case 0x06: weekday_ = decode(v); break;
    case 0x07: day_ = decode(v); break;
    case 0x08: month_ = decode(v); break;
    case 0x09: year_ = decode(v); break;
    case A:
        // The divider restarts half a second before the next update.
        if ((memory_[A] & 0x60) == 0x60 && (v & 0x60) != 0x60)
            secondPhase_ = kClockHz / 2;
        memory_[A] = v & 0x7F;
        break;
    case B:
        memory_[B] = uint8_t(v & 0x80 ? v & ~0x10 : v);
        raise(0);
        break;
    case C: case D: break;
    default: memory_[index_] = v; break;
    }
}

void CmosRtc::raise(uint8_t cause)
{
    // The interrupt goes away with its enable bit, too.
    flags_ = uint8_t((flags_ & 0x7F) | cause);
    flags_ = uint8_t(flags_ | (flags_ & memory_[B] & (Periodic | Alarm | Update) ? 0x80 : 0));
}

bool CmosRtc::alarmMatches() const
{
    auto matches = [](uint8_t alarm, int now) { return alarm >= 0xC0 || alarm == now; };
    return matches(memory_[1], encode(second_)) && matches(memory_[3], encode(minute_))
           && matches(memory_[5], encodeHour(hour_));
}

void CmosRtc::advanceSecond()
{
    if (++second_ < 60)
        return;
    second_ = 0;
    if (++minute_ < 60)
        return;
    minute_ = 0;
    if (++hour_ < 24)
        return;
    hour_ = 0;
    weekday_ = weekday_ % 7 + 1;
    if (++day_ <= daysInMonth(month_, year_))
        return;
    day_ = 1;
    if (++month_ <= 12)
        return;
    month_ = 1;
    year_ = (year_ + 1) % 100;
}

// Between periodic interrupts; 0 if there are none.
int64_t CmosRtc::periodicClocks() const
{
    const int rate = memory_[A] & 0x0F;
    return rate ? (kClockHz << (rate < 3 ? rate + 6 : rate - 1)) / 32768 : 0;
}

int CmosRtc::quietClocks() const
{
    if ((memory_[A] & 0x60) == 0x60)
        return kQuiet;
    const int64_t period = periodicClocks(), second = kClockHz - secondPhase_;
    return quietFor(period ? std::min(period - periodicPhase_, second) : second);
}

void CmosRtc::tick(int clocks)
{
    if ((memory_[A] & 0x60) == 0x60)
        return;  // divider held in reset
    if (const int64_t period = periodicClocks()) {
        periodicPhase_ += clocks;
        while (periodicPhase_ >= period) {
            periodicPhase_ -= period;
            raise(Periodic);
        }
    }
    secondPhase_ += clocks;
    if (secondPhase_ < kClockHz)
        return;
    secondPhase_ -= kClockHz;
    if (memory_[B] & 0x80)
        return;  // software is setting the clock
    advanceSecond();
    raise(uint8_t(Update | (alarmMatches() ? Alarm : 0)));
}

void CmosRtc::updateChecksum()
{
    unsigned sum = 0;
    for (size_t i = 0x10; i <= 0x2D; ++i)
        sum += memory_[i];
    memory_[0x2E] = uint8_t(sum >> 8);
    memory_[0x2F] = uint8_t(sum);
}

} // namespace fb

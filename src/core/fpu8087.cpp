#include "fpu8087.h"

#include <algorithm>
#include <bit>
#include <compare>
#include <utility>

namespace fb {

namespace {

constexpr int kBias = 16383;
constexpr uint16_t kMaxExponent = 0x7FFF;
constexpr uint64_t kTop = uint64_t(1) << 63;
constexpr int kExponentAdjust = 24576;  // for results that trap on overflow or underflow

constexpr Fpu::Reg kIndefinite{0xC000000000000000, 0xFFFF};
constexpr Fpu::Reg kOne{kTop, kBias};

uint16_t get16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }
void put16(uint8_t *p, unsigned v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }

uint64_t getBytes(const uint8_t *p, int size)
{
    uint64_t v = 0;
    for (int i = size; i-- > 0;)
        v = v << 8 | p[i];
    return v;
}
void putBytes(uint8_t *p, int size, uint64_t v)
{
    for (int i = 0; i < size; ++i, v >>= 8)
        p[i] = uint8_t(v);
}

// --- 128-bit integers ------------------------------------------------------

struct U128 {
    uint64_t hi = 0, lo = 0;
    bool operator==(const U128 &) const = default;
    auto operator<=>(const U128 &) const = default;
};

U128 plus(U128 a, U128 b, bool &carry)
{
    U128 r{0, a.lo + b.lo};
    const uint64_t c = r.lo < a.lo;
    r.hi = a.hi + b.hi;
    carry = r.hi < a.hi;
    r.hi += c;
    carry |= r.hi < c;
    return r;
}

U128 minus(U128 a, U128 b) { return {a.hi - b.hi - (a.lo < b.lo), a.lo - b.lo}; }

U128 shiftLeft(U128 a, int n)
{
    if (n == 0) return a;
    if (n >= 64) return {n == 64 ? a.lo : a.lo << (n - 64), 0};
    return {a.hi << n | a.lo >> (64 - n), a.lo << n};
}

// Bits that fall off the end are remembered in the lowest one if `sticky`.
U128 shiftRight(U128 a, int n, bool sticky)
{
    if (n == 0) return a;
    if (n >= 128) return {0, uint64_t(sticky && (a.hi | a.lo))};
    U128 r;
    uint64_t lost;
    if (n >= 64) {
        r = {0, n == 64 ? a.hi : a.hi >> (n - 64)};
        lost = a.lo | (n == 64 ? 0 : a.hi << (128 - n));
    } else {
        r = {a.hi >> n, a.hi << (64 - n) | a.lo >> n};
        lost = a.lo << (64 - n);
    }
    r.lo |= sticky && lost;
    return r;
}

U128 times(uint64_t a, uint64_t b)
{
    const uint64_t al = uint32_t(a), ah = a >> 32, bl = uint32_t(b), bh = b >> 32;
    const uint64_t ll = al * bl, lh = al * bh, hl = ah * bl;
    const uint64_t mid = (ll >> 32) + uint32_t(lh) + uint32_t(hl);
    return {ah * bh + (lh >> 32) + (hl >> 32) + (mid >> 32), mid << 32 | uint32_t(ll)};
}

int leadingZeros(U128 a) { return a.hi ? std::countl_zero(a.hi) : 64 + std::countl_zero(a.lo); }

} // namespace

// ---------------------------------------------------------------------------
// Numbers
// ---------------------------------------------------------------------------

// A register taken apart. Finite numbers are normalised, whatever their encoding.
struct Fpu::Num {
    enum Kind { Zero, Finite, Infinite, Nan } kind = Zero;
    bool negative = false;
    bool denormal = false;
    int exponent = 0;  // biased as in the register, but may be out of its range
    uint64_t sig = 0;
};

Fpu::Num Fpu::unpack(const Reg &r)
{
    Num n;
    n.negative = r.se & 0x8000;
    const int e = r.se & kMaxExponent;
    if (e == kMaxExponent) {
        n.kind = r.sig << 1 ? Num::Nan : Num::Infinite;
        return n;
    }
    if (!r.sig)
        return n;
    const int shift = std::countl_zero(r.sig);
    n.kind = Num::Finite;
    n.denormal = e == 0;
    n.exponent = std::max(e, 1) - shift;
    n.sig = r.sig << shift;
    return n;
}

// A 128-bit precise number for the transcendental functions; results are cut
// off, not rounded. The value is m / 2^127 * 2^exponent.
struct Fpu::Wide {
    bool negative = false;
    int exponent = 0;
    U128 m;

    bool zero() const { return !(m.hi | m.lo); }

    static Wide make(bool negative, int exponent, U128 m)
    {
        if (!(m.hi | m.lo))
            return {};
        const int n = leadingZeros(m);
        return {negative, exponent - n, shiftLeft(m, n)};
    }
    static Wide integer(int64_t v)
    {
        return make(v < 0, 63, {v < 0 ? 0 - uint64_t(v) : uint64_t(v), 0});
    }
    static Wide from(const Num &n) { return {n.negative, n.exponent - kBias, {n.sig, 0}}; }

    Wide operator-() const { return {!negative, exponent, m}; }
    Wide abs() const { return {false, exponent, m}; }

    friend Wide operator+(Wide a, Wide b)
    {
        if (a.zero()) return b;
        if (b.zero()) return a;
        if (a.exponent < b.exponent || (a.exponent == b.exponent && a.m < b.m))
            std::swap(a, b);
        const U128 small = shiftRight(b.m, a.exponent - b.exponent, false);
        if (a.negative != b.negative)
            return make(a.negative, a.exponent, minus(a.m, small));
        bool carry;
        const U128 sum = plus(a.m, small, carry);
        if (!carry)
            return {a.negative, a.exponent, sum};
        U128 r = shiftRight(sum, 1, false);
        r.hi |= kTop;
        return {a.negative, a.exponent + 1, r};
    }
    friend Wide operator-(const Wide &a, const Wide &b) { return a + -b; }

    friend Wide operator*(const Wide &a, const Wide &b)
    {
        if (a.zero() || b.zero()) return {};
        const U128 high = times(a.m.hi, b.m.hi);
        const uint64_t cross = times(a.m.hi, b.m.lo).hi, cross2 = times(a.m.lo, b.m.hi).hi;
        bool carry;
        U128 r = plus(high, {0, cross}, carry);
        r = plus(r, {0, cross2}, carry);
        return make(a.negative != b.negative, a.exponent + b.exponent + 1, r);
    }

    friend Wide operator/(const Wide &a, const Wide &b)
    {
        if (a.zero()) return {};
        U128 rest = a.m, q;
        bool carry = false;
        for (int i = 0; i < 128; ++i) {
            q = shiftLeft(q, 1);
            if (carry || rest >= b.m) {
                rest = minus(rest, b.m);
                q.lo |= 1;
            }
            carry = rest.hi & kTop;
            rest = shiftLeft(rest, 1);
        }
        return make(a.negative != b.negative, a.exponent - b.exponent, q);
    }

    friend Wide operator/(const Wide &a, uint32_t b)
    {
        uint64_t rest = 0;
        U128 q;
        for (int i = 3; i >= 0; --i) {
            const uint64_t part = i >= 2 ? a.m.hi >> (i - 2) * 32 : a.m.lo >> i * 32;
            rest = rest << 32 | uint32_t(part);
            (i >= 2 ? q.hi : q.lo) |= rest / b << (i & 1) * 32;
            rest %= b;
        }
        return make(a.negative, a.exponent, q);
    }

    bool negligible(const Wide &against) const { return zero() || exponent < against.exponent - 128; }

    // x + x^3/3 + x^5/5 ... with all signs positive, or alternating for the arc tangent.
    static Wide oddSeries(const Wide &x, bool alternating)
    {
        const Wide square = alternating ? -(x * x) : x * x;
        Wide sum = x, power = x;
        for (uint32_t n = 3;; n += 2) {
            power = power * square;
            const Wide term = power / n;
            if (term.negligible(sum))
                return sum;
            sum = sum + term;
        }
    }

    // atan(k / 8), each found from the one before.
    static const Wide &arcTangentOf(int eighths)
    {
        static const std::array<Wide, 9> table = [] {
            std::array<Wide, 9> t{};
            for (int k = 1; k <= 8; ++k)
                t[size_t(k)] = t[size_t(k - 1)] + oddSeries(integer(8) / integer(64 + k * (k - 1)), true);
            return t;
        }();
        return table[size_t(eighths)];
    }
    static Wide pi() { Wide w = arcTangentOf(8); w.exponent += 2; return w; }
    static Wide halfPi() { Wide w = arcTangentOf(8); w.exponent += 1; return w; }

    // Takes x to within a quarter turn of zero and returns the quarter turns taken off.
    static int64_t sineAndCosine(Wide x, Wide &sine, Wide &cosine)
    {
        const int64_t turns = (x / halfPi()).nearestInteger();
        if (turns)
            x = x - integer(turns) * halfPi();
        // Both together: each term is the last one times x / k.
        Wide term = x;
        sine = x;
        cosine = integer(1);
        for (uint32_t k = 2; !x.zero(); ++k) {
            term = term * x / k;
            if (term.negligible(k & 1 ? sine : cosine))
                break;
            Wide &sum = k & 1 ? sine : cosine;
            sum = k >> 1 & 1 ? sum - term : sum + term;
        }
        return turns;
    }

    static const Wide &ln2()
    {
        static const Wide w = [] { Wide v = oddSeries(integer(1) / integer(3), false); ++v.exponent; return v; }();
        return w;
    }
    // log2((1 + s) / (1 - s))
    static Wide log2OfRatio(const Wide &s)
    {
        if (s.zero()) return {};
        Wide v = oddSeries(s, false);
        ++v.exponent;
        return v / ln2();
    }
    int64_t nearestInteger() const  // for magnitudes below 2^63
    {
        if (zero() || exponent < -1) return 0;
        const int64_t v = int64_t(((m.hi >> (62 - exponent)) + 1) >> 1);
        return negative ? -v : v;
    }
};

// ---------------------------------------------------------------------------
// Exceptions and rounding
// ---------------------------------------------------------------------------

bool Fpu::masked(uint8_t exception)
{
    sw_ |= exception;
    return (cw_ & exception) == exception;
}

int Fpu::precision() const
{
    switch (cw_ >> 8 & 3) {
    case 0: return 24;
    case 2: return 53;
    default: return 64;
    }
}

// Whether to round away from zero, given the part below the last bit.
bool Fpu::roundUp(bool negative, bool odd, uint64_t rest) const
{
    switch (rounding()) {
    case 0: return rest > kTop || (rest == kTop && odd);
    case 1: return negative && rest;
    case 2: return !negative && rest;
    default: return false;
    }
}

// Rounds hi:lo, whose top bit is set, to a register. Bit 0 of `lo` stands for
// everything beyond it.
Fpu::Reg Fpu::pack(bool negative, int exponent, uint64_t hi, uint64_t lo, int bits)
{
    const uint16_t sign = negative ? 0x8000 : 0;
    const bool tiny = exponent < 1;
    bool trapped = false;
    if (tiny) {
        trapped = !(cw_ & U);
        if (trapped) {
            exponent += kExponentAdjust;
            if (exponent < 1) {
                sw_ |= U | P;
                return {0, sign};
            }
        } else {
            const U128 v = shiftRight({hi, lo}, 1 - exponent, true);
            hi = v.hi;
            lo = v.lo;
            exponent = 0;
        }
    }

    uint64_t rest = lo;
    const int drop = 64 - bits;
    if (drop) {
        rest = hi << bits | (lo != 0);
        hi = hi >> drop << drop;
    }
    const uint64_t unit = uint64_t(1) << drop;
    if (rest) {
        sw_ |= P;
        if (roundUp(negative, hi & unit, rest)) {
            hi += unit;
            if (!hi) {
                hi = kTop;
                ++exponent;
            }
        }
    }
    if (tiny && !trapped && (hi & kTop))
        exponent = 1;  // rounded up to the smallest normal number
    if (tiny && (trapped || rest || rounding() == 3))
        sw_ |= U;

    if (exponent >= kMaxExponent) {
        if (masked(O)) {
            sw_ |= P;
            const int rc = rounding();
            if (rc == 3 || (rc == 1 && !negative) || (rc == 2 && negative))
                return {~uint64_t(0) << drop, uint16_t(sign | 0x7FFE)};
            return {kTop, uint16_t(sign | kMaxExponent)};
        }
        exponent -= kExponentAdjust;
        if (exponent >= kMaxExponent) {
            sw_ |= P;
            return {kTop, uint16_t(sign | kMaxExponent)};
        }
    }
    return {hi, uint16_t(sign | exponent)};
}

Fpu::Reg Fpu::pack(const Wide &w)
{
    if (w.zero())
        return {0, uint16_t(w.negative ? 0x8000 : 0)};
    return pack(w.negative, w.exponent + kBias, w.m.hi, w.m.lo | 1);
}

// The magnitude, rounded as the control word says.
uint64_t Fpu::toInteger(const Num &n, bool &inexact, bool &tooLarge) const
{
    inexact = tooLarge = false;
    if (n.kind == Num::Zero)
        return 0;
    const int shift = kBias + 63 - n.exponent;
    if (shift < 0) {
        tooLarge = true;
        return 0;
    }
    const U128 v = shiftRight({n.sig, 0}, shift, true);
    inexact = v.lo;
    const uint64_t r = v.hi + roundUp(n.negative, v.hi & 1, v.lo);
    tooLarge = r < v.hi;
    return r;
}

// ---------------------------------------------------------------------------
// Register stack
// ---------------------------------------------------------------------------

// Reads ST(i). An empty register is an invalid operation and reads as indefinite.
bool Fpu::fetch(int i, Reg &out)
{
    const size_t n = size_t(top_ + i) & 7;
    if (empty_[n]) {
        out = kIndefinite;
        return stackFault(false);
    }
    out = reg_[n];
    return true;
}

// An invalid operation caused by a full or empty stack, which only the 387 tells apart.
bool Fpu::stackFault(bool overflow)
{
    if (is387())
        sw_ = uint16_t((sw_ & ~0x0200) | 0x40 | (overflow ? 0x0200 : 0));
    return masked(I);
}

void Fpu::set(int i, const Reg &r)
{
    const size_t n = size_t(top_ + i) & 7;
    reg_[n] = r;
    empty_[n] = false;
}

bool Fpu::push(const Reg &r)
{
    const bool full = !empty_[size_t(top_ - 1) & 7];
    if (full && !stackFault(true))
        return false;
    top_ = (top_ - 1) & 7;
    set(0, full ? kIndefinite : r);
    return true;
}

// For instructions that replace ST and push another result. With a full stack
// both results are indefinite.
bool Fpu::roomForSecond()
{
    if (empty_[size_t(top_ - 1) & 7])
        return true;
    if (stackFault(true)) {
        set(0, kIndefinite);
        push(kIndefinite);
    }
    return false;
}

void Fpu::pop()
{
    empty_[size_t(top_)] = true;
    top_ = (top_ + 1) & 7;
}

void Fpu::setCodes(int c3, int c2, int c0)
{
    sw_ = uint16_t((sw_ & ~0x4500) | c3 << 14 | c2 << 10 | c0 << 8);
}

// Passes a NaN on as a result. Before the 387 every NaN signals an invalid
// operation; the 387 has quiet ones, and turns the others into them.
bool Fpu::propagate(Reg &nan)
{
    if (!is387())
        return masked(I);
    const bool quiet = nan.sig >> 62 & 1;
    nan.sig |= uint64_t(3) << 62;
    return quiet || masked(I);
}

bool Fpu::invalid(Reg &out)
{
    out = kIndefinite;
    return masked(I);
}

// ---------------------------------------------------------------------------
// Conversions
// ---------------------------------------------------------------------------

bool Fpu::loadReal(const uint8_t *data, int size, Reg &out)
{
    if (size == 10) {
        out = {getBytes(data, 8), get16(data + 8)};
        return true;
    }
    const int fraction = size == 4 ? 23 : 52;
    const int maxExponent = size == 4 ? 0xFF : 0x7FF;
    const uint64_t v = getBytes(data, size);
    const uint16_t sign = v >> (size * 8 - 1) ? 0x8000 : 0;
    const int e = int(v >> fraction) & maxExponent;
    const uint64_t bits = v << (63 - fraction) & ~kTop;
    if (e == maxExponent) {
        out = {kTop | bits, uint16_t(sign | kMaxExponent)};
        return !is387() || !bits || propagate(out);
    } else if (e) {
        out = {kTop | bits, uint16_t(sign | (e - maxExponent / 2 + kBias))};
    } else if (!bits) {
        out = {0, sign};
    } else {
        const int shift = std::countl_zero(bits);
        out = {bits << shift, uint16_t(sign | (1 - maxExponent / 2 + kBias - shift))};
        return masked(D);
    }
    return true;
}

bool Fpu::storeReal(uint8_t *data, int size, const Reg &r)
{
    if (size == 10) {
        putBytes(data, 8, r.sig);
        put16(data + 8, r.se);
        return true;
    }
    const int fraction = size == 4 ? 23 : 52;
    const int maxExponent = size == 4 ? 0xFF : 0x7FF;
    const uint64_t sign = uint64_t(r.se >> 15) << (size * 8 - 1);
    const uint64_t infinity = uint64_t(maxExponent) << fraction;
    const Num n = unpack(r);
    uint64_t v = 0;
    if (n.kind == Num::Infinite) {
        v = infinity;
    } else if (n.kind == Num::Nan) {
        Reg nan = r;
        if (is387() && !propagate(nan))
            return false;
        const uint64_t bits = nan.sig << 1 >> (64 - fraction);
        v = infinity | (bits ? bits : 1);
    } else if (n.kind == Num::Finite) {
        const int exponent = n.exponent - kBias + maxExponent / 2;
        const bool tiny = exponent < 1;
        const U128 bits = shiftRight({n.sig, 0}, 63 - fraction + (tiny ? 1 - exponent : 0), true);
        // The top bit adds one to the exponent field, and so may the rounding.
        v = (tiny ? 0 : uint64_t(exponent - 1) << fraction) + bits.hi + roundUp(n.negative, bits.hi & 1, bits.lo);
        if (exponent >= maxExponent || v >= infinity) {
            if (!masked(O))
                return false;
            sw_ |= P;
            const int rc = rounding();
            v = rc == 3 || (rc == 1 && !n.negative) || (rc == 2 && n.negative) ? infinity - 1 : infinity;
        } else {
            if (tiny && (!(cw_ & U) || bits.lo || rounding() == 3) && !masked(U))
                return false;
            if (bits.lo)
                sw_ |= P;
        }
    }
    putBytes(data, size, sign | v);
    return true;
}

Fpu::Reg Fpu::fromInteger(int64_t v)
{
    if (!v)
        return {};
    const uint64_t magnitude = v < 0 ? 0 - uint64_t(v) : uint64_t(v);
    const int shift = std::countl_zero(magnitude);
    return {magnitude << shift, uint16_t((v < 0 ? 0x8000 : 0) | (kBias + 63 - shift))};
}

bool Fpu::storeInteger(uint8_t *data, int size, const Reg &r)
{
    const Num n = unpack(r);
    const uint64_t limit = uint64_t(1) << (size * 8 - 1);  // also the integer indefinite
    bool inexact = false, tooLarge = n.kind == Num::Infinite || n.kind == Num::Nan;
    uint64_t v = tooLarge ? 0 : toInteger(n, inexact, tooLarge);
    if (tooLarge || v > limit || (v == limit && !n.negative)) {
        if (!masked(I))
            return false;
        v = limit;
    } else {
        if (inexact)
            sw_ |= P;
        if (n.negative)
            v = 0 - v;
    }
    putBytes(data, size, v);
    return true;
}

Fpu::Reg Fpu::fromBcd(const uint8_t *data)
{
    int64_t v = 0;
    for (int i = 9; i-- > 0;)
        v = v * 100 + (data[i] >> 4) * 10 + (data[i] & 15);
    Reg r = fromInteger(v);
    r.se = uint16_t((r.se & 0x7FFF) | (data[9] & 0x80) << 8);
    return r;
}

// Before the 387 this ignores the rounding mode and rounds to the nearest integer, halves away from zero.
bool Fpu::storeBcd(uint8_t *data, const Reg &r)
{
    const Num n = unpack(r);
    uint64_t v = 0, rest = 0;
    bool bad = n.kind == Num::Infinite || n.kind == Num::Nan || (n.kind == Num::Finite && n.exponent >= kBias + 60);
    if (!bad && n.kind == Num::Finite) {
        const U128 bits = shiftRight({n.sig, 0}, kBias + 63 - n.exponent, true);
        rest = bits.lo;
        v = bits.hi + (is387() ? uint64_t(roundUp(n.negative, bits.hi & 1, rest)) : rest >> 63);
        bad = v > 999999999999999999;
    }
    if (bad) {
        if (!masked(I))
            return false;
        std::fill_n(data, 7, uint8_t(0));
        data[7] = 0xC0;
        data[8] = data[9] = 0xFF;
        return true;
    }
    if (rest)
        sw_ |= P;
    for (int i = 0; i < 9; ++i, v /= 100)
        data[i] = uint8_t(v / 10 % 10 << 4 | v % 10);
    data[9] = n.negative ? 0x80 : 0;
    return true;
}

// ---------------------------------------------------------------------------
// Arithmetic
// ---------------------------------------------------------------------------

// Common handling of NaNs and denormals. Sets `done` when `out` is already the
// result; returns false when an unmasked exception ends the instruction.
bool Fpu::operandsValid(const Num &a, const Num &b, const Reg &ra, const Reg &rb, Reg &out, bool &done)
{
    done = false;
    if (a.kind == Num::Nan || b.kind == Num::Nan) {
        done = true;
        out = b.kind != Num::Nan || (a.kind == Num::Nan && ra.sig >= rb.sig) ? ra : rb;
        // One signalling operand is enough, whichever is passed on.
        const bool signals = is387() && ((a.kind == Num::Nan && !(ra.sig >> 62 & 1)) || (b.kind == Num::Nan && !(rb.sig >> 62 & 1)));
        return propagate(out) && (!signals || masked(I));
    }
    return !(a.denormal || b.denormal) || masked(D);
}

// op as encoded in the instructions: 0 a+b, 1 a*b, 4 a-b, 5 b-a, 6 a/b, 7 b/a
bool Fpu::arithmetic(int op, const Reg &ra, const Reg &rb, Reg &out)
{
    Num a = unpack(ra), b = unpack(rb);
    if ((op == 6 && b.kind == Num::Zero) || (op == 7 && a.kind == Num::Zero))
        a.denormal = b.denormal = false;  // dividing by zero comes first
    bool done;
    if (!operandsValid(a, b, ra, rb, out, done))
        return false;
    if (done)
        return true;
    switch (op) {
    case 0: return add(a, b, false, out);
    case 1: return multiply(a, b, out);
    case 4: return add(a, b, true, out);
    case 5: return add(b, a, true, out);
    case 6: return divide(a, b, out);
    default: return divide(b, a, out);
    }
}

bool Fpu::add(const Num &a, const Num &b, bool subtract, Reg &out)
{
    const bool bNegative = b.negative != subtract;
    const auto signedZero = [](bool negative) { return Reg{0, uint16_t(negative ? 0x8000 : 0)}; };
    if (a.kind == Num::Infinite || b.kind == Num::Infinite) {
        if (a.kind == b.kind && (!affine() || a.negative != bNegative))
            return invalid(out);
        out = {kTop, uint16_t((a.kind == Num::Infinite ? a.negative : bNegative) ? 0xFFFF : 0x7FFF)};
        return true;
    }
    if (a.kind == Num::Zero && b.kind == Num::Zero) {
        out = signedZero(a.negative == bNegative ? a.negative : rounding() == 1);
        return true;
    }
    if (a.kind == Num::Zero || b.kind == Num::Zero) {
        const Num &n = a.kind == Num::Zero ? b : a;
        out = pack(a.kind == Num::Zero ? bNegative : a.negative, n.exponent, n.sig, 0, precision());
        return true;
    }

    const bool swap = a.exponent < b.exponent || (a.exponent == b.exponent && a.sig < b.sig);
    const Num &big = swap ? b : a, &small = swap ? a : b;
    const bool negative = swap ? bNegative : a.negative;
    const U128 low = shiftRight({small.sig, 0}, big.exponent - small.exponent, true);
    int exponent = big.exponent;
    U128 r;
    if (a.negative == bNegative) {
        bool carry;
        r = plus({big.sig, 0}, low, carry);
        if (carry) {
            r = shiftRight(r, 1, true);
            r.hi |= kTop;
            ++exponent;
        }
    } else {
        r = minus({big.sig, 0}, low);
        if (!(r.hi | r.lo)) {
            out = signedZero(rounding() == 1);
            return true;
        }
        const int shift = leadingZeros(r);
        r = shiftLeft(r, shift);
        exponent -= shift;
    }
    out = pack(negative, exponent, r.hi, r.lo, precision());
    return true;
}

bool Fpu::multiply(const Num &a, const Num &b, Reg &out)
{
    const bool negative = a.negative != b.negative;
    const uint16_t sign = negative ? 0x8000 : 0;
    if (a.kind == Num::Infinite || b.kind == Num::Infinite) {
        if (a.kind == Num::Zero || b.kind == Num::Zero)
            return invalid(out);
        out = {kTop, uint16_t(sign | kMaxExponent)};
        return true;
    }
    if (a.kind == Num::Zero || b.kind == Num::Zero) {
        out = {0, sign};
        return true;
    }
    U128 r = times(a.sig, b.sig);
    int exponent = a.exponent + b.exponent - kBias + 1;
    if (!(r.hi & kTop)) {
        r = shiftLeft(r, 1);
        --exponent;
    }
    out = pack(negative, exponent, r.hi, r.lo, precision());
    return true;
}

bool Fpu::divide(const Num &a, const Num &b, Reg &out)
{
    const bool negative = a.negative != b.negative;
    const uint16_t sign = negative ? 0x8000 : 0;
    if (a.kind == Num::Infinite || b.kind == Num::Zero) {
        if (a.kind == b.kind)
            return invalid(out);
        out = {kTop, uint16_t(sign | kMaxExponent)};
        return a.kind == Num::Infinite || masked(Z);
    }
    if (a.kind == Num::Zero || b.kind == Num::Infinite) {
        out = {0, sign};
        return true;
    }
    int exponent = a.exponent - b.exponent + kBias;
    uint64_t rest = a.sig;
    bool carry = false;
    if (a.sig < b.sig) {
        carry = true;  // the top bit is always set
        rest <<= 1;
        --exponent;
    }
    U128 q;
    for (int i = 0; i < 128; ++i) {
        q = shiftLeft(q, 1);
        if (carry || rest >= b.sig) {
            rest -= b.sig;
            q.lo |= 1;
        }
        carry = rest & kTop;
        rest <<= 1;
    }
    out = pack(negative, exponent, q.hi, q.lo | (carry || rest), precision());
    return true;
}

// Sets the condition codes; false when an unmasked exception ends the instruction.
bool Fpu::compare(const Reg &ra, const Reg &rb, bool quiet)
{
    const Num a = unpack(ra), b = unpack(rb);
    const bool aInfinite = a.kind == Num::Infinite, bInfinite = b.kind == Num::Infinite;
    // Projective infinity has no sign and no order; it only equals itself.
    if (a.kind == Num::Nan || b.kind == Num::Nan || (!affine() && aInfinite != bInfinite)) {
        setCodes(1, 1, 1);
        auto signals = [](const Num &n, const Reg &r) { return n.kind == Num::Nan && !(r.sig >> 62 & 1); };
        return (quiet && !signals(a, ra) && !signals(b, rb)) || masked(I);
    }
    int order;
    if ((a.kind == Num::Zero && b.kind == Num::Zero) || (!affine() && aInfinite)) {
        order = 0;
    } else {
        const auto rank = [](const Num &n) { return n.kind == Num::Zero ? 0 : n.negative ? -1 : 1; };
        order = rank(a) - rank(b);
        if (!order) {
            const int ea = aInfinite ? 1 << 20 : a.exponent, eb = bInfinite ? 1 << 20 : b.exponent;
            order = ea != eb ? ea - eb : a.sig == b.sig ? 0 : a.sig > b.sig ? 1 : -1;
            if (a.negative)
                order = -order;
        }
    }
    setCodes(order == 0, 0, order < 0);
    return !(a.denormal || b.denormal) || masked(D);
}

void Fpu::squareRoot()
{
    clocks_ = 183;
    Reg r;
    if (!fetch(0, r))
        return;
    const Num n = unpack(r);
    if (n.kind == Num::Nan) {
        if (propagate(r))
            set(0, r);
        return;
    }
    if (n.kind == Num::Zero)
        return;
    if (n.negative || (n.kind == Num::Infinite && !affine())) {
        if (invalid(r))
            set(0, r);
        return;
    }
    if (n.kind == Num::Infinite || (n.denormal && !masked(D)))
        return;

    // Digit by digit, two bits of the operand per bit of the root.
    const int e = n.exponent - kBias;
    const bool odd = e & 1;
    U128 operand = odd ? U128{n.sig, 0} : shiftRight({n.sig, 0}, 1, false);
    U128 rest;
    uint64_t root = 0;
    for (int i = 0; i < 64; ++i) {
        rest = shiftLeft(rest, 2);
        rest.lo |= operand.hi >> 62;
        operand = shiftLeft(operand, 2);
        const U128 trial{root >> 62, root << 2 | 1};
        root <<= 1;
        if (rest >= trial) {
            rest = minus(rest, trial);
            root |= 1;
        }
    }
    const uint64_t below = !(rest.hi | rest.lo) ? 0 : rest > U128{0, root} ? kTop | 1 : 1;
    set(0, pack(false, (e - odd) / 2 + kBias, root, below, precision()));
}

// FPREM, or FPREM1, whose quotient is rounded to the nearest integer.
void Fpu::remainder(bool nearest)
{
    clocks_ = 125;
    Reg ra, rb, out;
    if (!fetch(0, ra) || !fetch(1, rb))
        return;
    Num a = unpack(ra);
    const Num b = unpack(rb);
    const bool undefined = a.kind == Num::Infinite || b.kind == Num::Zero;
    a.denormal &= !undefined;
    bool done;
    if (!operandsValid(a, b, ra, rb, out, done))
        return;
    if (!done && undefined) {
        if (!invalid(out))
            return;
        done = true;
    }
    if (done) {
        set(0, out);
        return;
    }
    uint64_t quotient = 0;
    bool partial = false;
    const int distance = a.exponent - b.exponent;
    if (a.kind == Num::Finite && b.kind == Num::Finite && distance >= 0) {
        partial = distance >= 64;
        const int steps = partial ? 32 + distance % 32 : distance + 1;
        uint64_t rest = a.sig;
        bool carry = false;
        for (int i = 0; i < steps; ++i) {
            if (i) {
                carry = rest & kTop;
                rest <<= 1;
            }
            quotient <<= 1;
            if (carry || rest >= b.sig) {
                rest -= b.sig;
                quotient |= 1;
            }
        }
        bool negative = a.negative;
        if (nearest && !partial && (rest > b.sig - rest || (rest == b.sig - rest && (quotient & 1)))) {
            rest = b.sig - rest;
            ++quotient;
            negative = !negative;
        }
        if (rest) {
            const int shift = std::countl_zero(rest);
            out = pack(negative, a.exponent - (steps - 1) - shift, rest << shift, 0);
        } else {
            out = {0, uint16_t(ra.se & 0x8000)};
        }
        set(0, out);
    } else if (nearest && a.kind == Num::Finite && b.kind == Num::Finite && distance == -1 && a.sig > b.sig) {
        // More than half of the divisor, so the nearest quotient is 1.
        const uint64_t rest = b.sig * 2 - a.sig;
        const int shift = std::countl_zero(rest);
        quotient = 1;
        set(0, pack(!a.negative, a.exponent - shift, rest << shift, 0));
    }
    if (partial) {
        sw_ |= 0x0400;
        return;
    }
    setCodes(quotient >> 1 & 1, 0, quotient >> 2 & 1);
    sw_ = uint16_t((sw_ & ~0x0200) | (quotient & 1) << 9);
}

void Fpu::roundToInteger()
{
    clocks_ = 45;
    Reg r;
    if (!fetch(0, r))
        return;
    const Num n = unpack(r);
    if (n.kind == Num::Nan) {
        if (propagate(r))
            set(0, r);
        return;
    }
    if (n.kind != Num::Finite || (n.denormal && !masked(D)) || n.exponent >= kBias + 63)
        return;
    bool inexact, tooLarge;
    const uint64_t v = toInteger(n, inexact, tooLarge);
    if (inexact)
        sw_ |= P;
    const uint16_t sign = r.se & 0x8000;
    if (!v) {
        set(0, {0, sign});
        return;
    }
    const int shift = std::countl_zero(v);
    set(0, {v << shift, uint16_t(sign | (kBias + 63 - shift))});
}

void Fpu::scale()
{
    clocks_ = 35;
    Reg ra, rb, out;
    if (!fetch(0, ra) || !fetch(1, rb))
        return;
    const Num a = unpack(ra), b = unpack(rb);
    bool done;
    if (!operandsValid(a, b, ra, rb, out, done))
        return;
    if (done) {
        set(0, out);
        return;
    }
    if (b.kind == Num::Infinite) {
        // Zero times infinity, or infinity times zero.
        if (a.kind == (b.negative ? Num::Infinite : Num::Zero)) {
            if (invalid(out))
                set(0, out);
        } else {
            set(0, b.negative ? Reg{0, uint16_t(ra.se & 0x8000)} : Reg{kTop, uint16_t(ra.se | kMaxExponent)});
        }
        return;
    }
    if (a.kind != Num::Finite || b.kind == Num::Zero || b.exponent < kBias)
        return;
    int by = b.exponent > kBias + 16 ? 1 << 17 : int(b.sig >> (kBias + 63 - b.exponent));
    if (b.negative)
        by = -by;
    set(0, pack(a.negative, a.exponent + by, a.sig, 0));
}

void Fpu::extract()
{
    clocks_ = 50;
    Reg r;
    if (!fetch(0, r))
        return;
    if (!roomForSecond())
        return;
    const Num n = unpack(r);
    if ((n.kind == Num::Nan && !propagate(r)) || (n.denormal && !masked(D)))
        return;
    Reg exponent = r, significand = r;
    if (is387() && n.kind == Num::Zero) {
        if (!masked(Z))
            return;
        exponent = {kTop, 0xFFFF};
    }
    if (n.kind == Num::Finite) {
        exponent = fromInteger(n.exponent - kBias);
        significand = {n.sig, uint16_t((r.se & 0x8000) | kBias)};
    } else if (n.kind == Num::Infinite) {
        exponent.se = kMaxExponent;
    }
    set(0, exponent);
    push(significand);
}

void Fpu::examine()
{
    clocks_ = 17;
    const Reg &r = st(0);
    const int e = r.se & kMaxExponent;
    int code;  // C3 C2 C0
    if (empty_[size_t(top_)])
        code = 5;
    else if (e == kMaxExponent)
        code = r.sig << 1 ? 1 : 3;
    else if (e == 0)
        code = r.sig ? 6 : 4;
    else
        code = r.sig & kTop ? 2 : 0;  // normal or unnormal
    setCodes(code >> 2, code >> 1 & 1, code & 1);
    sw_ = uint16_t((sw_ & ~0x0200) | r.se >> 15 << 9);
}

// ---------------------------------------------------------------------------
// Transcendental functions
// ---------------------------------------------------------------------------

// Before the 387, Intel only defines the first four for part of the number line.
// Outside it they return the mathematical result where there is one.

void Fpu::tangent()
{
    clocks_ = 450;
    Reg r;
    if (!fetch(0, r))
        return;
    if (!roomForSecond())
        return;
    const Num n = unpack(r);
    if (outOfRange(n))
        return;
    if ((n.kind == Num::Nan && !propagate(r)) || (n.denormal && !masked(D)))
        return;
    if (n.kind == Num::Infinite && !invalid(r))
        return;
    if (n.kind == Num::Finite && n.exponent < kBias + 61) {
        Wide sine, cosine;
        const int64_t turns = Wide::sineAndCosine(Wide::from(n), sine, cosine);
        r = pack(turns & 1 ? -(cosine / sine) : sine / cosine);
    }
    set(0, r);
    push(n.kind == Num::Finite || n.kind == Num::Zero ? kOne : r);
}

// The 387 leaves arguments of 2^63 and more alone and says so in C2.
bool Fpu::outOfRange(const Num &n)
{
    if (!is387())
        return false;
    const bool tooLarge = n.kind == Num::Finite && n.exponent >= kBias + 63;
    sw_ = uint16_t((sw_ & ~0x0400) | (tooLarge ? 0x0400 : 0));
    return tooLarge;
}

// FSIN, FCOS and, for both at once, FSINCOS.
void Fpu::sineCosine(bool wantSine, bool wantCosine)
{
    clocks_ = 500;
    Reg r;
    if (!fetch(0, r))
        return;
    const bool both = wantSine && wantCosine;
    if (both && !roomForSecond())
        return;
    const Num n = unpack(r);
    if (outOfRange(n) || (n.kind == Num::Nan && !propagate(r)) || (n.denormal && !masked(D)))
        return;
    if (n.kind == Num::Infinite && !invalid(r))
        return;
    Reg first = r, second = r;
    if (n.kind == Num::Zero) {
        second = kOne;
    } else if (n.kind == Num::Finite) {
        Wide sine, cosine;
        const int64_t turns = Wide::sineAndCosine(Wide::from(n), sine, cosine);
        if (turns & 1) {
            std::swap(sine, cosine);
            cosine = -cosine;
        }
        if (turns & 2) {
            sine = -sine;
            cosine = -cosine;
        }
        if (wantSine)
            first = pack(sine);
        if (wantCosine)
            second = pack(cosine);
    }
    set(0, wantSine ? first : second);
    if (both)
        push(second);
}

// ST(1) = arctan(ST(1) / ST), then pops.
void Fpu::arcTangent()
{
    clocks_ = 650;
    Reg rx, ry, out;
    if (!fetch(0, rx) || !fetch(1, ry))
        return;
    const Num x = unpack(rx), y = unpack(ry);
    bool done;
    if (!operandsValid(x, y, rx, ry, out, done))
        return;
    if (!done) {
        Wide angle;  // of the point (|x|, |y|)
        const bool flat = y.kind == Num::Zero || (x.kind == Num::Infinite && y.kind != Num::Infinite);
        if (x.kind == Num::Infinite && y.kind == Num::Infinite) {
            angle = Wide::arcTangentOf(8);
        } else if (!flat && (x.kind == Num::Zero || y.kind == Num::Infinite)) {
            angle = Wide::halfPi();
        } else if (!flat) {
            Wide a = Wide::from(y).abs(), b = Wide::from(x).abs();
            const bool steep = b.exponent < a.exponent || (b.exponent == a.exponent && b.m < a.m);
            if (steep)
                std::swap(a, b);
            const Wide t = a / b;
            Wide scaled = t;
            scaled.exponent += 3;
            const int k = int(scaled.nearestInteger());
            const Wide c = Wide::integer(k) / 8;
            const Wide part = k ? (t - c) / (Wide::integer(1) + t * c) : t;
            angle = part.zero() ? Wide::arcTangentOf(k) : Wide::arcTangentOf(k) + Wide::oddSeries(part, true);
            if (steep)
                angle = Wide::halfPi() - angle;
        }
        if (x.negative)
            angle = Wide::pi() - angle;
        angle.negative = y.negative;
        out = pack(angle);
    }
    set(1, out);
    pop();
}

// ST = 2^ST - 1
void Fpu::power()
{
    clocks_ = 500;
    Reg r;
    if (!fetch(0, r))
        return;
    const Num n = unpack(r);
    if (n.kind == Num::Nan) {
        if (propagate(r))
            set(0, r);
        return;
    }
    if (n.kind == Num::Infinite && n.negative)
        set(0, {kTop, uint16_t(0x8000 | kBias)});
    if (n.kind != Num::Finite || (n.denormal && !masked(D)) || n.exponent > kBias)
        return;
    const Wide x = Wide::from(n) * Wide::ln2();
    Wide sum = x, term = x;
    for (uint32_t k = 2;; ++k) {
        term = term * x / k;
        if (term.negligible(sum))
            break;
        sum = sum + term;
    }
    set(0, pack(sum));
}

// ST(1) = ST(1) * log2(ST), or log2(ST + 1), then pops.
void Fpu::logarithm(bool plusOne)
{
    clocks_ = plusOne ? 850 : 950;
    Reg rx, ry, out;
    if (!fetch(0, rx) || !fetch(1, ry))
        return;
    const Num x = unpack(rx), y = unpack(ry);
    bool done;
    if (!operandsValid(x, y, rx, ry, out, done))
        return;
    if (!done) {
        Wide argument;  // what the logarithm is taken of
        if (x.kind == Num::Finite)
            argument = Wide::from(x);
        if (plusOne)
            argument = argument + Wide::integer(1);
        const bool infinite = x.kind == Num::Infinite;
        if (infinite ? x.negative : argument.negative) {
            if (!invalid(out))
                return;
        } else if (infinite || argument.zero()) {  // the logarithm is infinite
            if (y.kind == Num::Zero) {
                if (!invalid(out))
                    return;
            } else {
                if (!infinite && y.kind == Num::Finite && !masked(Z))
                    return;
                out = {kTop, uint16_t(y.negative == infinite ? 0xFFFF : 0x7FFF)};
            }
        } else {
            Wide log;
            if (plusOne && x.kind == Num::Finite && x.exponent < kBias - 1) {
                const Wide v = Wide::from(x);
                log = Wide::log2OfRatio(v / (v + Wide::integer(2)));
            } else {
                // Split off the power of two, leaving a factor near 1.
                int e = argument.exponent;
                argument.exponent = 0;
                if (argument.m.hi > 0xB504F333F9DE6484) {
                    argument.exponent = -1;
                    ++e;
                }
                const Wide one = Wide::integer(1);
                log = Wide::integer(e) + Wide::log2OfRatio((argument - one) / (argument + one));
            }
            if (y.kind == Num::Infinite) {
                if (!log.zero())
                    out = {kTop, uint16_t(y.negative != log.negative ? 0xFFFF : 0x7FFF)};
                else if (!invalid(out))
                    return;
            } else if (y.kind == Num::Zero || log.zero()) {
                const bool logNegative = log.zero() ? plusOne && x.negative : log.negative;
                out = {0, uint16_t(y.negative != logNegative ? 0x8000 : 0)};
            } else {
                out = pack(Wide::from(y) * log);
            }
        }
    }
    set(1, out);
    pop();
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

void Fpu::reset()
{
    protectedMode_ = wide_ = false;
    reg_ = {};
    busy_ = 0;
    initialize();
}

void Fpu::initialize()
{
    // The 8087 has an interrupt enable mask in bit 7 and starts with it set.
    cw_ = model_ == Model::I8087 ? 0x03FF : 0x037F;
    sw_ = 0;
    top_ = 0;
    empty_.fill(true);
    at_ = {};
    opcode_ = 0;
}

uint16_t Fpu::statusWord() const
{
    const bool pending = exceptionPending();
    return uint16_t(sw_ | top_ << 11 | (pending ? 0x80 : 0) | (busy_ || pending ? 0x8000 : 0));
}

uint16_t Fpu::tagWord() const
{
    uint16_t tags = 0;
    for (size_t i = 8; i-- > 0;) {
        const Reg &r = reg_[i];
        const int e = r.se & kMaxExponent;
        const int tag = empty_[i] ? 3 : e == 0 && !r.sig ? 1 : e == 0 || e == kMaxExponent || !(r.sig & kTop) ? 2 : 0;
        tags = uint16_t(tags << 2 | tag);
    }
    return tags;
}

// 14 bytes, or 28 with 32-bit operands. In real mode the addresses are linear ones,
// next to the opcode.
void Fpu::storeEnvironment(uint8_t *data) const
{
    const uint32_t code = (uint32_t(at_.cs) << 4) + at_.ip, operand = (uint32_t(at_.segment) << 4) + at_.offset;
    if (wide_) {
        putBytes(data, 4, 0xFFFF0000 | cw_);
        putBytes(data + 4, 4, 0xFFFF0000 | statusWord());
        putBytes(data + 8, 4, 0xFFFF0000 | tagWord());
        putBytes(data + 12, 4, protectedMode_ ? at_.ip : code & 0xFFFF);
        putBytes(data + 16, 4, protectedMode_ ? uint32_t(opcode_) << 16 | at_.cs : (code >> 4 & 0x0FFFF000) | opcode_);
        putBytes(data + 20, 4, protectedMode_ ? at_.offset : operand & 0xFFFF);
        putBytes(data + 24, 4, protectedMode_ ? at_.segment : operand >> 4 & 0x0FFFF000);
        return;
    }
    put16(data, cw_);
    put16(data + 2, statusWord());
    put16(data + 4, tagWord());
    if (protectedMode_) {
        put16(data + 6, at_.ip);
        put16(data + 8, at_.cs);
        put16(data + 10, at_.offset);
        put16(data + 12, at_.segment);
        return;
    }
    put16(data + 6, code);
    put16(data + 8, (code >> 4 & 0xF000) | opcode_);
    put16(data + 10, operand);
    put16(data + 12, operand >> 4 & 0xF000);
}

void Fpu::loadEnvironment(const uint8_t *data)
{
    const int step = wide_ ? 4 : 2;
    cw_ = get16(data);
    const uint16_t status = get16(data + step);
    sw_ = status & (is387() ? 0x477F : 0x473F);
    top_ = status >> 11 & 7;
    const uint16_t tags = get16(data + 2 * step);
    for (size_t i = 0; i < 8; ++i)
        empty_[i] = (tags >> i * 2 & 3) == 3;
    if (wide_) {
        auto dword = [data](int at) { return uint32_t(getBytes(data + at, 4)); };
        const uint32_t code = dword(16), segment = dword(24);
        opcode_ = uint16_t((protectedMode_ ? code >> 16 : code) & 0x07FF);
        if (protectedMode_)
            at_ = {uint16_t(code), dword(12), uint16_t(segment), dword(20)};
        else  // linear addresses, kept as an offset from segment 0
            at_ = {0, (code & 0x0FFFF000) << 4 | (dword(12) & 0xFFFF), 0,
                   (segment & 0x0FFFF000) << 4 | (dword(20) & 0xFFFF)};
        return;
    }
    at_ = {get16(data + 8), get16(data + 6), get16(data + 12), get16(data + 10)};
    if (!protectedMode_) {
        opcode_ = at_.cs & 0x07FF;
        at_.cs &= 0xF000;
        at_.segment &= 0xF000;
    }
}

// ---------------------------------------------------------------------------
// Instructions
// ---------------------------------------------------------------------------

Fpu::Operand Fpu::operand(unsigned opcode, bool wide)
{
    if ((opcode & 0xC0) == 0xC0)
        return {};
    const int environment = wide ? 28 : 14;
    const unsigned form = opcode >> 3 & 7;
    const bool write = form & 2;  // of the load and store groups: FST and FSTP
    switch (opcode >> 8) {
    case 0: case 2: return {4, false};
    case 4: return {8, false};
    case 6: return {2, false};
    case 1:
        switch (form) {
        case 0: case 2: case 3: return {4, write};
        case 4: case 6: return {environment, write};
        case 5: case 7: return {2, write};
        default: return {};
        }
    case 3:
        switch (form) {
        case 0: case 2: case 3: return {4, write};
        case 5: case 7: return {10, write};
        default: return {};
        }
    case 5:
        switch (form) {
        case 0: case 2: case 3: return {8, write};
        case 4: case 6: return {environment + 80, write};
        case 7: return {2, true};
        default: return {};
        }
    default:
        switch (form) {
        case 0: case 2: case 3: return {2, write};
        case 4: case 6: return {10, write};
        case 5: case 7: return {8, write};
        default: return {};
        }
    }
}

bool Fpu::synchronizes(unsigned opcode)
{
    if ((opcode & 0xC0) == 0xC0)
        return !((opcode >= 0x3E0 && opcode <= 0x3E4) || opcode == 0x7E0);
    const unsigned form = opcode >> 3 & 7;
    return !((opcode >> 8 == 1 || opcode >> 8 == 5) && (form == 6 || form == 7));
}

// The clocks here are the 8087's. Later models are quicker by about these factors.
int Fpu::busyTime() const
{
    switch (model_) {
    case Model::I80387: return clocks_ / 3;
    case Model::I80486: return clocks_ < 150 ? clocks_ / 8 : clocks_ * 2 / 5;
    default: return clocks_;
    }
}

bool Fpu::execute(unsigned opcode, uint8_t *data, const Pointers &at)
{
    const unsigned group = opcode >> 8, form = opcode >> 3 & 7;
    const bool memory = (opcode & 0xC0) != 0xC0;
    const bool control = memory ? (group == 1 && form >= 4) || (group == 5 && form >= 4)
                                : !synchronizes(opcode);
    clocks_ = 0;
    if (is387()) {
        protectedMode_ = at.protectedMode;
        wide_ = at.wide;
    }
    if (!control) {
        opcode_ = uint16_t(opcode);
        at_.cs = at.cs;
        at_.ip = at.ip;
        if (memory) {
            at_.segment = at.segment;
            at_.offset = at.offset;
        }
    }
    bool store = true;
    if (memory)
        store = executeMemory(opcode, data);
    else
        executeRegister(opcode);
    // Control instructions take little time, and software reads the status word
    // right after some of them, so they never leave the busy bit set.
    if (!control)
        busy_ += busyTime() * numerator_ / denominator_;
    return store;
}

bool Fpu::executeMemory(unsigned opcode, uint8_t *data)
{
    const unsigned group = opcode >> 8, form = opcode >> 3 & 7;
    const int size = operand(opcode, wide_).size, environment = wide_ ? 28 : 14;
    Reg r, top;

    if (!(group & 1)) {  // arithmetic with a real or an integer
        const bool integer = group & 2;
        static const int realClocks[8] = {105, 118, 65, 68, 105, 105, 220, 221};
        static const int integerClocks[8] = {120, 130, 80, 82, 120, 120, 230, 230};
        clocks_ = (integer ? integerClocks : realClocks)[form] + (group == 4 ? 5 : 0);
        if (empty_[size_t(top_)]) {
            const bool proceed = stackFault(false);
            if (form == 2 || form == 3)
                setCodes(1, 1, 1);
            else if (proceed)
                set(0, kIndefinite);
            if (proceed && form == 3)
                pop();
            return true;
        }
        top = st(0);
        if (integer)
            r = fromInteger(size == 2 ? int16_t(getBytes(data, 2)) : int32_t(getBytes(data, 4)));
        else if (!loadReal(data, size, r) && form != 2 && form != 3)
            return true;
        if (form == 2 || form == 3) {
            if (compare(top, r) && form == 3 && !(sw_ & ~cw_ & D))
                pop();
        } else if (Reg out; arithmetic(int(form), top, r, out)) {
            set(0, out);
        }
        return true;
    }

    if (group == 1 || group == 5) {  // control instructions
        const bool state = group == 5;
        if (form == 4) {
            loadEnvironment(data);
            for (int i = 0; state && i < 8; ++i)
                loadReal(data + environment + i * 10, 10, reg_[size_t(top_ + i) & 7]);
            return true;
        }
        if (form == 6) {
            storeEnvironment(data);
            if (state) {
                for (int i = 0; i < 8; ++i)
                    storeReal(data + environment + i * 10, 10, st(i));
                initialize();
            } else {
                cw_ |= 0x3F;  // so that a handler can compute without being interrupted
            }
            return true;
        }
        if (form == 5 && !state) {
            cw_ = get16(data);
            return true;
        }
        if (form == 7) {
            put16(data, state ? statusWord() : cw_);
            return true;
        }
    }

    // Loads and stores.
    if (!size)
        return true;  // undefined encodings
    const bool bcd = group == 7 && (form == 4 || form == 6);
    const bool real = group == 1 || group == 5 || size == 10;
    if (!operand(opcode).write) {
        if (bcd) {
            clocks_ = 300;
            r = fromBcd(data);
        } else if (real) {
            clocks_ = size == 4 ? 43 : size == 8 ? 46 : 57;
            if (empty_[size_t(top_ - 1) & 7] && !loadReal(data, size, r))
                return true;
        } else {
            clocks_ = size == 2 ? 50 : size == 4 ? 56 : 64;
            const uint64_t v = getBytes(data, size);
            r = fromInteger(size == 2 ? int16_t(v) : size == 4 ? int32_t(v) : int64_t(v));
        }
        push(r);
        return true;
    }
    if (!fetch(0, top))
        return false;
    if (bcd)
        clocks_ = 530;
    else if (real)
        clocks_ = size == 4 ? 87 : size == 8 ? 100 : 55;
    else
        clocks_ = size == 2 ? 86 : size == 4 ? 88 : 100;
    if (!(bcd ? storeBcd(data, top) : real ? storeReal(data, size, top) : storeInteger(data, size, top)))
        return false;
    if (form != 2)
        pop();
    return true;
}

void Fpu::executeRegister(unsigned opcode)
{
    const unsigned group = opcode >> 8, form = opcode >> 3 & 7;
    const int i = opcode & 7;
    Reg a, b;

    const bool stackArithmetic = group == 0 || group == 4 || group == 6;
    if (stackArithmetic && (form == 2 || form == 3)) {
        // DC D0, DC D8 and DE D0 are undocumented names for FCOM and FCOMP.
        const bool both = group == 6 && form == 3;
        if (both && i != 1)
            return;
        clocks_ = both ? 50 : 45;
        if (!fetch(0, a) || !fetch(i, b)) {
            setCodes(1, 1, 1);
            return;
        }
        if (!compare(a, b))
            return;
        if (form == 3 || group == 6)
            pop();
        if (both)
            pop();
        return;
    }
    if (stackArithmetic) {
        clocks_ = form == 0 || form == 4 || form == 5 ? 85 : form == 1 ? 138 : 198;
        if (!fetch(0, a) || !fetch(i, b) || !arithmetic(int(form), a, b, a))
            return;
        set(group == 0 ? 0 : i, a);
        if (group == 6)
            pop();
        return;
    }

    if (group == 3) {
        switch (opcode & 0xFF) {
        case 0xE0: if (model_ == Model::I8087) cw_ &= uint16_t(~0x80); break;  // FNENI
        case 0xE1: if (model_ == Model::I8087) cw_ |= 0x80; break;             // FNDISI
        case 0xE2: sw_ &= 0x7F00; break;                                       // FNCLEX
        case 0xE3: initialize(); break;                                        // FNINIT
        case 0xE4: if (model_ == Model::I80287) protectedMode_ = true; break;  // FNSETPM
        }
        return;
    }
    if (is387() && (opcode == 0x2E9 || (group == 5 && (form == 4 || form == 5)))) {  // FUCOMPP, FUCOM and FUCOMP
        clocks_ = 72;
        if (!fetch(0, a) || !fetch(i, b)) {
            setCodes(1, 1, 1);
            return;
        }
        if (!compare(a, b, true))
            return;
        if (group == 2 || form == 5)
            pop();
        if (group == 2)
            pop();
        return;
    }
    if (group == 2 || opcode == 0x7E0)
        return;  // undefined, and FNSTSW AX, which the processor completes

    // What is left is D9, and the DD and DF forms, some of which are
    // undocumented second encodings.
    if (form == 1) {  // FXCH
        clocks_ = 12;
        if (fetch(0, a) && fetch(i, b)) {
            set(0, b);
            set(i, a);
        }
        return;
    }
    if (form == 0 && group == 1) {  // FLD ST(i)
        clocks_ = 20;
        if (fetch(i, a))
            push(a);
        return;
    }
    if (form == 0) {  // FFREE, and FFREEP which also pops
        clocks_ = 11;
        empty_[size_t(top_ + i) & 7] = true;
        if (group == 7)
            pop();
        return;
    }
    if (form == 3 || (form == 2 && group != 1)) {  // FSTP and FST
        clocks_ = 18;
        if (!fetch(0, a))
            return;
        set(i, a);
        if (form == 3 || group == 7)
            pop();
        return;
    }
    if (group != 1 || form == 2) {
        clocks_ = group == 1 ? 13 : 0;  // FNOP
        return;
    }

    static constexpr struct { Reg value; int clocks; } constants[] = {
        {kOne, 18},                              // 1
        {{0xD49A784BCD1B8AFE, 0x4000}, 19},      // log2(10)
        {{0xB8AA3B295C17F0BC, 0x3FFF}, 18},      // log2(e)
        {{0xC90FDAA22168C235, 0x4000}, 19},      // pi
        {{0x9A209A84FBCFF799, 0x3FFD}, 21},      // log10(2)
        {{0xB17217F7D1CF79AC, 0x3FFE}, 20},      // ln(2)
        {{0, 0}, 14},                            // 0
    };
    switch (opcode & 0xFF) {
    case 0xE0:  // FCHS
        clocks_ = 15;
        if (fetch(0, a))
            set(0, {a.sig, uint16_t(a.se ^ 0x8000)});
        break;
    case 0xE1:  // FABS
        clocks_ = 14;
        if (fetch(0, a))
            set(0, {a.sig, uint16_t(a.se & 0x7FFF)});
        break;
    case 0xE4:  // FTST
        clocks_ = 42;
        if (fetch(0, a))
            compare(a, {});
        else
            setCodes(1, 1, 1);
        break;
    case 0xE5: examine(); break;
    case 0xE8: case 0xE9: case 0xEA: case 0xEB: case 0xEC: case 0xED: case 0xEE:
        clocks_ = constants[i].clocks;
        push(constants[i].value);
        break;
    case 0xF0: power(); break;
    case 0xF1: logarithm(false); break;
    case 0xF2: tangent(); break;
    case 0xF3: arcTangent(); break;
    case 0xF4: extract(); break;
    case 0xF5: if (is387()) remainder(true); break;
    case 0xF6: clocks_ = 9; top_ = (top_ - 1) & 7; break;
    case 0xF7: clocks_ = 9; top_ = (top_ + 1) & 7; break;
    case 0xF8: remainder(false); break;
    case 0xF9: logarithm(true); break;
    case 0xFA: squareRoot(); break;
    case 0xFB: if (is387()) sineCosine(true, true); break;
    case 0xFC: roundToInteger(); break;
    case 0xFD: scale(); break;
    case 0xFE: if (is387()) sineCosine(true, false); break;
    case 0xFF: if (is387()) sineCosine(false, true); break;
    default: break;
    }
}

} // namespace fb

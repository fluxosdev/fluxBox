#include "cpu386.h"

#include "recompiler386.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

namespace fb {

namespace {
constexpr uint8_t kRealAccess = 0x93;     // present, writable, accessed
constexpr uint8_t kVirtualAccess = 0xF3;  // the same for level 3
constexpr int kMaxInstruction = 15;       // longer ones are a protection fault
constexpr uint32_t kPageMask = 0xFFFFF000;
constexpr uint32_t kCr0Fixed = 0x7FFEFFE0;  // unimplemented bits read as ones
constexpr uint32_t kArithmetic = Cpu386::CF | Cpu386::PF | Cpu386::AF | Cpu386::ZF | Cpu386::SF | Cpu386::OF;

constexpr std::array<uint8_t, 256> kParity = [] {
    std::array<uint8_t, 256> t{};
    for (unsigned i = 0; i < 256; ++i)
        t[i] = std::popcount(i) & 1 ? 0 : uint8_t(Cpu386::PF);
    return t;
}();

template <typename T> constexpr int kBits = int(sizeof(T)) * 8;
template <typename T> constexpr T kTop = T(T(1) << (kBits<T> - 1));

template <typename T> T load(const uint8_t *p)
{
    if constexpr (sizeof(T) == 1)
        return *p;
    else if constexpr (sizeof(T) == 2)
        return uint16_t(p[0] | p[1] << 8);
    else
        return uint32_t(p[0] | p[1] << 8 | p[2] << 16) | uint32_t(p[3]) << 24;
}

template <typename T> void store(uint8_t *p, T v)
{
    for (size_t i = 0; i < sizeof(T); ++i)
        p[i] = uint8_t(v >> (i * 8));
}

template <typename T> uint32_t signExtend(T v) { return uint32_t(int32_t(std::make_signed_t<T>(v))); }
} // namespace

Cpu386::Cpu386(CpuBus &bus) : bus_(bus) { reset(); }
Cpu386::~Cpu386() = default;

bool Cpu386::canRecompile() { return Recompiler386::supported(); }

bool Cpu386::enableRecompiler()
{
    if (!recompiler_)
        recompiler_ = Recompiler386::create(*this);
    return recompiler_ != nullptr;
}

int Cpu386::run(int clocks) { return recompiler_ ? recompiler_->run(clocks) : step(); }

void Cpu386::idled(int64_t clocks)
{
    if (recompiler_)
        recompiler_->idled(clocks);
}

void Cpu386::memoryWritten(const uint8_t *page, uint32_t offset)
{
    if (recompiler_)
        recompiler_->written(page, offset);
}

void Cpu386::become486(uint16_t signature)
{
    is486_ = true;
    signature_ = signature;
    waitStates_ = 0;
    if (recompiler_)
        recompiler_->flush();
}

void Cpu386::setWaitStates(int perMemoryCycle)
{
    waitStates_ = is486_ ? 0 : perMemoryCycle;
    if (recompiler_)
        recompiler_->flush();
}

void Cpu386::reset()
{
    // Address lines A20-A31 stay high until the first far jump.
    s = State{};
    for (Segment &g : s.seg)
        g = {0, kRealAccess, false, 0, 0xFFFF};
    s.seg[CS] = {0xF000, kRealAccess, false, 0xFFFF0000, 0xFFFF};
    s.eip = 0xFFF0;
    s.eflags = AlwaysSet;
    s.regs[EDX] = signature_;
    s.cr0 = is486_ ? CD | NW | ET : kCr0Fixed | (fpu_ ? uint32_t(ET) : 0);
    s.dr[6] = 0xFFFF0FF0;
    s.idt = {0, 0x03FF};
    s.gdt = {0, 0xFFFF};
    halted_ = shutdown_ = inhibitInterrupts_ = inRep_ = waiting_ = false;
    if (recompiler_)
        recompiler_->flush();
    flushTlb();
}

// In real mode the rest of the descriptor cache stays as it was, which is what
// makes "unreal" mode possible.
void Cpu386::loadRealSegment(int reg, uint16_t selector)
{
    Segment &g = s.seg[reg];
    g.selector = selector;
    g.base = uint32_t(selector) << 4;
    if (virtual86()) {
        g.access = kVirtualAccess;
        g.limit = 0xFFFF;
        g.big = false;
    } else {
        g.access = kRealAccess;
    }
    if (reg == CS)
        codePage_ = 1;
}

// ---------------------------------------------------------------------------
// Linear memory
// ---------------------------------------------------------------------------

void Cpu386::flushTlb()
{
    for (TlbEntry &e : tlb_)
        e.page = kNoPage;
    codePage_ = 1;
    if (recompiler_)
        recompiler_->unmapped();
}

// INVLPG
void Cpu386::flushPage(uint32_t linear)
{
    // Even if another page has taken its entry, the page may still be known as the one
    // instructions come from, and to the recompiler.
    TlbEntry &e = tlb_[(linear >> 12) % kTlbSize];
    if (e.page == (linear & kPageMask))
        e.page = kNoPage;
    codePage_ = 1;
    if (recompiler_)
        recompiler_->unmapped(e);
}

void Cpu386::pageFault(uint32_t linear, bool present, bool write, bool user)
{
    s.cr2 = linear;
    saved_.cr2 = linear;  // survives the roll-back
    throw Fault{14, true, uint16_t((present ? 1 : 0) | (write ? 2 : 0) | (user ? 4 : 0))};
}

uint32_t Cpu386::physicalRead32(uint32_t a)
{
    ++busCycles_;
    uint32_t v = 0;
    for (uint32_t i = 0; i < 4; ++i)
        v |= uint32_t(bus_.memRead(a + i)) << (i * 8);
    return v;
}

void Cpu386::fillTlb(TlbEntry &e, uint32_t linear, bool write, bool user)
{
    const uint32_t page = linear & kPageMask;
    uint32_t physical = page;
    uint8_t rights = UserRead | UserWrite | SystemWrite;
    if (s.cr0 & PG) {
        const uint32_t directory = (s.cr3 & kPageMask) + (linear >> 22) * 4;
        const uint32_t pde = physicalRead32(directory);
        if (!(pde & 1))
            pageFault(linear, false, write, user);
        const uint32_t table = (pde & kPageMask) + (linear >> 12 & 0x3FF) * 4;
        const uint32_t pte = physicalRead32(table);
        if (!(pte & 1))
            pageFault(linear, false, write, user);
        // The supervisor may write anywhere, unless an 80486 is told to stop it.
        const uint32_t both = pde & pte;
        const bool protect = is486_ && (s.cr0 & WP);
        if ((user && !(both & 4)) || ((user || protect) && write && !(both & 2)))
            pageFault(linear, true, write, user);
        if (!(pde & 0x20))
            physicalWrite8(directory, uint8_t(pde | 0x20));
        const uint32_t used = pte | 0x20 | (write ? 0x40 : 0);
        if (used != pte)
            physicalWrite8(table, uint8_t(used));
        physical = pte & kPageMask;
        // Pages stay read-only here until the dirty bit is set.
        rights = uint8_t((both & 4 ? UserRead : 0)
                         | (used & 0x40 ? (protect && !(both & 2) ? 0 : SystemWrite) | ((both & 6) == 6 ? UserWrite : 0) : 0));
        clocks_ += 5;
        extraClocks_ += 13;
    }
    e = {page, physical, bus_.directPage(physical, false), bus_.directPage(physical, true), nullptr, rights};
    if (recompiler_)
        recompiler_->mapped(e);
}

inline Cpu386::TlbEntry &Cpu386::translate(uint32_t linear, bool write, bool user)
{
    TlbEntry &e = tlb_[(linear >> 12) % kTlbSize];
    const uint8_t need = write ? user ? UserWrite : SystemWrite : user ? UserRead : 0;
    if (e.page != (linear & kPageMask) || (e.rights & need) != need)
        fillTlb(e, linear, write, user);
    return e;
}

template <typename T> T Cpu386::readLinear(uint32_t a, bool user)
{
    if constexpr (sizeof(T) > 1)
        checkAlignment(a, sizeof(T), false, user);
    const uint32_t at = a & 0xFFF;
    if (at <= 0x1000 - sizeof(T)) {
        const TlbEntry &e = translate(a, false, user);
        busCycles_ += (a & 3) + sizeof(T) > 4 ? 2 : 1;
        if (e.host)
            return load<T>(e.host + at);
        uint8_t bytes[sizeof(T)];
        for (uint32_t i = 0; i < sizeof(T); ++i)
            bytes[i] = bus_.memRead(e.physical + at + i);
        return load<T>(bytes);
    }
    uint8_t bytes[sizeof(T)];
    for (uint32_t i = 0; i < sizeof(T); ++i)
        bytes[i] = readLinear<uint8_t>(a + i, user);
    return load<T>(bytes);
}

template <typename T> void Cpu386::writeLinear(uint32_t a, T v, bool user)
{
    if constexpr (sizeof(T) > 1)
        checkAlignment(a, sizeof(T), true, user);
    const uint32_t at = a & 0xFFF;
    if (at <= 0x1000 - sizeof(T)) {
        const TlbEntry &e = translate(a, true, user);
        busCycles_ += (a & 3) + sizeof(T) > 4 ? 2 : 1;
        if (e.hostWrite) {
            store<T>(e.hostWrite + at, v);
            if (e.code)
                recompiler_->written(*e.code, at, sizeof(T));
            return;
        }
        for (uint32_t i = 0; i < sizeof(T); ++i)
            bus_.memWrite(e.physical + at + i, uint8_t(v >> (i * 8)));
        return;
    }
    translate(a, true, user);  // both pages must be there before anything is written
    translate(a + uint32_t(sizeof(T)) - 1, true, user);
    for (uint32_t i = 0; i < sizeof(T); ++i)
        writeLinear<uint8_t>(a + i, uint8_t(v >> (i * 8)), user);
}

// ---------------------------------------------------------------------------
// Segmented memory and ports
// ---------------------------------------------------------------------------

inline uint32_t Cpu386::linear(int seg, uint32_t off, unsigned size, bool write) const
{
    const Segment &g = s.seg[seg];
    // Writable data that grows upwards, which is nearly everything.
    if ((g.access & 0x9E) == 0x92 && off <= g.limit && g.limit - off >= size - 1)
        return g.base + off;

    const bool data = (g.access & 0x18) == 0x10;
    if (write ? !data || !(g.access & 0x02) : !data && (g.access & 0x1A) != 0x1A)
        gp();
    const bool expandDown = data && (g.access & 0x04);
    const uint32_t top = expandDown ? g.big ? 0xFFFFFFFF : 0xFFFF : g.limit;
    if ((expandDown && off <= g.limit) || off > top || top - off < size - 1)
        faultCode(seg == SS ? 12 : 13, 0);
    return g.base + off;
}

// Above the I/O privilege level, and always in virtual 8086 mode, the bit map in
// the task state segment decides.
void Cpu386::checkPort(uint16_t port, int size)
{
    if (!protectedMode() || (!virtual86() && s.cpl <= iopl()))
        return;
    if ((s.task.access & 0x8F) != 0x8B || s.task.limit < 0x67)
        gp();
    const uint32_t at = readSystem<uint16_t>(s.task.base + 0x66) + port / 8u;
    if (at + 1 > s.task.limit)
        gp();
    const unsigned bits = readSystem<uint16_t>(s.task.base + at) >> (port & 7);
    if (bits & ((1u << size) - 1))
        gp();
}

template <typename T> T Cpu386::in(uint16_t port)
{
    ++busCycles_;
    gen_.yield = true;
    if constexpr (sizeof(T) == 1) {
        return bus_.ioRead(port);
    } else if constexpr (sizeof(T) == 2) {
        return bus_.ioRead16(port);
    } else {
        const uint32_t low = bus_.ioRead16(port);
        return low | uint32_t(bus_.ioRead16(uint16_t(port + 2))) << 16;
    }
}

template <typename T> void Cpu386::out(uint16_t port, T v)
{
    ++busCycles_;
    gen_.yield = true;
    if constexpr (sizeof(T) == 1) {
        bus_.ioWrite(port, v);
    } else if constexpr (sizeof(T) == 2) {
        bus_.ioWrite16(port, v);
    } else {
        bus_.ioWrite16(port, uint16_t(v));
        bus_.ioWrite16(uint16_t(port + 2), uint16_t(v >> 16));
    }
}

inline uint8_t Cpu386::fetch8()
{
    if (++length_ > kMaxInstruction || s.eip > s.seg[CS].limit)
        gp();
    const uint32_t a = s.seg[CS].base + s.eip;
    if ((a & kPageMask) != codePage_) {
        const TlbEntry &e = translate(a, false, userLevel());
        if (!e.host) {
            ++s.eip;
            return bus_.memRead(e.physical + (a & 0xFFF));
        }
        codePage_ = e.page;
        code_ = e.host;
    }
    ++s.eip;
    return code_[a & 0xFFF];
}

template <typename T> T Cpu386::fetch()
{
    if constexpr (sizeof(T) == 1) {
        return fetch8();
    } else {
        uint32_t v = 0;
        for (int i = 0; i < kBits<T>; i += 8)
            v |= uint32_t(fetch8()) << i;
        return T(v);
    }
}

template <typename T> void Cpu386::push(T v)
{
    const uint32_t sp = (s.regs[ESP] - uint32_t(sizeof(T))) & stackMask();
    write<T>(SS, sp, v);
    setSp(sp);
}

template <typename T> T Cpu386::pop()
{
    const T v = peekStack<T>(0);
    setSp(s.regs[ESP] + uint32_t(sizeof(T)));
    return v;
}

// A 32-bit push of a segment register only writes its low half.
void Cpu386::pushSelector(uint16_t v, bool wide)
{
    if (!wide) {
        push<uint16_t>(v);
        return;
    }
    const uint32_t sp = (s.regs[ESP] - 4) & stackMask();
    write<uint16_t>(SS, sp, v);
    setSp(sp);
}

// ---------------------------------------------------------------------------
// Operand decode
// ---------------------------------------------------------------------------

void Cpu386::decodeModRm()
{
    const uint8_t b = fetch8();
    mod_ = b >> 6;
    reg_ = (b >> 3) & 7;
    rm_ = b & 7;
    if (mod_ == 3)
        return;
    if (address32_) {
        decode32();
        return;
    }

    const uint32_t *r = s.regs;
    uint32_t off = 0;
    int seg = DS;
    switch (rm_) {
    case 0: off = r[EBX] + r[ESI]; break;
    case 1: off = r[EBX] + r[EDI]; break;
    case 2: off = r[EBP] + r[ESI]; seg = SS; break;
    case 3: off = r[EBP] + r[EDI]; seg = SS; break;
    case 4: off = r[ESI]; break;
    case 5: off = r[EDI]; break;
    case 6: off = r[EBP]; seg = SS; break;
    case 7: off = r[EBX]; break;
    }
    if (mod_ == 0 && rm_ == 6) {
        off = fetch<uint16_t>();
        seg = DS;
    } else if (mod_ == 1) {
        off += signExtend(fetch8());
    } else if (mod_ == 2) {
        off += fetch<uint16_t>();
    }
    eaOff_ = off & 0xFFFF;
    eaSeg_ = segOverride_ >= 0 ? segOverride_ : seg;
}

void Cpu386::decode32()
{
    uint32_t off = 0;
    int seg = DS;
    int base = rm_;
    if (rm_ == 4) {
        const uint8_t sib = fetch8();
        const int scale = sib >> 6, indexed = sib >> 3 & 7;
        base = sib & 7;
        if (indexed != 4) {
            off = s.regs[indexed] << scale;
            ++clocks_;
            ++extraClocks_;
        }
        if (base == 5 && mod_ == 0) {
            off += fetch<uint32_t>();
        } else {
            // Without an index the scale applies to the base, which is undocumented.
            off += indexed == 4 ? s.regs[base] << scale : s.regs[base];
            if (base == ESP || base == EBP)
                seg = SS;
        }
    } else if (base == 5 && mod_ == 0) {
        off = fetch<uint32_t>();
    } else {
        off = s.regs[base];
        if (base == EBP)
            seg = SS;
    }
    if (mod_ == 1)
        off += signExtend(fetch8());
    else if (mod_ == 2)
        off += fetch<uint32_t>();
    eaOff_ = off;
    eaSeg_ = segOverride_ >= 0 ? segOverride_ : seg;
}

// LOCK is only allowed on instructions that read, change and write memory.
void Cpu386::checkLock(uint8_t op)
{
    const uint32_t ip = s.eip;
    const int length = length_;
    bool allowed = false;
    int second = -1;
    if (op == 0x0F)
        second = fetch8();
    const uint8_t modRm = fetch8();
    const int group = modRm >> 3 & 7;
    if (op < 0x38)
        allowed = (op & 7) < 2;
    if (op >= 0x80 && op <= 0x83)
        allowed = group != 7;
    if (op == 0x86 || op == 0x87)
        allowed = true;
    if (op == 0xF6 || op == 0xF7)
        allowed = group == 2 || group == 3;
    if (op == 0xFE || op == 0xFF)
        allowed = group < 2;
    if (second == 0xAB || second == 0xB3 || second == 0xBB)
        allowed = true;
    if (second == 0xBA)
        allowed = group > 4;
    if (is486_ && (second == 0xB0 || second == 0xB1 || second == 0xC0 || second == 0xC1))
        allowed = true;
    if (!allowed || modRm >= 0xC0)
        fault(6);
    s.eip = ip;
    length_ = length;
}

// ---------------------------------------------------------------------------
// ALU
// ---------------------------------------------------------------------------

template <typename T> void Cpu386::setSzp(T v)
{
    s.eflags = (s.eflags & ~uint32_t(SF | ZF | PF)) | (v & kTop<T> ? uint32_t(SF) : 0) | (v ? 0 : uint32_t(ZF)) | kParity[uint8_t(v)];
}

// op: 0 ADD, 1 OR, 2 ADC, 3 SBB, 4 AND, 5 SUB, 6 XOR, 7 CMP
template <typename T> T Cpu386::alu(int op, T a, T b)
{
    uint64_t r = 0;
    uint32_t f = 0;
    const unsigned carry = (op == 2 || op == 3) && flag(CF);
    switch (op) {
    case 0: case 2:
        r = uint64_t(a) + b + carry;
        f = (a ^ r) & (b ^ r) & kTop<T> ? uint32_t(OF) : 0;
        break;
    case 3: case 5: case 7:
        r = uint64_t(a) - b - carry;
        f = (a ^ b) & (a ^ r) & kTop<T> ? uint32_t(OF) : 0;
        break;
    case 1: r = a | b; break;
    case 4: r = a & b; break;
    case 6: r = a ^ b; break;
    }
    const T v = T(r);
    if (op != 1 && op != 4 && op != 6)
        f |= uint32_t(r >> kBits<T> & 1) | (uint32_t(a ^ b ^ v) & AF);
    s.eflags = (s.eflags & ~kArithmetic) | f | (v & kTop<T> ? uint32_t(SF) : 0) | (v ? 0 : uint32_t(ZF)) | kParity[uint8_t(v)];
    return v;
}

// INC and DEC leave the carry alone.
template <typename T> T Cpu386::increment(T v, bool down)
{
    const uint32_t carry = s.eflags & CF;
    const T r = alu<T>(down ? 5 : 0, v, T(1));
    s.eflags = (s.eflags & ~uint32_t(CF)) | carry;
    return r;
}

// op: 0 ROL, 1 ROR, 2 RCL, 3 RCR, 4 and 6 SHL, 5 SHR, 7 SAR
template <typename T> T Cpu386::shift(int op, T v, unsigned count)
{
    constexpr unsigned bits = unsigned(kBits<T>);
    count &= 0x1F;
    if (!count)
        return v;
    T r = v;
    bool cf = flag(CF), of = false;
    auto top = [](T x) { return bool(x & kTop<T>); };
    auto next = [](T x) { return bool(x & (kTop<T> >> 1)); };
    // The last bit shifted out. With 16 and 24 a byte lines up with it again.
    auto carried = [&](unsigned bit, bool again) {
        return count <= bits ? bool(v >> bit & 1) : bits == 8 && count % 8 == 0 && again;
    };
    switch (op) {
    case 0:
        r = std::rotl(v, int(count % bits));
        cf = r & 1;
        of = top(r) != cf;
        break;
    case 1:
        r = std::rotr(v, int(count % bits));
        cf = top(r);
        of = top(r) != next(r);
        break;
    case 2: case 3: {  // through the carry: bits + 1 positions
        unsigned n = count % (bits + 1);
        if (op == 3 && n)
            n = bits + 1 - n;
        const uint64_t whole = uint64_t(cf) << bits | v;
        const uint64_t turned = n ? whole << n | whole >> (bits + 1 - n) : whole;
        r = T(turned);
        cf = turned >> bits & 1;
        of = op == 2 ? top(r) != cf : top(r) != next(r);
        break;
    }
    case 4: case 6:
        cf = carried(bits - count, v & 1);
        r = count < bits ? T(v << count) : T(0);
        of = top(r) != cf;
        break;
    case 5: {
        const T last = count <= bits ? T(v >> (count - 1)) : T(0);
        cf = carried(count - 1, top(v));
        r = T(last >> 1);
        of = top(last);
        break;
    }
    case 7: {
        const auto wide = std::make_signed_t<T>(v);
        cf = wide >> std::min(count - 1, bits - 1) & 1;
        r = T(wide >> std::min(count, bits - 1));
        break;
    }
    }
    setFlag(CF, cf);
    setFlag(OF, of);
    if (op >= 4) {
        setFlag(AF, true);
        setSzp(r);
    }
    return r;
}

// SHLD and SHRD.
template <typename T> T Cpu386::doubleShift(T to, T from, unsigned count, bool left)
{
    constexpr unsigned bits = unsigned(kBits<T>);
    count &= 0x1F;
    if (!count)
        return to;
    // With 16-bit operands and a count above 16, what follows the source is the
    // source again.
    T r, last;
    if (left) {
        const uint64_t wide = uint64_t(to) << bits | from;
        auto at = [&](unsigned n) {
            return n <= bits ? T(wide >> (bits - n)) : T(uint32_t(from) << (n - bits) | uint32_t(from) >> (2 * bits - n));
        };
        r = at(count);
        last = at(count - 1);
        setFlag(CF, last & kTop<T>);
    } else {
        const uint64_t wide = uint64_t(from) << bits | to;
        auto at = [&](unsigned n) {
            return n <= bits ? T(wide >> n) : T(uint32_t(from) >> (n - bits) | uint32_t(from) << (2 * bits - n));
        };
        r = at(count);
        last = at(count - 1);
        setFlag(CF, last & 1);
    }
    setFlag(OF, (r ^ last) & kTop<T>);
    setFlag(AF, true);
    setSzp(r);
    return r;
}

// The multiplier adds and shifts, one bit of b per clock, and stops when no bits
// are left. SF, ZF, AF and PF are those of its last addition.
template <typename T> void Cpu386::multiplyFlags(T a, T b, bool isSigned, bool large)
{
    using Signed = std::make_signed_t<T>;
    gen_.operandA = a;  // for the recompiler, which may want the flags again
    gen_.operandB = b;
    const bool negative = isSigned && Signed(b) < 0;
    const T bitsLeft = negative ? T(-b) : b;
    int steps = std::max(std::bit_width(bitsLeft), negative ? std::countr_zero(b) + 4 : 3);
    steps = std::min(steps, kBits<T>);
    const int64_t factor = !isSigned ? int64_t(a) : negative ? -int64_t(Signed(a)) : int64_t(Signed(a));
    const int64_t before = factor * int64_t(bitsLeft & ((T(1) << (steps - 1)) - 1)) >> (steps - 1);
    alu<T>(negative ? 5 : 0, T(before), a);
    setFlag(CF, large);
    setFlag(OF, large);
    clocks_ += multiplyClocks(false) + steps;
}

template <typename T> void Cpu386::multiply(T v, bool isSigned)
{
    constexpr int bits = kBits<T>;
    using Signed = std::make_signed_t<T>;
    const T a = reg<T>(EAX);
    const uint64_t r = isSigned ? uint64_t(int64_t(Signed(a)) * Signed(v)) : uint64_t(a) * v;
    const T low = T(r), high = T(r >> bits);
    if constexpr (sizeof(T) == 1) {
        setReg<uint16_t>(EAX, uint16_t(r));
    } else {
        setReg<T>(EAX, low);
        setReg<T>(EDX, high);
    }
    multiplyFlags<T>(a, v, isSigned, isSigned ? high != T(Signed(low) >> (bits - 1)) : high != 0);
}

template <typename T> T Cpu386::multiplyInto(T a, T b)
{
    using Signed = std::make_signed_t<T>;
    const int64_t r = int64_t(Signed(a)) * Signed(b);
    multiplyFlags<T>(a, b, true, r != Signed(r));
    return T(r);
}

// Those of an IDIV; `negative` is about the dividend.
template <typename T> void Cpu386::divideFlags(T remainder, T divisor, bool negative)
{
    gen_.operandA = remainder;
    gen_.operandB = divisor;
    gen_.operandC = negative ? ~0u : 0;
    const bool same = negative == (std::make_signed_t<T>(divisor) < 0);
    const T last = remainder || !negative ? remainder : T(same ? divisor : T(-divisor));
    alu<T>(same ? 5 : 0, last, divisor);
}

template <typename T> void Cpu386::divide(T divisor, bool isSigned)
{
    constexpr int bits = kBits<T>;
    using Signed = std::make_signed_t<T>;
    uint64_t n;
    if constexpr (sizeof(T) == 1)
        n = reg<uint16_t>(EAX);
    else
        n = uint64_t(reg<T>(EDX)) << bits | reg<T>(EAX);
    clocks_ += (bits == 8 ? 14 : bits == 16 ? 22 : 38) + (isSigned ? 5 : 0);
    if (!divisor && isSigned)
        fault(0);
    // The flags are those of the last subtraction the divider tries.
    T quotient, remainder;
    if (isSigned) {
        const int shift = 64 - 2 * bits;
        const int64_t value = int64_t(n << shift) >> shift, by = Signed(divisor);
        // Sizes, unsigned because the most negative number has no positive one.
        const uint64_t limit = uint64_t(1) << (bits - 1);
        const uint64_t size = value < 0 ? 0 - uint64_t(value) : uint64_t(value);
        const uint64_t bySize = by < 0 ? 0 - uint64_t(by) : uint64_t(by);
        const bool negative = (value < 0) != (by < 0);
        uint64_t q = size / bySize, left = size % bySize;
        if (q >= limit + (negative ? 1 : 0)) {
            // A flaw in the microcode lets one range of overflows through. The captures
            // only show it with bytes.
            const uint64_t flawed = limit * limit + limit * bySize;
            if (bits != 8 || !negative || size < flawed + (value < 0 ? 1 : 0) || size - flawed >= bySize)
                fault(0);
            q = limit;
            left = size - flawed;
        }
        quotient = T(negative ? 0 - q : q);
        remainder = T(value < 0 ? 0 - left : left);
        divideFlags<T>(remainder, divisor, value < 0);
    } else {
        if (T(n >> bits) >= divisor) {
            uint64_t partial = n >> bits;
            for (int i = bits - 1; i > 0; --i) {
                if (partial >= divisor)
                    partial -= divisor;
                partial = (partial << 1 | (n >> i & 1)) & ((uint64_t(2) << bits) - 1);
            }
            alu<T>(5, T(partial), divisor);
            savedFlags_ = s.eflags;  // the exception does not take these back
            fault(0);
        }
        quotient = T(n / divisor);
        remainder = T(n % divisor);
        alu<T>(5, quotient & 1 ? T(remainder + divisor) : remainder, divisor);
    }
    if constexpr (sizeof(T) == 1) {
        setReg<uint16_t>(EAX, uint16_t(remainder << 8 | quotient));
    } else {
        setReg<T>(EAX, quotient);
        setReg<T>(EDX, remainder);
    }
}

bool Cpu386::condition(int cc) const
{
    bool r = false;
    switch (cc >> 1) {
    case 0: r = flag(OF); break;
    case 1: r = flag(CF); break;
    case 2: r = flag(ZF); break;
    case 3: r = flag(CF | ZF); break;
    case 4: r = flag(SF); break;
    case 5: r = flag(PF); break;
    case 6: r = flag(SF) != flag(OF); break;
    case 7: r = flag(ZF) || flag(SF) != flag(OF); break;
    }
    return r != bool(cc & 1);
}

void Cpu386::popFlags(uint32_t v, bool wide, bool fromIret)
{
    uint32_t writable = 0x7FD5;
    if (protectedMode()) {
        if (s.cpl)
            writable &= ~uint32_t(IOPL);
        if (s.cpl > iopl())
            writable &= ~uint32_t(IF);
    }
    if (wide && fromIret)
        writable |= RF;
    if (wide)
        writable |= highFlags();
    s.eflags = (s.eflags & ~writable) | (v & writable) | AlwaysSet;
}

// ---------------------------------------------------------------------------
// Descriptors
// ---------------------------------------------------------------------------

// False if the selector is outside its table.
bool Cpu386::findDescriptor(uint16_t selector, Descriptor &d)
{
    const bool local = selector & 4;
    if (local && !(s.ldt.access & 0x80))
        return false;
    const uint32_t base = local ? s.ldt.base : s.gdt.base;
    const uint32_t limit = local ? s.ldt.limit : s.gdt.limit;
    const uint32_t index = selector & 0xFFF8;
    if (index + 7 > limit)
        return false;
    d.address = base + index;
    d.low = readSystem<uint32_t>(d.address);
    d.high = readSystem<uint32_t>(d.address + 4);
    return true;
}

Cpu386::Descriptor Cpu386::descriptor(uint16_t selector, uint8_t vector, uint16_t ext)
{
    Descriptor d;
    if (!findDescriptor(selector, d))
        faultCode(vector, uint16_t((selector & 0xFFFC) | ext));
    return d;
}

void Cpu386::markAccessed(Descriptor &d)
{
    if (d.high & 0x100)
        return;
    d.high |= 0x100;
    writeSystem<uint8_t>(d.address + 5, d.access());
}

Cpu386::Segment Cpu386::makeSegment(uint16_t selector, const Descriptor &d)
{
    return {selector, d.access(), d.big(), d.base(), d.limit()};
}

// MOV and POP to a segment register, LDS and the like.
void Cpu386::loadSegment(int reg, uint16_t selector)
{
    if (!usesDescriptors()) {
        loadRealSegment(reg, selector);
        return;
    }
    clocks_ += 16;
    if (reg == SS) {
        loadStack(selector, s.cpl, 13);
        return;
    }
    if (!(selector & 0xFFFC)) {
        s.seg[reg] = {selector, 0, false, 0, 0};
        return;
    }
    const uint16_t code = selector & 0xFFFC;
    Descriptor d = descriptor(selector, 13);
    if (d.isSystem() || !d.isReadable())
        gp(code);
    if (!(d.isCode() && d.isConforming()) && d.dpl() < std::max<int>(s.cpl, selector & 3))
        gp(code);
    if (!d.present())
        faultCode(11, code);
    markAccessed(d);
    s.seg[reg] = makeSegment(selector, d);
}

void Cpu386::loadStack(uint16_t selector, int cpl, uint8_t vector, uint16_t ext)
{
    const uint16_t code = uint16_t((selector & 0xFFFC) | ext);
    if (!(selector & 0xFFFC))
        faultCode(vector, ext);
    Descriptor d = descriptor(selector, vector, ext);
    if ((selector & 3) != cpl || d.isSystem() || d.dpl() != cpl || !d.isWritableData())
        faultCode(vector, code);
    if (!d.present())
        faultCode(12, code);
    markAccessed(d);
    s.seg[SS] = makeSegment(selector, d);
}

void Cpu386::loadCode(uint16_t selector, Descriptor &d, int cpl, uint32_t off)
{
    if (off > d.limit())
        gp();
    markAccessed(d);
    s.seg[CS] = makeSegment(uint16_t((selector & 0xFFFC) | cpl), d);
    setLevel(cpl);
    s.eip = off;
}

// Sets up the segments of a virtual 8086 task, ES to GS.
void Cpu386::enterVirtual86(const uint16_t (&selectors)[6])
{
    s.eflags |= VM;
    setLevel(3);
    for (int i = 0; i < 6; ++i)
        loadRealSegment(i, selectors[i]);
}

// After a return to an outer level, data segments it may not see become null.
void Cpu386::dropInaccessible()
{
    for (int reg : {int(ES), int(DS), int(FS), int(GS)}) {
        Segment &g = s.seg[reg];
        const bool conforming = (g.access & 0x1C) == 0x1C;
        if (!conforming && ((g.access >> 5) & 3) < s.cpl)
            g = {0, 0, false, 0, 0};
    }
}

void Cpu386::loadLdt(uint16_t selector)
{
    if (!(selector & 0xFFFC)) {
        s.ldt = {selector, 0, false, 0, 0};
        return;
    }
    const uint16_t code = selector & 0xFFFC;
    if (selector & 4)
        gp(code);
    const Descriptor d = descriptor(selector, 13);
    if (!d.isSystem() || d.systemType() != 2)
        gp(code);
    if (!d.present())
        faultCode(11, code);
    s.ldt = makeSegment(selector, d);
}

void Cpu386::loadTaskRegister(uint16_t selector)
{
    const uint16_t code = selector & 0xFFFC;
    if (!code || (selector & 4))
        gp(code);
    Descriptor d = descriptor(selector, 13);
    if (!d.isSystem() || (d.systemType() & 7) != 1)
        gp(code);
    if (!d.present())
        faultCode(11, code);
    d.high |= 0x200;  // busy
    writeSystem<uint8_t>(d.address + 5, d.access());
    s.task = makeSegment(selector, d);
}

// ---------------------------------------------------------------------------
// Control transfer
// ---------------------------------------------------------------------------

template <typename W> void Cpu386::jump(uint32_t ip)
{
    ip = W(ip);
    taken_ = true;
    clocks_ += 2 * waitStates_;  // refilling the empty queue at the target
    if (ip > s.seg[CS].limit)
        gp();
    s.eip = ip;
}

void Cpu386::farJump(uint16_t selector, uint32_t off)
{
    if (!usesDescriptors()) {
        if (off > s.seg[CS].limit)
            gp();
        loadRealSegment(CS, selector);
        s.eip = off;
        return;
    }
    clocks_ += 15;
    const uint16_t code = selector & 0xFFFC;
    if (!code)
        gp();
    Descriptor d = descriptor(selector, 13);
    const int rpl = selector & 3;
    if (!d.isSystem()) {
        if (!d.isCode() || (d.isConforming() ? d.dpl() > s.cpl : rpl > s.cpl || d.dpl() != s.cpl))
            gp(code);
        if (!d.present())
            faultCode(11, code);
        loadCode(selector, d, s.cpl, off);
        return;
    }
    const int type = d.systemType();
    const bool task = type == 1 || type == 9, gate = type == 4 || type == 12;
    if ((!task && !gate && type != 5) || d.dpl() < std::max<int>(s.cpl, rpl))
        gp(code);
    if (!d.present())
        faultCode(11, code);
    if (task) {
        switchTask(selector, SwitchKind::Jump);
    } else if (type == 5) {
        switchTask(d.selector(), SwitchKind::Jump);
    } else {
        const uint16_t target = d.selector(), targetCode = target & 0xFFFC;
        if (!targetCode)
            gp();
        Descriptor c = descriptor(target, 13);
        if (c.isSystem() || !c.isCode() || (c.isConforming() ? c.dpl() > s.cpl : c.dpl() != s.cpl))
            gp(targetCode);
        if (!c.present())
            faultCode(11, targetCode);
        loadCode(target, c, s.cpl, d.offset());
    }
}

template <typename W> void Cpu386::farCall(uint16_t selector, uint32_t off)
{
    if (!usesDescriptors()) {
        pushSelector(s.seg[CS].selector, sizeof(W) == 4);
        push<W>(W(s.eip));
        farJump(selector, off);
        return;
    }
    clocks_ += 17;
    const uint16_t code = selector & 0xFFFC;
    if (!code)
        gp();
    Descriptor d = descriptor(selector, 13);
    const int rpl = selector & 3;
    if (!d.isSystem()) {
        if (!d.isCode() || (d.isConforming() ? d.dpl() > s.cpl : rpl > s.cpl || d.dpl() != s.cpl))
            gp(code);
        if (!d.present())
            faultCode(11, code);
        push<W>(s.seg[CS].selector);
        push<W>(W(s.eip));
        loadCode(selector, d, s.cpl, off);
        return;
    }
    const int type = d.systemType();
    const bool task = type == 1 || type == 9, gate = type == 4 || type == 12;
    if ((!task && !gate && type != 5) || d.dpl() < std::max<int>(s.cpl, rpl))
        gp(code);
    if (!d.present())
        faultCode(11, code);
    if (task)
        switchTask(selector, SwitchKind::Call);
    else if (type == 5)
        switchTask(d.selector(), SwitchKind::Call);
    else if (type == 12)
        callGate<uint32_t>(d);
    else
        callGate<uint16_t>(d);
}

// The stack for a more privileged level comes from the task state segment.
void Cpu386::privilegedStack(int level, uint16_t &ss, uint32_t &esp, uint16_t ext)
{
    const bool wide = s.task.access & 8;
    const uint32_t at = wide ? 4 + uint32_t(level) * 8 : 2 + uint32_t(level) * 4;
    if (!(s.task.access & 0x80) || at + (wide ? 5 : 3) > s.task.limit)
        faultCode(10, uint16_t((s.task.selector & 0xFFFC) | ext));
    if (wide) {
        esp = readSystem<uint32_t>(s.task.base + at);
        ss = readSystem<uint16_t>(s.task.base + at + 4);
    } else {
        esp = readSystem<uint16_t>(s.task.base + at);
        ss = readSystem<uint16_t>(s.task.base + at + 2);
    }
}

template <typename W> void Cpu386::callGate(const Descriptor &gate)
{
    clocks_ += 18;
    const uint16_t target = gate.selector(), code = target & 0xFFFC;
    if (!code)
        gp();
    Descriptor c = descriptor(target, 13);
    if (c.isSystem() || !c.isCode() || c.dpl() > s.cpl)
        gp(code);
    if (!c.present())
        faultCode(11, code);

    const uint16_t oldCs = s.seg[CS].selector;
    const uint32_t oldIp = s.eip;
    if (c.isConforming() || c.dpl() == s.cpl) {
        push<W>(oldCs);
        push<W>(W(oldIp));
        loadCode(target, c, s.cpl, gate.offset());
        return;
    }
    clocks_ += 34 + 4 * gate.parameters();
    W parameters[32];
    const uint16_t oldSs = s.seg[SS].selector;
    const uint32_t oldSp = s.regs[ESP];
    for (int i = 0; i < gate.parameters(); ++i)
        parameters[i] = peekStack<W>(uint32_t(i) * uint32_t(sizeof(W)));
    uint16_t ss = 0;
    uint32_t esp = 0;
    privilegedStack(c.dpl(), ss, esp, 0);
    checkpoint();
    loadStack(ss, c.dpl(), 10);
    setLevel(c.dpl());
    setSp(esp);
    push<W>(oldSs);
    push<W>(W(oldSp));
    for (int i = gate.parameters() - 1; i >= 0; --i)
        push<W>(parameters[i]);
    push<W>(oldCs);
    push<W>(W(oldIp));
    loadCode(target, c, c.dpl(), gate.offset());
}

// Checks the code segment that a far return or IRET goes to.
Cpu386::Descriptor Cpu386::returnTarget(uint16_t selector)
{
    const uint16_t code = selector & 0xFFFC;
    const int rpl = selector & 3;
    if (!code)
        gp();
    Descriptor d = descriptor(selector, 13);
    if (rpl < s.cpl || d.isSystem() || !d.isCode() || (d.isConforming() ? d.dpl() > rpl : d.dpl() != rpl))
        gp(code);
    if (!d.present())
        faultCode(11, code);
    return d;
}

template <typename W> void Cpu386::farReturn(uint32_t release)
{
    constexpr uint32_t size = sizeof(W);
    const uint32_t off = peekStack<W>(0);
    const uint16_t selector = uint16_t(peekStack<W>(size));
    if (!usesDescriptors()) {
        farJump(selector, off);
        setSp(s.regs[ESP] + 2 * size + release);
        return;
    }
    clocks_ += 14;
    Descriptor d = returnTarget(selector);
    const int rpl = selector & 3;
    if (rpl == s.cpl) {
        loadCode(selector, d, rpl, off);
        setSp(s.regs[ESP] + 2 * size + release);
        return;
    }
    clocks_ += 36;
    const uint32_t newSp = peekStack<W>(2 * size + release);
    const uint16_t newSs = uint16_t(peekStack<W>(3 * size + release));
    checkpoint();
    loadStack(newSs, rpl, 13);
    setSp(newSp + release);
    loadCode(selector, d, rpl, off);
    dropInaccessible();
}

template <typename W> void Cpu386::interruptReturn()
{
    constexpr uint32_t size = sizeof(W);
    needVirtualIopl();
    if (usesDescriptors() && flag(NT)) {
        switchTask(readSystem<uint16_t>(s.task.base), SwitchKind::Iret);
        return;
    }
    const uint32_t off = peekStack<W>(0);
    const uint16_t selector = uint16_t(peekStack<W>(size));
    const uint32_t flags = peekStack<W>(2 * size);
    if (!usesDescriptors()) {
        farJump(selector, off);
        setSp(s.regs[ESP] + 3 * size);
        popFlags(flags, size == 4, true);
        return;
    }
    clocks_ += 16;
    checkpoint();
    if (size == 4 && (flags & VM) && s.cpl == 0) {
        const uint32_t newSp = peekStack<W>(12);
        const uint16_t selectors[6] = {uint16_t(peekStack<W>(20)), selector, uint16_t(peekStack<W>(16)),
                                       uint16_t(peekStack<W>(24)), uint16_t(peekStack<W>(28)),
                                       uint16_t(peekStack<W>(32))};
        s.eflags = (flags & (0x37FD5 | highFlags())) | AlwaysSet;
        enterVirtual86(selectors);
        s.regs[ESP] = newSp;
        s.eip = off & 0xFFFF;
        return;
    }
    Descriptor d = returnTarget(selector);
    const int rpl = selector & 3;
    if (rpl == s.cpl) {
        setSp(s.regs[ESP] + 3 * size);
        popFlags(flags, size == 4, true);
        loadCode(selector, d, rpl, off);
        return;
    }
    clocks_ += 40;
    const uint32_t newSp = peekStack<W>(3 * size);
    const uint16_t newSs = uint16_t(peekStack<W>(4 * size));
    popFlags(flags, size == 4, true);  // judged by the level being left
    loadStack(newSs, rpl, 13);
    setSp(newSp);
    loadCode(selector, d, rpl, off);
    dropInaccessible();
}

// ---------------------------------------------------------------------------
// Task switching
// ---------------------------------------------------------------------------

void Cpu386::saveTask(uint32_t flags)
{
    const uint32_t base = s.task.base;
    if (s.task.access & 8) {
        writeSystem<uint32_t>(base + 0x20, s.eip);
        writeSystem<uint32_t>(base + 0x24, flags);
        for (uint32_t i = 0; i < 8; ++i)
            writeSystem<uint32_t>(base + 0x28 + i * 4, s.regs[i]);
        for (uint32_t i = 0; i < 6; ++i)
            writeSystem<uint16_t>(base + 0x48 + i * 4, s.seg[i].selector);
        return;
    }
    writeSystem<uint16_t>(base + 14, uint16_t(s.eip));
    writeSystem<uint16_t>(base + 16, uint16_t(flags));
    for (uint32_t i = 0; i < 8; ++i)
        writeSystem<uint16_t>(base + 18 + i * 2, uint16_t(s.regs[i]));
    for (uint32_t i = 0; i < 4; ++i)
        writeSystem<uint16_t>(base + 34 + i * 2, s.seg[i].selector);
}

void Cpu386::switchTask(uint16_t selector, SwitchKind kind, uint16_t ext)
{
    clocks_ += 270;
    const uint16_t code = uint16_t((selector & 0xFFFC) | ext);
    const bool back = kind == SwitchKind::Iret;
    const uint8_t bad = back ? 10 : 13;
    if (!(selector & 0xFFFC) || (selector & 4))
        faultCode(bad, code);
    Descriptor d = descriptor(selector, bad, ext);
    if (!d.isSystem() || (d.systemType() & 7) != (back ? 3 : 1))
        faultCode(bad, code);
    if (!d.present())
        faultCode(11, code);
    const bool wide = d.systemType() & 8;
    const uint32_t base = d.base(), size = wide ? 0x68 : 44;
    if (d.limit() < size - 1)
        faultCode(10, code);

    checkpoint();
    // Page faults have to come before anything has changed.
    for (uint32_t at : {uint32_t(0), size - 1}) {
        translate(s.task.base + at, true, false);
        translate(base + at, true, false);
    }
    saveTask(back ? s.eflags & ~uint32_t(NT) : s.eflags);
    const uint16_t oldSelector = s.task.selector;
    if (kind != SwitchKind::Call) {
        const uint32_t at = s.gdt.base + (oldSelector & 0xFFF8) + 5;
        writeSystem<uint8_t>(at, uint8_t(readSystem<uint8_t>(at) & ~2));
    }

    // Load the incoming one.
    uint32_t regs[8], eip, flags, cr3 = s.cr3;
    uint16_t selectors[6] = {}, ldt;
    bool trap = false;
    if (wide) {
        cr3 = readSystem<uint32_t>(base + 0x1C);
        eip = readSystem<uint32_t>(base + 0x20);
        flags = readSystem<uint32_t>(base + 0x24);
        for (uint32_t i = 0; i < 8; ++i)
            regs[i] = readSystem<uint32_t>(base + 0x28 + i * 4);
        for (uint32_t i = 0; i < 6; ++i)
            selectors[i] = readSystem<uint16_t>(base + 0x48 + i * 4);
        ldt = readSystem<uint16_t>(base + 0x60);
        trap = readSystem<uint8_t>(base + 0x64) & 1;
    } else {
        eip = readSystem<uint16_t>(base + 14);
        flags = readSystem<uint16_t>(base + 16);
        for (uint32_t i = 0; i < 8; ++i)
            regs[i] = 0xFFFF0000 | readSystem<uint16_t>(base + 18 + i * 2);
        for (uint32_t i = 0; i < 4; ++i)
            selectors[i] = readSystem<uint16_t>(base + 34 + i * 2);
        ldt = readSystem<uint16_t>(base + 42);
    }
    if (kind == SwitchKind::Call)
        writeSystem<uint16_t>(base, oldSelector);
    if (!back) {
        d.high |= 0x200;
        writeSystem<uint8_t>(d.address + 5, d.access());
    }
    s.task = makeSegment(selector, d);
    s.cr0 |= TS;
    if (wide && (s.cr0 & PG)) {
        s.cr3 = cr3;
        flushTlb();
    }
    s.eip = eip;
    s.eflags = (flags & (0x37FD5 | highFlags())) | AlwaysSet;
    if (kind == SwitchKind::Call)
        s.eflags |= NT;
    std::copy_n(regs, 8, s.regs);
    s.ldt = {ldt, 0, false, 0, 0};
    const bool v86 = s.eflags & VM;
    if (v86) {
        enterVirtual86(selectors);
    } else {
        for (int i = 0; i < 6; ++i)
            s.seg[i] = {selectors[i], 0, false, 0, 0};
        setLevel(selectors[CS] & 3);
    }

    // From here on faults belong to the new task.
    checkpoint();
    startIp_ = s.eip;
    auto invalid = [&](uint16_t sel) { faultCode(10, uint16_t((sel & 0xFFFC) | ext)); };

    if (ldt & 0xFFFC) {
        Descriptor l;
        if ((ldt & 4) || !findDescriptor(ldt, l) || !l.isSystem() || l.systemType() != 2 || !l.present())
            invalid(ldt);
        s.ldt = makeSegment(ldt, l);
        saved_.ldt = s.ldt;
    }
    if (!v86) {
        const int cpl = s.cpl;
        Descriptor c;
        if (!(selectors[CS] & 0xFFFC) || !findDescriptor(selectors[CS], c) || c.isSystem() || !c.isCode()
            || (c.isConforming() ? c.dpl() > cpl : c.dpl() != cpl))
            invalid(selectors[CS]);
        if (!c.present())
            faultCode(11, uint16_t((selectors[CS] & 0xFFFC) | ext));
        markAccessed(c);
        s.seg[CS] = makeSegment(selectors[CS], c);
        loadStack(selectors[SS], cpl, 10, ext);
        for (int reg : {int(DS), int(ES), int(FS), int(GS)}) {
            const uint16_t sel = selectors[reg];
            if (!(sel & 0xFFFC))
                continue;
            Descriptor g;
            if (!findDescriptor(sel, g) || g.isSystem() || !g.isReadable()
                || (!(g.isCode() && g.isConforming()) && g.dpl() < std::max(cpl, sel & 3)))
                invalid(sel);
            if (!g.present())
                faultCode(11, uint16_t((sel & 0xFFFC) | ext));
            markAccessed(g);
            s.seg[reg] = makeSegment(sel, g);
        }
    }
    checkpoint();
    codePage_ = 1;
    if (s.eip > s.seg[CS].limit)
        gp();
    if (trap) {
        s.dr[6] |= 0x8000;
        fault(1);
    }
}

// ---------------------------------------------------------------------------
// Interrupts and faults
// ---------------------------------------------------------------------------

void Cpu386::interrupt(uint8_t vector, Source source, bool hasCode, uint16_t errorCode)
{
    clocks_ += 33;
    if (!protectedMode()) {
        const uint32_t at = uint32_t(vector) * 4;
        if (at + 3 > s.idt.limit)
            fault(8);
        const uint32_t target = readSystem<uint32_t>(s.idt.base + at);
        push<uint16_t>(uint16_t(s.eflags));
        push<uint16_t>(s.seg[CS].selector);
        push<uint16_t>(uint16_t(s.eip));
        s.eflags &= ~uint32_t(IF | TF);
        loadRealSegment(CS, uint16_t(target >> 16));
        s.eip = target & 0xFFFF;
        return;
    }

    clocks_ += 26;
    if (source == Source::Software)
        needVirtualIopl();
    const bool program = source == Source::Software || source == Source::Breakpoint;
    const uint16_t ext = program ? 0 : 1;
    const uint32_t at = uint32_t(vector) * 8;
    const uint16_t gateCode = uint16_t(at | 2 | ext);
    if (at + 7 > s.idt.limit)
        gp(gateCode);
    Descriptor gate;
    gate.low = readSystem<uint32_t>(s.idt.base + at);
    gate.high = readSystem<uint32_t>(s.idt.base + at + 4);
    const int type = gate.access() & 0x1F;
    if ((type != 5 && type != 6 && type != 7 && type != 14 && type != 15) || (program && gate.dpl() < s.cpl))
        gp(gateCode);
    if (!gate.present())
        faultCode(11, gateCode);

    if (type == 5) {
        switchTask(gate.selector(), SwitchKind::Call, ext);
        if (hasCode) {
            if (s.task.access & 8)
                push<uint32_t>(errorCode);
            else
                push<uint16_t>(errorCode);
        }
        return;
    }
    checkpoint();
    if (type & 8)
        enterHandler<uint32_t>(gate, ext, hasCode, errorCode);
    else
        enterHandler<uint16_t>(gate, ext, hasCode, errorCode);
}

// Goes through an interrupt or trap gate.
template <typename W>
void Cpu386::enterHandler(const Descriptor &gate, uint16_t ext, bool hasCode, uint16_t errorCode)
{
    const uint16_t target = gate.selector(), code = uint16_t((target & 0xFFFC) | ext);
    if (!(target & 0xFFFC))
        gp(ext);
    Descriptor c = descriptor(target, 13, ext);
    if (c.isSystem() || !c.isCode() || c.dpl() > s.cpl)
        gp(code);
    if (!c.present())
        faultCode(11, code);

    const uint32_t oldFlags = s.eflags, oldIp = s.eip;
    const uint16_t oldCs = s.seg[CS].selector;
    const bool v86 = virtual86();
    int level = s.cpl;
    if (!c.isConforming() && c.dpl() < s.cpl) {
        if (v86 && c.dpl() != 0)
            gp(code);
        clocks_ += 40;
        level = c.dpl();
        uint16_t old[6];
        for (int i = 0; i < 6; ++i)
            old[i] = s.seg[i].selector;
        const uint32_t oldSp = s.regs[ESP];
        uint16_t ss = 0;
        uint32_t esp = 0;
        privilegedStack(level, ss, esp, ext);
        s.eflags &= ~uint32_t(VM);
        loadStack(ss, level, 10, ext);
        setLevel(level);
        setSp(esp);
        if (v86) {
            for (int reg : {int(GS), int(FS), int(DS), int(ES)}) {
                push<W>(old[reg]);
                s.seg[reg] = {0, 0, false, 0, 0};
            }
        }
        push<W>(old[SS]);
        push<W>(W(oldSp));
    } else if (v86) {
        gp(code);
    }
    push<W>(W(oldFlags));
    push<W>(oldCs);
    push<W>(W(oldIp));
    if (hasCode)
        push<W>(errorCode);
    s.eflags &= ~uint32_t(TF | NT | RF | VM);
    if (!(gate.high & 0x100))  // an interrupt gate, not a trap gate
        s.eflags &= ~uint32_t(IF);
    loadCode(target, c, level, gate.offset());
}

void Cpu386::rollBack()
{
    if (savedAll_) {
        const bool remapped = s.cr3 != saved_.cr3;
        s = saved_;
        codePage_ = 1;
        if (remapped)
            flushTlb();
        savedAll_ = false;
    } else {
        std::copy_n(savedRegs_, 8, s.regs);
        s.eflags = savedFlags_;
    }
}

// Reports a fault, escalating to a double fault and then to shutdown.
void Cpu386::deliver(Fault f)
{
    gen_.leave = true;
    auto contributory = [](uint8_t v) { return v == 0 || (v >= 10 && v <= 13); };
    for (;;) {
        std::copy_n(s.regs, 8, savedRegs_);
        savedFlags_ = s.eflags;
        savedAll_ = false;
        // Lets the instruction get past a breakpoint when it is started again.
        if (protectedMode() && f.vector != 1 && f.vector != 8)
            s.eflags |= RF;
        try {
            interrupt(f.vector, Source::Fault, f.hasCode, f.code);
            return;
        } catch (const Fault &next) {
            rollBack();
            if (f.vector == 8) {
                shutdown_ = true;
                return;
            }
            const bool twice = (contributory(f.vector) && contributory(next.vector))
                               || (f.vector == 14 && (next.vector == 14 || contributory(next.vector)));
            if (next.vector == 8 || twice)
                f = {8, protectedMode(), 0};
            else
                f = next;
        }
    }
}

// ---------------------------------------------------------------------------
// Execution
// ---------------------------------------------------------------------------

int Cpu386::duration(int clocks, int busCycles, int length) const
{
    if (is486_)
        return std::max(clocks, 1);
    const int waits = busCycles * waitStates_;
    // The bus also has to bring in the code, four bytes at a time.
    const int bus = (busCycles + (length + 3) / 4) * (2 + waitStates_);
    return std::max({clocks + waits, bus, 1});
}

int Cpu386::clocks486(unsigned op, int reg, bool memory, bool taken)
{
    if (op < 0x40 && (op & 7) < 6) {  // arithmetic
        if (!memory || (op & 7) > 3)
            return 1;
        return (op & 7) > 1 || op >> 3 == 7 ? 2 : 3;
    }
    if (op >= 0x40 && op < 0x60)  // INC, DEC, PUSH, POP
        return 1;
    if ((op >= 0x70 && op < 0x80) || (op >= 0x180 && op < 0x190))
        return taken ? 3 : 1;
    if (op >= 0x91 && op < 0x98)
        return 3;
    if (op >= 0xB0 && op < 0xC0)
        return 1;
    if (op >= 0x190 && op < 0x1A0)  // SETcc
        return memory ? 4 : 3;
    if (op >= 0x1C8 && op < 0x1D0)  // BSWAP
        return 1;
    switch (op) {
    case 0x06: case 0x0E: case 0x16: case 0x1E: case 0x1A0: case 0x1A8: return 3;
    case 0x27: case 0x2F: return 2;
    case 0x37: case 0x3F: return 3;
    case 0x60: return 11;
    case 0x61: return 9;
    case 0x62: return 7;
    case 0x63: return 9;
    case 0x68: case 0x6A: return 1;
    case 0x80: case 0x81: case 0x82: case 0x83: return !memory ? 1 : reg == 7 ? 2 : 3;
    case 0x84: case 0x85: return memory ? 2 : 1;
    case 0x86: case 0x87: return memory ? 5 : 3;
    case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8D: case 0x90: return 1;
    case 0x8C: return 3;
    case 0x8F: return memory ? 6 : 4;
    case 0x98: case 0x99: return 3;
    case 0x9C: return 4;
    case 0x9D: return 9;
    case 0x9E: return 2;
    case 0x9F: return 3;
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA8: case 0xA9: return 1;
    case 0xC0: case 0xC1: return (reg == 2 || reg == 3 ? 9 : 2) + (!memory ? 0 : reg == 2 || reg == 3 ? 1 : 2);
    case 0xD0: case 0xD1: return memory ? 4 : 3;
    case 0xD2: case 0xD3: return (reg == 2 || reg == 3 ? 9 : 3) + memory;
    case 0xC2: case 0xC3: case 0xC9: return 5;
    case 0xC6: case 0xC7: return 1;
    case 0xD4: return 15;
    case 0xD5: return 14;
    case 0xD7: return 4;
    case 0xE0: case 0xE1: return taken ? 9 : 6;
    case 0xE2: return taken ? 7 : 6;
    case 0xE3: return taken ? 8 : 5;
    case 0xE4: case 0xE5: case 0xEC: case 0xED: return 14;
    case 0xE6: case 0xE7: case 0xEE: case 0xEF: return 16;
    case 0xE8: case 0xE9: case 0xEB: return 3;
    case 0xF4: return 4;
    case 0xF5: case 0xF8: case 0xF9: case 0xFC: case 0xFD: return 2;
    case 0xFA: case 0xFB: return 5;
    case 0xF6: case 0xF7: {
        static constexpr uint8_t divisions[2][2] = {{16, 19}, {40, 43}};
        if (reg < 2) return memory ? 2 : 1;
        if (reg < 4) return memory ? 3 : 1;
        if (reg < 6) return kCounted;
        return divisions[op & 1][reg & 1] + (memory && reg == 7);
    }
    case 0xFE: return memory ? 3 : 1;
    case 0xFF: return reg < 2 ? (memory ? 3 : 1) : reg == 2 || reg == 4 ? 5 : reg == 6 ? 4 : kEstimated;
    case 0x69: case 0x6B: case 0x1AF:  // depend on the operands
    case 0x6C: case 0x6D: case 0x6E: case 0x6F: case 0xA4: case 0xA5: case 0xA6: case 0xA7:  // strings
    case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
    case 0x9B: case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        return kCounted;
    case 0x101: return reg == 7 ? 12 : kEstimated;
    case 0x106: return 7;
    case 0x108: return 4;
    case 0x109: return 5;
    case 0x1A2: return 14;
    case 0x1A3: return memory ? 8 : 3;
    case 0x1AB: case 0x1B3: case 0x1BB: return memory ? 13 : 6;
    case 0x1BA: return reg == 4 ? 3 : memory ? 8 : 6;
    case 0x1A4: case 0x1AC: return memory ? 3 : 2;
    case 0x1A5: case 0x1AD: return memory ? 4 : 3;
    case 0x1B0: case 0x1B1: return memory ? 8 : 6;
    case 0x1B6: case 0x1B7: case 0x1BE: case 0x1BF: return 3;
    case 0x1C0: case 0x1C1: return memory ? 4 : 3;
    default: return kEstimated;
    }
}

// The last word on how long an instruction has taken, if this is an 80486.
void Cpu386::settle486()
{
    const int clocks = clocks486(opcode_, reg_, mod_ != 3, taken_);
    if (clocks >= 0)
        clocks_ = clocks + extraClocks_;
    else if (clocks == kEstimated)
        estimate486();
}

const Cpu386::StringClocks &Cpu386::stringClocks(uint8_t op) const
{
    // INS, OUTS, MOVS, CMPS, STOS, LODS, SCAS
    static constexpr StringClocks of386[] = {{15, 6, 5}, {14, 5, 5}, {7, 4, 5}, {10, 9, 5}, {4, 5, 5}, {5, 5, 5}, {7, 8, 5}};
    static constexpr StringClocks of486[] = {{17, 8, 16}, {17, 5, 17}, {7, 3, 12}, {8, 7, 7}, {5, 4, 7}, {5, 4, 7}, {6, 5, 7}};
    const int i = op < 0x70 ? op >> 1 & 1 : op < 0xA8 ? 2 + (op >> 1 & 1) : 3 + (op >> 1 & 3);
    return (is486_ ? of486 : of386)[i];
}

void Cpu386::beginInstruction()
{
    clocks_ = extraClocks_ = busCycles_ = length_ = 0;
    taken_ = false;
    std::copy_n(s.regs, 8, savedRegs_);
    savedFlags_ = s.eflags;
    savedAll_ = false;
    startIp_ = s.eip;
}

int Cpu386::step()
{
    if (shutdown_)
        return 16;
    beginInstruction();
    if (!std::exchange(inhibitInterrupts_, false) && flag(IF) && bus_.interruptPending()) {
        halted_ = false;
        inRep_ = false;  // EIP already points at the whole string instruction
        const uint8_t vector = bus_.interruptAcknowledge();
        try {
            interrupt(vector, Source::External);
        } catch (const Fault &f) {
            rollBack();
            s.eip = startIp_;
            deliver(f);
        }
        estimate486();
        return finishTiming();
    }
    if (halted_)
        return 16;
    return runInstruction();
}

int Cpu386::runInstruction()
{
    const bool trap = flag(TF);
    const bool continuing = std::exchange(inRep_, false);
    segOverride_ = -1;
    rep_ = RepNone;
    lock_ = false;
    operand32_ = address32_ = s.seg[CS].big;

    try {
        uint8_t op;
        for (;;) {
            op = fetch8();
            bool prefix = true;
            switch (op) {
            case 0x26: segOverride_ = ES; break;
            case 0x2E: segOverride_ = CS; break;
            case 0x36: segOverride_ = SS; break;
            case 0x3E: segOverride_ = DS; break;
            case 0x64: segOverride_ = FS; break;
            case 0x65: segOverride_ = GS; break;
            case 0x66: operand32_ = !s.seg[CS].big; break;
            case 0x67: address32_ = !s.seg[CS].big; break;
            case 0xF0: lock_ = true; break;
            case 0xF2: rep_ = RepNz; break;
            case 0xF3: rep_ = RepZ; break;
            default: prefix = false; break;
            }
            if (!prefix)
                break;
            ++extraClocks_;
        }
        opcode_ = op;
        if (lock_)
            checkLock(op);
        if (continuing)
            length_ = 0;  // already decoded; only the iteration costs time
        if (operand32_)
            execute<uint32_t>(op);
        else
            execute<uint16_t>(op);
        if (is486_)
            settle486();
        if (inRep_)
            repEnd_ = std::exchange(s.eip, startIp_);
        else if (op != 0xCF)
            s.eflags &= ~uint32_t(RF);
        if (std::exchange(waiting_, false)) {
            // Starts over every few clocks, and interrupts are served in between.
            s.eip = startIp_;
            return finishTiming();
        }
    } catch (const Fault &f) {
        inRep_ = false;
        rollBack();
        s.eip = startIp_;
        deliver(f);
        estimate486();
        return finishTiming();
    }

    if (trap && !inhibitInterrupts_) {
        inRep_ = false;
        halted_ = false;
        s.dr[6] |= 0x4000;
        deliver({1, false, 0});
    }
    return finishTiming();
}

// Goes on with a repeated string instruction, just like step() would but without
// decoding it again, which has to be done if it overwrites itself. Returns the clocks used.
int Cpu386::repeatString(int budget)
{
    int used = 0;
    try {
        while (inRep_ && used < budget && !gen_.leave && !gen_.yield) {
            if (const int clocks = repeatBlock(budget - used)) {
                used += clocks;
                continue;
            }
            beginInstruction();
            if (stringOp_ & 1) {
                if (operand32_)
                    stringOp<uint32_t, uint32_t>(stringOp_);
                else
                    stringOp<uint16_t, uint16_t>(stringOp_);
            } else {
                stringOp<uint8_t, uint32_t>(stringOp_);
            }
            used += finishTiming() + bus_.takeWaitClocks();
        }
        if (!inRep_) {
            s.eip = repEnd_;
            s.eflags &= ~uint32_t(RF);
        }
    } catch (const Fault &f) {
        inRep_ = false;
        rollBack();
        s.eip = startIp_;
        deliver(f);
        estimate486();
        used += finishTiming() + bus_.takeWaitClocks();
    }
    return used;
}

// As many iterations of REP MOVS or REP STOS as plain memory allows; 0 if none.
int Cpu386::repeatBlock(int budget)
{
    const bool moves = (stringOp_ & 0xFE) == 0xA4;
    if ((!moves && (stringOp_ & 0xFE) != 0xAA) || flag(DF))
        return 0;
    const uint32_t size = stringOp_ & 1 ? operand32_ ? 4 : 2 : 1;
    const int cost = duration(stringClocks(stringOp_).each, moves ? 2 : 1, 0);
    uint32_t count = std::min(index(ECX), uint32_t((budget + cost - 1) / cost));
    // Shortens the block to what one page holds and finds that page.
    auto page = [&](int seg, uint32_t off, bool write) -> uint8_t * {
        const Segment &g = s.seg[seg];
        const uint32_t a = g.base + off;
        const TlbEntry &e = tlb_[(a >> 12) % kTlbSize];
        const uint8_t need = write ? userLevel() ? UserWrite : SystemWrite : userLevel() ? UserRead : 0;
        uint8_t *const host = write ? e.hostWrite : e.host;
        if (a % size || (g.access & 0x9E) != 0x92 || off > g.limit || e.page != (a & kPageMask)
            || (e.rights & need) != need || !host || (write && e.code))
            return nullptr;
        // Neither the limit nor the largest index may be passed on the way.
        const uint32_t last = std::min(g.limit, addressMask()) - off;
        const uint32_t room = std::min(0x1000 - (a & 0xFFF), last < 0xFFF ? last + 1 : 0x1000);
        count = std::min(count, room / size);
        return host + (a & 0xFFF);
    };
    const uint32_t si = index(ESI), di = index(EDI);
    uint8_t *const to = page(ES, di, true);
    const uint8_t *const from = moves && to ? page(dataSeg(), si, false) : nullptr;
    if (!to || (moves && !from) || count < 2)
        return 0;
    const size_t bytes = size_t(count) * size;
    if (moves && (to + bytes <= from || from + bytes <= to)) {
        std::memcpy(to, from, bytes);
    } else {
        // An overlapping copy repeats what it has just written.
        for (size_t i = 0; i < bytes; i += size) {
            if (size == 4) store<uint32_t>(to + i, moves ? load<uint32_t>(from + i) : s.regs[EAX]);
            else if (size == 2) store<uint16_t>(to + i, moves ? load<uint16_t>(from + i) : reg<uint16_t>(EAX));
            else to[i] = moves ? from[i] : reg<uint8_t>(EAX);
        }
    }
    if (moves)
        setIndex(ESI, si + uint32_t(bytes));
    setIndex(EDI, di + uint32_t(bytes));
    const uint32_t left = index(ECX) - count;
    setIndex(ECX, left);
    inRep_ = left != 0;
    return int(count) * cost;
}

bool Cpu386::coprocessorBusy()
{
    if (fpu_ && handlesFpuErrors() && fpu_->interrupt())
        fault(16);
    const int busy = fpu_ ? fpu_->busyClocks() : 0;
    waiting_ = busy || (heldBusy_ && !handlesFpuErrors());
    if (waiting_)
        clocks_ += busy ? std::min(busy, 16) : 16;
    return waiting_;
}

// ESC: the processor moves the 80387's operands, so they are subject to protection.
void Cpu386::escape(uint8_t op)
{
    decodeModRm();
    if (s.cr0 & (EM | TS))
        fault(7);
    clocks_ += is486_ ? 1 : 3;
    const bool memory = mod_ != 3;
    if (!fpu_) {
        // Nothing asks for the operand.
        if (memory)
            linear(eaSeg_, eaOff_, 2, false);
        if (op == 0xDF && mod_ == 3 && reg_ == 4 && !is486_)
            setReg<uint16_t>(EAX, 0xFFFF);  // FNSTSW AX reads a floating bus
        return;
    }

    const unsigned opcode = unsigned(op & 7) << 8 | unsigned(mod_ << 6 | reg_ << 3 | rm_);
    if (Fpu::synchronizes(opcode) && coprocessorBusy())
        return;
    const Fpu::Operand operand = fpu_->operand(opcode, operand32_);
    std::array<uint8_t, Fpu::kMaxOperand> data{};
    uint32_t base = 0;
    if (memory && operand.size) {
        base = linear(eaSeg_, eaOff_, unsigned(operand.size), operand.write);
        // Page faults must come before the instruction has any effect.
        translate(base, operand.write, userLevel());
        translate(base + uint32_t(operand.size) - 1, operand.write, userLevel());
        // Numbers have to be aligned to at most eight bytes, saved states to their words.
        checkAlignment(base, operand.size > 10 ? operand32_ ? 4 : 2 : std::min(std::bit_floor(unsigned(operand.size)), 8u),
                       operand.write, userLevel());
    }
    for (int i = 0; !operand.write && i < operand.size; i += 2)
        store<uint16_t>(&data[size_t(i)], readLinear<uint16_t>(base + uint32_t(i), userLevel()));
    const Fpu::Pointers at{s.seg[CS].selector, startIp_, s.seg[eaSeg_].selector, eaOff_,
                           usesDescriptors(), operand32_};
    if (fpu_->execute(opcode, data.data(), at) && operand.write)
        for (int i = 0; i < operand.size; i += 2)
            writeLinear<uint16_t>(base + uint32_t(i), load<uint16_t>(&data[size_t(i)]), userLevel());
    if (opcode == 0x7E0)
        setReg<uint16_t>(EAX, fpu_->statusWord());  // FNSTSW AX
}

template <typename T> void Cpu386::aluOp(int kind, int form)
{
    const bool compare = kind == 7;
    if (form == 2) {  // accumulator, immediate
        clocks_ += 2;
        const T r = alu<T>(kind, reg<T>(EAX), fetch<T>());
        if (!compare) setReg<T>(EAX, r);
        return;
    }
    decodeModRm();
    const bool mem = mod_ != 3;
    clocks_ += !mem ? 2 : form == 1 ? 6 : compare ? 5 : 7;
    if (form == 0) {
        const T r = alu<T>(kind, getRm<T>(), reg<T>(reg_));
        if (!compare) setRm<T>(r);
    } else {
        const T r = alu<T>(kind, reg<T>(reg_), getRm<T>());
        if (!compare) setReg<T>(reg_, r);
    }
}

// Group 1, once the operand size and the immediate are known. The immediate comes
// after the address, so the caller has decoded both.
template <typename T> void Cpu386::aluImmediate(T b)
{
    clocks_ += mod_ == 3 ? 2 : reg_ == 7 ? 5 : 7;
    const T r = alu<T>(reg_, getRm<T>(), b);
    if (reg_ != 7) setRm<T>(r);
}

template <typename T> void Cpu386::shiftGroup(uint8_t op)
{
    decodeModRm();
    const unsigned count = op < 0xD0 ? fetch8() : op < 0xD2 ? 1 : reg<uint8_t>(ECX);
    clocks_ += (mod_ == 3 ? 3 : 7) + (reg_ == 2 || reg_ == 3 ? 6 : 0);
    const T v = getRm<T>();
    setRm<T>(shift<T>(reg_, v, count));
}

template <typename T> void Cpu386::group3()
{
    decodeModRm();
    const bool mem = mod_ != 3;
    switch (reg_) {
    case 0: case 1: {  // TEST (/1 is an undocumented alias)
        clocks_ += mem ? 5 : 2;
        const T b = fetch<T>();
        alu<T>(4, getRm<T>(), b);
        break;
    }
    case 2: clocks_ += mem ? 6 : 2; setRm<T>(T(~getRm<T>())); break;           // NOT
    case 3: clocks_ += mem ? 6 : 2; setRm<T>(alu<T>(5, T(0), getRm<T>())); break;  // NEG
    case 4: case 5:  // MUL, IMUL
        clocks_ += multiplyClocks(mem) - multiplyClocks(false);
        multiply<T>(getRm<T>(), reg_ == 5);
        break;
    case 6: case 7:  // DIV, IDIV
        clocks_ += mem ? 3 : 0;
        divide<T>(getRm<T>(), reg_ == 7);
        break;
    }
}

template <typename T> void Cpu386::incDec()
{
    clocks_ += mod_ == 3 ? 2 : 6;
    setRm<T>(increment<T>(getRm<T>(), reg_ == 1));
}

template <typename W> void Cpu386::group5()
{
    decodeModRm();
    const bool mem = mod_ != 3;
    switch (reg_) {
    case 0: case 1: incDec<W>(); break;
    case 2: {  // CALL near indirect
        clocks_ += mem ? 13 : 10;
        const W target = getRm<W>();
        push<W>(W(s.eip));
        jump<W>(target);
        break;
    }
    case 4:  // JMP near indirect
        clocks_ += mem ? 13 : 10;
        jump<W>(getRm<W>());
        break;
    case 3: case 5: {  // CALL, JMP far indirect
        needMemory();
        clocks_ += reg_ == 3 ? 22 : 17;
        const W off = read<W>(eaSeg_, eaOff_);
        const uint16_t selector = read<uint16_t>(eaSeg_, (eaOff_ + uint32_t(sizeof(W))) & addressMask());
        if (reg_ == 3) farCall<W>(selector, off);
        else farJump(selector, off);
        break;
    }
    case 6:  // PUSH
        clocks_ += mem ? 5 : 2;
        push<W>(getRm<W>());
        break;
    case 7: fault(6);
    }
}

// Runs one iteration; step() re-enters while inRep_ is set so that interrupts
// and devices are serviced between iterations.
template <typename T, typename W> void Cpu386::stringOp(uint8_t op)
{
    const uint32_t delta = flag(DF) ? 0 - uint32_t(sizeof(T)) : uint32_t(sizeof(T));
    const bool repeating = rep_ != RepNone;
    const StringClocks &time = stringClocks(op);
    stringOp_ = op;
    if (repeating) {
        if (index(ECX) == 0) {
            clocks_ += 5;
            return;
        }
        if (length_)
            clocks_ += time.start;
    }
    clocks_ += repeating ? time.each : time.once;
    const uint32_t si = index(ESI), di = index(EDI);
    auto moveSource = [&] { setIndex(ESI, si + delta); };
    auto moveTarget = [&] { setIndex(EDI, di + delta); };
    bool compares = false;
    switch (op & 0xFE) {
    case 0x6C: {  // INS
        const uint16_t port = uint16_t(s.regs[EDX]);
        checkPort(port, sizeof(T));
        // What the port gives would be lost if writing it failed.
        const uint32_t to = linear(ES, di, sizeof(T), true);
        translate(to, true, userLevel());
        checkAlignment(to, sizeof(T), true, userLevel());
        translate(to + uint32_t(sizeof(T)) - 1, true, userLevel());
        writeLinear<T>(to, in<T>(port), userLevel());
        moveTarget();
        break;
    }
    case 0x6E: {  // OUTS
        const uint16_t port = uint16_t(s.regs[EDX]);
        checkPort(port, sizeof(T));
        out<T>(port, read<T>(dataSeg(), si));
        moveSource();
        break;
    }
    case 0xA4:  // MOVS
        write<T>(ES, di, read<T>(dataSeg(), si));
        moveSource();
        moveTarget();
        break;
    case 0xA6: {  // CMPS
        const T a = read<T>(dataSeg(), si);
        alu<T>(7, a, read<T>(ES, di));
        moveSource();
        moveTarget();
        compares = true;
        break;
    }
    case 0xAA:  // STOS
        write<T>(ES, di, reg<T>(EAX));
        moveTarget();
        break;
    case 0xAC:  // LODS
        setReg<T>(EAX, read<T>(dataSeg(), si));
        moveSource();
        break;
    case 0xAE:  // SCAS
        alu<T>(7, reg<T>(EAX), read<T>(ES, di));
        moveTarget();
        compares = true;
        break;
    }

    if (repeating) {
        const uint32_t left = (index(ECX) - 1) & addressMask();
        setIndex(ECX, left);
        inRep_ = left != 0 && !(compares && flag(ZF) != (rep_ == RepZ));
    }
}

// op: 4 BT, 5 BTS, 6 BTR, 7 BTC
template <typename W> void Cpu386::bitTest(int op, bool immediate)
{
    constexpr uint32_t mask = uint32_t(kBits<W>) - 1;
    decodeModRm();
    uint32_t bit;
    if (immediate) {
        bit = fetch8();
        clocks_ += mod_ == 3 ? 3 : op == 4 ? 6 : 8;
    } else {
        bit = signExtend(reg<W>(reg_));
        clocks_ += mod_ == 3 ? 3 : op == 4 ? 12 : 13;
        if (mod_ != 3)  // a bit string in memory, of any length
            eaOff_ = (eaOff_ + uint32_t(int32_t(bit) >> std::countr_zero(mask + 1)) * uint32_t(sizeof(W))) & addressMask();
    }
    const W v = getRm<W>(), one = W(W(1) << (bit & mask));
    // The bit is found by rotating it into the carry.
    const W turned = std::rotr(v, int(bit & mask));
    setFlag(CF, v & one);
    setFlag(OF, (turned ^ turned << 1) & kTop<W>);
    switch (op) {
    case 5: setRm<W>(W(v | one)); break;
    case 6: setRm<W>(W(v & ~one)); break;
    case 7: setRm<W>(W(v ^ one)); break;
    }
}

template <typename W> void Cpu386::enter()
{
    const uint16_t size = fetch<uint16_t>();
    const int level = fetch8() & 0x1F;
    clocks_ += level == 0 ? 10 : level == 1 ? 12 : 15 + 4 * (level - 1);
    push<W>(reg<W>(EBP));
    const uint32_t frame = s.regs[ESP];
    if (level) {
        uint32_t bp = s.regs[EBP];
        for (int i = 1; i < level; ++i) {
            bp = (bp - uint32_t(sizeof(W))) & stackMask();
            push<W>(read<W>(SS, bp));
        }
        push<W>(W(frame));
    }
    setReg<W>(EBP, W(frame));
    setSp(s.regs[ESP] - size);
    // The new top of the stack has to be writable already.
    translate(linear(SS, s.regs[ESP] & stackMask(), sizeof(W), true), true, userLevel());
}

// LAR and LSL.
template <typename W> void Cpu386::selectorChecks(uint8_t op)
{
    decodeModRm();
    if (!usesDescriptors())
        fault(6);
    clocks_ += mod_ == 3 ? 17 : 18;
    const uint16_t selector = getRm<uint16_t>();
    Descriptor d;
    bool ok = (selector & 0xFFFC) && findDescriptor(selector, d);
    if (ok && d.isSystem()) {
        const int type = d.systemType();
        const bool sized = (type & 7) == 1 || (type & 7) == 3 || type == 2;  // it has a limit
        ok = op == 0x02 ? sized || type == 4 || type == 5 || type == 12 : sized;
    }
    if (ok && !(!d.isSystem() && d.isCode() && d.isConforming()))
        ok = d.dpl() >= std::max<int>(s.cpl, selector & 3);
    setFlag(ZF, ok);
    if (ok)
        setReg<W>(reg_, W(op == 0x02 ? d.high & 0x00F0FF00 : d.limit()));
}

template <typename W> void Cpu386::systemGroup()
{
    decodeModRm();
    switch (reg_) {
    case 0: case 1: {  // SGDT, SIDT
        needMemory();
        clocks_ += 9;
        const Table &t = reg_ == 0 ? s.gdt : s.idt;
        write<uint16_t>(eaSeg_, eaOff_, t.limit);
        // The top byte is stored even by the 16-bit form.
        write<uint32_t>(eaSeg_, (eaOff_ + 2) & addressMask(), t.base);
        break;
    }
    case 2: case 3: {  // LGDT, LIDT
        needMemory();
        needCpl0();
        clocks_ += 11;
        Table t;
        t.limit = read<uint16_t>(eaSeg_, eaOff_);
        t.base = read<uint32_t>(eaSeg_, (eaOff_ + 2) & addressMask());
        if (sizeof(W) == 2)
            t.base &= 0xFFFFFF;
        (reg_ == 2 ? s.gdt : s.idt) = t;
        break;
    }
    case 4:  // SMSW
        clocks_ += mod_ == 3 ? 2 : 3;
        if (mod_ == 3) setReg<W>(rm_, W(s.cr0));
        else setRm<uint16_t>(uint16_t(s.cr0));
        break;
    case 6: {  // LMSW: can set PE but not clear it
        needCpl0();
        clocks_ += mod_ == 3 ? 10 : 13;
        const uint16_t v = getRm<uint16_t>();
        setCr0((s.cr0 & ~uint32_t(MP | EM | TS)) | (v & 0xF));
        break;
    }
    case 7:  // INVLPG
        if (!is486_)
            fault(6);
        needMemory();
        needCpl0();
        flushPage(s.seg[eaSeg_].base + eaOff_);
        break;
    default: fault(6);
    }
}

void Cpu386::setCr0(uint32_t v)
{
    if ((v & PG) && !(v & PE))
        gp();
    if (is486_ && (v & (CD | NW)) == NW)
        gp();
    const uint32_t changed = s.cr0 ^ v;
    s.cr0 = is486_ ? (v & (PE | MP | EM | TS | NE | WP | AM | NW | CD | PG)) | ET : v | kCr0Fixed;
    if (changed & (PG | PE | (is486_ ? uint32_t(WP) : 0)))
        flushTlb();
}

// MOV to and from the control, debug and test registers.
void Cpu386::moveSpecial(uint8_t op)
{
    decodeModRm();  // the mode bits are ignored: the operand is always a register
    needCpl0();
    const bool toSpecial = op & 2;
    clocks_ += toSpecial ? 10 : 6;
    uint32_t &r = s.regs[rm_];
    if (op == 0x20 || op == 0x22) {
        if (reg_ != 0 && reg_ != 2 && reg_ != 3)
            fault(6);
        if (!toSpecial) {
            r = reg_ == 0 ? s.cr0 : reg_ == 2 ? s.cr2 : s.cr3;
        } else if (reg_ == 0) {
            setCr0(r);
        } else if (reg_ == 2) {
            s.cr2 = r;
        } else {
            s.cr3 = r & (kPageMask | (is486_ ? 0x18 : 0));  // with the 80486's cache control
            flushTlb();
        }
        return;
    }
    const bool debug = !(op & 4);
    uint32_t &target = debug ? s.dr[reg_ == 4 || reg_ == 5 ? reg_ + 2 : reg_] : s.tr[reg_];
    if (!debug && reg_ < (is486_ ? 3 : 6))
        fault(6);
    if (toSpecial)
        target = r;
    else
        r = target;
}

// CMPXCHG
template <typename T> void Cpu386::compareExchange()
{
    decodeModRm();
    const T v = getRm<T>();
    alu<T>(7, reg<T>(EAX), v);
    if (flag(ZF)) {
        setRm<T>(reg<T>(reg_));
    } else {
        setRm<T>(v);  // always writes
        setReg<T>(EAX, v);
    }
}

// XADD
template <typename T> void Cpu386::exchangeAdd()
{
    decodeModRm();
    const T v = getRm<T>();
    const T sum = alu<T>(0, v, reg<T>(reg_));
    setReg<T>(reg_, v);
    setRm<T>(sum);
}

// CPUID, which the later 80486s have.
void Cpu386::identify()
{
    const uint32_t leaf = s.regs[EAX];
    for (int r : {EAX, ECX, EDX, EBX})
        s.regs[r] = 0;
    if (leaf == 0) {
        s.regs[EAX] = 1;
        s.regs[EBX] = 0x756E6547;  // "GenuineIntel"
        s.regs[EDX] = 0x49656E69;
        s.regs[ECX] = 0x6C65746E;
    } else if (leaf == 1) {
        s.regs[EAX] = signature_;
        s.regs[EDX] = fpu_ ? 1 : 0;
    }
}

// The instructions that came with the 80486.
template <typename W> void Cpu386::execute486(uint8_t op)
{
    switch (op) {
    case 0x08: case 0x09: needCpl0(); break;  // INVD, WBINVD
    case 0xA2: identify(); break;
    case 0xB0: compareExchange<uint8_t>(); break;
    case 0xB1: compareExchange<W>(); break;
    case 0xC0: exchangeAdd<uint8_t>(); break;
    case 0xC1: exchangeAdd<W>(); break;
    case 0xC8: case 0xC9: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE: case 0xCF: {  // BSWAP
        const uint32_t v = s.regs[op & 7];
        // Undefined with 16 bits; many processors clear them.
        setReg<W>(op & 7, sizeof(W) == 2 ? W(0) : W(v << 24 | (v & 0xFF00) << 8 | (v >> 8 & 0xFF00) | v >> 24));
        break;
    }
    default: fault(6);
    }
}

template <typename W> void Cpu386::execute0F()
{
    const uint8_t op = fetch8();
    opcode_ = 0x100u | op;
    switch (op) {
    case 0x00: {
        decodeModRm();
        if (!usesDescriptors() || reg_ > 5)
            fault(6);
        clocks_ += mod_ == 3 ? 2 : 3;
        switch (reg_) {
        case 0: case 1: {  // SLDT, STR
            const uint16_t v = reg_ == 0 ? s.ldt.selector : s.task.selector;
            if (mod_ == 3) setReg<W>(rm_, v);
            else setRm<uint16_t>(v);
            break;
        }
        case 2: needCpl0(); clocks_ += 18; loadLdt(getRm<uint16_t>()); break;
        case 3: needCpl0(); clocks_ += 21; loadTaskRegister(getRm<uint16_t>()); break;
        case 4: case 5: {  // VERR, VERW
            clocks_ += 9;
            const uint16_t selector = getRm<uint16_t>();
            Descriptor d;
            bool ok = (selector & 0xFFFC) && findDescriptor(selector, d) && !d.isSystem();
            if (ok && !(d.isCode() && d.isConforming()))
                ok = d.dpl() >= std::max<int>(s.cpl, selector & 3);
            setFlag(ZF, ok && (reg_ == 4 ? d.isReadable() : d.isWritableData()));
            break;
        }
        }
        break;
    }
    case 0x01: systemGroup<W>(); break;
    case 0x02: case 0x03: selectorChecks<W>(op); break;
    case 0x06: needCpl0(); clocks_ += 5; s.cr0 &= ~uint32_t(TS); break;  // CLTS
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x26: moveSpecial(op); break;

    case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8E: case 0x8F: {
        const uint32_t rel = signExtend(fetch<W>());
        const bool taken = condition(op & 0x0F);
        clocks_ += taken ? 9 : 3;
        if (taken)
            jump<W>(s.eip + rel);
        break;
    }
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
    case 0x98: case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: case 0x9F:
        decodeModRm();
        clocks_ += mod_ == 3 ? 4 : 5;
        setRm<uint8_t>(condition(op & 0x0F) ? 1 : 0);
        break;

    case 0xA0: case 0xA8: clocks_ += 2; pushSelector(s.seg[op == 0xA0 ? FS : GS].selector, sizeof(W) == 4); break;
    case 0xA1: case 0xA9: {
        clocks_ += 7;
        const uint16_t v = peekStack<uint16_t>(0);
        loadSegment(op == 0xA1 ? FS : GS, v);
        setSp(s.regs[ESP] + uint32_t(sizeof(W)));
        break;
    }
    case 0xA3: bitTest<W>(4, false); break;
    case 0xAB: bitTest<W>(5, false); break;
    case 0xB3: bitTest<W>(6, false); break;
    case 0xBB: bitTest<W>(7, false); break;
    case 0xBA: {
        const uint32_t ip = s.eip;
        const int kind = fetch8() >> 3 & 7;
        if (kind < 4)
            fault(6);
        s.eip = ip;
        --length_;
        bitTest<W>(kind, true);
        break;
    }
    case 0xA4: case 0xA5: case 0xAC: case 0xAD: {  // SHLD, SHRD
        decodeModRm();
        const unsigned count = op & 1 ? reg<uint8_t>(ECX) : fetch8();
        clocks_ += mod_ == 3 ? 3 : 7;
        const W v = getRm<W>();
        setRm<W>(doubleShift<W>(v, reg<W>(reg_), count, op < 0xA8));
        break;
    }
    case 0xAF:
        decodeModRm();
        clocks_ += multiplyClocks(mod_ != 3) - multiplyClocks(false);
        setReg<W>(reg_, multiplyInto<W>(reg<W>(reg_), getRm<W>()));
        break;
    case 0xB2: case 0xB4: case 0xB5: {  // LSS, LFS, LGS
        decodeModRm();
        needMemory();
        clocks_ += 7;
        const W off = read<W>(eaSeg_, eaOff_);
        const uint16_t selector = read<uint16_t>(eaSeg_, (eaOff_ + uint32_t(sizeof(W))) & addressMask());
        loadSegment(op == 0xB2 ? SS : op == 0xB4 ? FS : GS, selector);
        setReg<W>(reg_, off);
        break;
    }
    case 0xB6: decodeModRm(); clocks_ += mod_ == 3 ? 3 : 6; setReg<W>(reg_, getRm<uint8_t>()); break;
    case 0xB7: decodeModRm(); clocks_ += mod_ == 3 ? 3 : 6; setReg<W>(reg_, W(getRm<uint16_t>())); break;
    case 0xBE: decodeModRm(); clocks_ += mod_ == 3 ? 3 : 6; setReg<W>(reg_, W(signExtend(getRm<uint8_t>()))); break;
    case 0xBF: decodeModRm(); clocks_ += mod_ == 3 ? 3 : 6; setReg<W>(reg_, W(signExtend(getRm<uint16_t>()))); break;
    case 0xBC: case 0xBD: {  // BSF, BSR: nothing is stored if there is no bit
        decodeModRm();
        const W v = getRm<W>();
        const int at = op == 0xBC ? std::countr_zero(v) : kBits<W> - 1 - std::countl_zero(v);
        clocks_ += 10 + 3 * (v ? op == 0xBC ? at : kBits<W> - 1 - at : 0);
        if (!v) {
            alu<W>(1, 0, 0);
            break;
        }
        setReg<W>(reg_, W(at));
        if (op == 0xBC && !(v & 1)) {
            alu<W>(1, W(at), 0);
            break;
        }
        // Undefined officially, but this is what is left in them.
        alu<W>(5, 0, v);
        if (op == 0xBC) {
            setFlag(CF, v & 2);
            setFlag(OF, v & kTop<W>);
        } else {
            const W top = std::rotl(v, kBits<W> - 1 - at);
            setFlag(CF, top & (kTop<W> >> 1));
            setFlag(OF, at == 0 || ((top ^ top << 1) & (kTop<W> >> 1)));
        }
        break;
    }
    default:
        if (!is486_)
            fault(6);
        execute486<W>(op);
    }
}

template <typename W> void Cpu386::execute(uint8_t op)
{
    constexpr bool wide = sizeof(W) == 4;
    if (op < 0x40 && (op & 7) < 6) {
        if (op & 1) aluOp<W>(op >> 3, op >> 1 & 3);
        else aluOp<uint8_t>(op >> 3, op >> 1 & 3);
        return;
    }

    switch (op) {
    case 0x06: case 0x0E: case 0x16: case 0x1E:  // PUSH sreg
        clocks_ += 2;
        pushSelector(s.seg[op >> 3].selector, wide);
        break;
    case 0x07: case 0x17: case 0x1F: {  // POP sreg
        clocks_ += 7;
        const uint16_t v = peekStack<uint16_t>(0);
        setSp(s.regs[ESP] + uint32_t(sizeof(W)));  // by the old width, for POP SS
        loadSegment(op >> 3, v);
        inhibitInterrupts_ = op == 0x17;
        break;
    }
    case 0x0F: execute0F<W>(); break;

    case 0x27: case 0x2F: {  // DAA, DAS
        clocks_ += 4;
        const uint8_t old = reg<uint8_t>(EAX);
        const bool sub = op == 0x2F;
        const bool low = (old & 0x0F) > 9 || flag(AF);
        const bool high = old > 0x99 || flag(CF);
        const uint8_t r = alu<uint8_t>(sub ? 5 : 0, old, uint8_t((low ? 0x06 : 0) | (high ? 0x60 : 0)));
        setFlag(AF, low);
        setFlag(CF, high || (sub && low && old < 6));
        setReg<uint8_t>(EAX, r);
        break;
    }
    case 0x37: case 0x3F: {  // AAA, AAS
        clocks_ += 4;
        const bool adjust = (reg<uint8_t>(EAX) & 0x0F) > 9 || flag(AF);
        const bool sub = op == 0x3F;
        const uint16_t old = reg<uint16_t>(EAX);
        const int by = adjust ? 0x106 : 0;  // a carry out of AL reaches AH
        setReg<uint16_t>(EAX, uint16_t((sub ? old - by : old + by) & 0xFF0F));
        alu<uint8_t>(sub ? 5 : 0, uint8_t(old), uint8_t(by));
        setFlag(AF, adjust);
        setFlag(CF, adjust);
        break;
    }

    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        clocks_ += 2;
        setReg<W>(op & 7, increment<W>(reg<W>(op & 7), op & 8));
        break;
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        clocks_ += 2;
        push<W>(reg<W>(op & 7));
        break;
    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
        clocks_ += 4;
        const W v = pop<W>();
        setReg<W>(op & 7, v);
        break;
    }
    case 0x60: {  // PUSHA
        clocks_ += 18;
        const W sp = reg<W>(ESP);
        for (int r = EAX; r <= EDI; ++r)
            push<W>(r == ESP ? sp : reg<W>(r));
        break;
    }
    case 0x61:  // POPA
        clocks_ += 24;
        for (int r = EDI; r >= EAX; --r) {
            const W v = pop<W>();
            if (r != ESP)
                setReg<W>(r, v);
            else if (wide && !s.seg[SS].big)  // the skipped value still gets into the upper half
                s.regs[ESP] = (uint32_t(v) & 0xFFFF0000) | (s.regs[ESP] & 0xFFFF);
        }
        break;
    case 0x62: {  // BOUND
        decodeModRm();
        needMemory();
        clocks_ += 10;
        using Signed = std::make_signed_t<W>;
        const Signed v = Signed(reg<W>(reg_));
        const Signed low = Signed(read<W>(eaSeg_, eaOff_));
        const Signed high = Signed(read<W>(eaSeg_, (eaOff_ + uint32_t(sizeof(W))) & addressMask()));
        if (v < low || v > high)
            fault(5);
        break;
    }
    case 0x63: {  // ARPL
        decodeModRm();
        if (!usesDescriptors())
            fault(6);
        clocks_ += mod_ == 3 ? 20 : 21;
        const uint16_t v = getRm<uint16_t>(), by = reg<uint16_t>(reg_);
        const bool raise = (v & 3) < (by & 3);
        setFlag(ZF, raise);
        if (raise)
            setRm<uint16_t>(uint16_t((v & ~3) | (by & 3)));
        break;
    }
    case 0x68: clocks_ += 2; push<W>(fetch<W>()); break;
    case 0x6A: clocks_ += 2; push<W>(W(signExtend(fetch8()))); break;
    case 0x69: case 0x6B: {  // IMUL reg, rm, immediate
        decodeModRm();
        clocks_ += multiplyClocks(mod_ != 3) - multiplyClocks(false);
        const W b = op == 0x69 ? fetch<W>() : W(signExtend(fetch8()));
        setReg<W>(reg_, multiplyInto<W>(getRm<W>(), b));
        break;
    }
    case 0x6C: case 0x6E: case 0xA4: case 0xA6: case 0xAA: case 0xAC: case 0xAE:
        stringOp<uint8_t, W>(op);
        break;
    case 0x6D: case 0x6F: case 0xA5: case 0xA7: case 0xAB: case 0xAD: case 0xAF:
        stringOp<W, W>(op);
        break;

    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        const uint32_t rel = signExtend(fetch8());
        const bool taken = condition(op & 0x0F);
        clocks_ += taken ? 9 : 3;
        if (taken)
            jump<W>(s.eip + rel);
        break;
    }

    case 0x80: case 0x82: decodeModRm(); aluImmediate<uint8_t>(fetch8()); break;
    case 0x81: decodeModRm(); aluImmediate<W>(fetch<W>()); break;
    case 0x83: decodeModRm(); aluImmediate<W>(W(signExtend(fetch8()))); break;
    case 0x84: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 5; alu<uint8_t>(4, getRm<uint8_t>(), reg<uint8_t>(reg_)); break;
    case 0x85: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 5; alu<W>(4, getRm<W>(), reg<W>(reg_)); break;
    case 0x86: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : 5;
        const uint8_t v = getRm<uint8_t>();
        setRm<uint8_t>(reg<uint8_t>(reg_));
        setReg<uint8_t>(reg_, v);
        break;
    }
    case 0x87: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : 5;
        const W v = getRm<W>();
        setRm<W>(reg<W>(reg_));
        setReg<W>(reg_, v);
        break;
    }
    case 0x88: decodeModRm(); clocks_ += 2; setRm<uint8_t>(reg<uint8_t>(reg_)); break;
    case 0x89: decodeModRm(); clocks_ += 2; setRm<W>(reg<W>(reg_)); break;
    case 0x8A: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 4; setReg<uint8_t>(reg_, getRm<uint8_t>()); break;
    case 0x8B: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 4; setReg<W>(reg_, getRm<W>()); break;
    case 0x8C:
        decodeModRm();
        if (reg_ > 5)
            fault(6);
        clocks_ += 2;
        if (mod_ == 3) setReg<W>(rm_, s.seg[reg_].selector);
        else setRm<uint16_t>(s.seg[reg_].selector);
        break;
    case 0x8D: decodeModRm(); needMemory(); clocks_ += 2; setReg<W>(reg_, W(eaOff_)); break;
    case 0x8E:
        decodeModRm();
        if (reg_ > 5 || reg_ == CS)
            fault(6);
        clocks_ += mod_ == 3 ? 2 : 5;
        loadSegment(reg_, getRm<uint16_t>());
        inhibitInterrupts_ = reg_ == SS;
        break;
    case 0x8F: {
        // An address based on ESP uses its value after the pop.
        const W v = pop<W>();
        decodeModRm();
        if (reg_)
            fault(6);
        clocks_ += 5;
        setRm<W>(v);
        break;
    }

    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
        clocks_ += 3;
        const W v = reg<W>(EAX);
        setReg<W>(EAX, reg<W>(op & 7));
        setReg<W>(op & 7, v);
        break;
    }
    case 0x98:
        clocks_ += 3;
        if (wide) s.regs[EAX] = signExtend(reg<uint16_t>(EAX));
        else setReg<uint16_t>(EAX, uint16_t(signExtend(reg<uint8_t>(EAX))));
        break;
    case 0x99: clocks_ += 2; setReg<W>(EDX, reg<W>(EAX) & kTop<W> ? W(~W(0)) : W(0)); break;
    case 0x9A: {
        clocks_ += 17;
        const W off = fetch<W>();
        const uint16_t selector = fetch<uint16_t>();
        farCall<W>(selector, off);
        break;
    }
    case 0x9B:  // WAIT
        if ((s.cr0 & (MP | TS)) == (MP | TS))
            fault(7);
        clocks_ += is486_ ? 1 : 6;
        coprocessorBusy();
        break;
    case 0x9C: needVirtualIopl(); clocks_ += 4; push<W>(W(s.eflags & ~uint32_t(VM | RF))); break;
    case 0x9D: {
        needVirtualIopl();
        clocks_ += 5;
        const W v = pop<W>();
        popFlags(v, wide);
        break;
    }
    case 0x9E: clocks_ += 3; s.eflags = (s.eflags & ~0xD5u) | (reg<uint8_t>(4) & 0xD5); break;
    case 0x9F: clocks_ += 2; setReg<uint8_t>(4, uint8_t(s.eflags)); break;

    case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
        const uint32_t off = address32_ ? fetch<uint32_t>() : fetch<uint16_t>();
        clocks_ += op < 0xA2 ? 4 : 2;
        switch (op) {
        case 0xA0: setReg<uint8_t>(EAX, read<uint8_t>(dataSeg(), off)); break;
        case 0xA1: setReg<W>(EAX, read<W>(dataSeg(), off)); break;
        case 0xA2: write<uint8_t>(dataSeg(), off, reg<uint8_t>(EAX)); break;
        case 0xA3: write<W>(dataSeg(), off, reg<W>(EAX)); break;
        }
        break;
    }
    case 0xA8: clocks_ += 2; alu<uint8_t>(4, reg<uint8_t>(EAX), fetch8()); break;
    case 0xA9: clocks_ += 2; alu<W>(4, reg<W>(EAX), fetch<W>()); break;

    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        clocks_ += 2;
        setReg<uint8_t>(op & 7, fetch8());
        break;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        clocks_ += 2;
        setReg<W>(op & 7, fetch<W>());
        break;

    case 0xC0: case 0xD0: case 0xD2: shiftGroup<uint8_t>(op); break;
    case 0xC1: case 0xD1: case 0xD3: shiftGroup<W>(op); break;
    case 0xC2: case 0xC3: {
        clocks_ += 13;
        const uint32_t release = op == 0xC2 ? fetch<uint16_t>() : 0;
        jump<W>(pop<W>());
        setSp(s.regs[ESP] + release);
        break;
    }
    case 0xC4: case 0xC5: {  // LES, LDS
        decodeModRm();
        needMemory();
        clocks_ += 7;
        const W off = read<W>(eaSeg_, eaOff_);
        loadSegment(op == 0xC4 ? ES : DS, read<uint16_t>(eaSeg_, (eaOff_ + uint32_t(sizeof(W))) & addressMask()));
        setReg<W>(reg_, off);
        break;
    }
    case 0xC6: case 0xC7: {
        decodeModRm();
        if (reg_)
            fault(6);
        clocks_ += 2;
        if (op == 0xC6) setRm<uint8_t>(fetch8());
        else setRm<W>(fetch<W>());
        break;
    }
    case 0xC8: enter<W>(); break;
    case 0xC9: {  // LEAVE
        clocks_ += 4;
        setSp(s.regs[EBP]);
        const W v = pop<W>();
        setReg<W>(EBP, v);
        break;
    }
    case 0xCA: clocks_ += 18; farReturn<W>(fetch<uint16_t>()); break;
    case 0xCB: clocks_ += 18; farReturn<W>(0); break;
    case 0xCC: interrupt(3, Source::Breakpoint); break;
    case 0xCD: interrupt(fetch8(), Source::Software); break;
    case 0xCE:
        clocks_ += 3;
        if (flag(OF))
            interrupt(4, Source::Breakpoint);
        break;
    case 0xCF: clocks_ += 22; interruptReturn<W>(); break;

    case 0xD4: {  // AAM
        clocks_ += 17;
        const uint8_t base = fetch8(), al = reg<uint8_t>(EAX);
        if (base == 0) {
            alu<uint8_t>(5, al >> 1, 0);
            savedFlags_ = s.eflags;
            fault(0);
        }
        setReg<uint16_t>(EAX, uint16_t((al / base) << 8 | al % base));
        s.eflags &= ~uint32_t(CF | OF | AF);
        setSzp(uint8_t(al % base));
        break;
    }
    case 0xD5: {  // AAD: the final step is an 8-bit ADD
        clocks_ += 19;
        const uint8_t base = fetch8();
        setReg<uint16_t>(EAX, alu<uint8_t>(0, uint8_t(reg<uint8_t>(4) * base), reg<uint8_t>(EAX)));
        break;
    }
    case 0xD6: clocks_ += 2; setReg<uint8_t>(EAX, flag(CF) ? 0xFF : 0); break;  // SALC
    case 0xD7:
        clocks_ += 5;
        setReg<uint8_t>(EAX, read<uint8_t>(dataSeg(), (s.regs[EBX] + reg<uint8_t>(EAX)) & addressMask()));
        break;
    case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        escape(op);
        break;

    case 0xE0: case 0xE1: case 0xE2: {  // LOOPNZ, LOOPZ, LOOP
        const uint32_t rel = signExtend(fetch8());
        setIndex(ECX, s.regs[ECX] - 1);
        clocks_ += 13;
        if (index(ECX) != 0 && (op == 0xE2 || flag(ZF) == (op == 0xE1)))
            jump<W>(s.eip + rel);
        break;
    }
    case 0xE3: {  // JCXZ
        const uint32_t rel = signExtend(fetch8());
        clocks_ += index(ECX) ? 5 : 11;
        if (!index(ECX))
            jump<W>(s.eip + rel);
        break;
    }
    case 0xE4: case 0xE5: case 0xE6: case 0xE7: case 0xEC: case 0xED: case 0xEE: case 0xEF: {
        const uint16_t port = op < 0xE8 ? fetch8() : reg<uint16_t>(EDX);
        checkPort(port, op & 1 ? int(sizeof(W)) : 1);
        clocks_ += op & 2 ? 10 : 12;
        switch (op & 3) {
        case 0: setReg<uint8_t>(EAX, in<uint8_t>(port)); break;
        case 1: setReg<W>(EAX, in<W>(port)); break;
        case 2: out<uint8_t>(port, reg<uint8_t>(EAX)); break;
        case 3: out<W>(port, reg<W>(EAX)); break;
        }
        break;
    }
    case 0xE8: {
        clocks_ += 9;
        const W rel = fetch<W>();
        const uint32_t from = s.eip;
        push<W>(W(from));
        jump<W>(from + rel);
        break;
    }
    case 0xE9: {
        clocks_ += 9;
        const W rel = fetch<W>();
        jump<W>(s.eip + rel);
        break;
    }
    case 0xEA: {
        clocks_ += 12;
        const W off = fetch<W>();
        const uint16_t selector = fetch<uint16_t>();
        farJump(selector, off);
        break;
    }
    case 0xEB: {
        clocks_ += 9;
        const uint32_t rel = signExtend(fetch8());
        jump<W>(s.eip + rel);
        break;
    }

    case 0xF4: needCpl0(); clocks_ += 5; halted_ = true; break;
    case 0xF5: clocks_ += 2; s.eflags ^= CF; break;
    case 0xF6: group3<uint8_t>(); break;
    case 0xF7: group3<W>(); break;
    case 0xF8: clocks_ += 2; setFlag(CF, false); break;
    case 0xF9: clocks_ += 2; setFlag(CF, true); break;
    case 0xFA: needIopl(); clocks_ += 3; setFlag(IF, false); break;
    case 0xFB:
        needIopl();
        clocks_ += 3;
        if (!flag(IF)) inhibitInterrupts_ = true;
        setFlag(IF, true);
        break;
    case 0xFC: clocks_ += 2; setFlag(DF, false); break;
    case 0xFD: clocks_ += 2; setFlag(DF, true); break;
    case 0xFE:
        decodeModRm();
        if (reg_ > 1)
            fault(6);
        incDec<uint8_t>();
        break;
    case 0xFF: group5<W>(); break;
    default: fault(6);  // F1h
    }
}

// Used by the recompiler as well.
#define FLAG_FUNCTIONS(T) \
    template void Cpu386::multiplyFlags<T>(T, T, bool, bool); \
    template void Cpu386::divideFlags<T>(T, T, bool);
FLAG_FUNCTIONS(uint8_t)
FLAG_FUNCTIONS(uint16_t)
FLAG_FUNCTIONS(uint32_t)
#undef FLAG_FUNCTIONS

} // namespace fb

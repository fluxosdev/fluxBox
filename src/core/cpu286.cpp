#include "cpu286.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <utility>

namespace fb {

namespace {
constexpr uint32_t kAddressMask = 0xFFFFFF;
constexpr uint8_t kRealAccess = 0x93;  // present, writable, accessed
constexpr int kMaxInstruction = 10;    // longer ones are a protection fault

constexpr std::array<bool, 256> kParityEven = [] {
    std::array<bool, 256> t{};
    for (unsigned i = 0; i < 256; ++i)
        t[i] = !(std::popcount(i) & 1);
    return t;
}();
bool parityEven(uint8_t v) { return kParityEven[v]; }
} // namespace

void Cpu286::reset()
{
    // An address in the top 64 KB: A20-A23 stay high until the first far jump.
    s = State{};
    for (Segment &g : s.seg)
        g = {0, 0, 0xFFFF, kRealAccess};
    s.seg[CS] = {0xF000, 0xFF0000, 0xFFFF, kRealAccess};
    s.ip = 0xFFF0;
    s.flags = AlwaysSet;
    s.msw = 0xFFF0;
    s.idt = {0, 0x03FF};
    s.gdt = {0, 0xFFFF};
    halted_ = shutdown_ = inhibitInterrupts_ = inRep_ = waiting_ = false;
    memory_.flush();
}

void Cpu286::loadRealSegment(int reg, uint16_t selector)
{
    s.seg[reg] = {selector, uint32_t(selector) << 4, 0xFFFF, kRealAccess};
}

// ---------------------------------------------------------------------------
// Bus access
// ---------------------------------------------------------------------------

uint8_t Cpu286::busRead8(uint32_t a)
{
    ++busCycles_;
    return memory_.read(a & kAddressMask);
}

uint16_t Cpu286::busRead16(uint32_t a)
{
    busCycles_ += a & 1 ? 2 : 1;
    const uint8_t lo = memory_.read(a & kAddressMask);
    return uint16_t(lo | memory_.read((a + 1) & kAddressMask) << 8);
}

void Cpu286::busWrite8(uint32_t a, uint8_t v)
{
    ++busCycles_;
    memory_.write(a & kAddressMask, v);
}

void Cpu286::busWrite16(uint32_t a, uint16_t v)
{
    busCycles_ += a & 1 ? 2 : 1;
    memory_.write(a & kAddressMask, uint8_t(v));
    memory_.write((a + 1) & kAddressMask, uint8_t(v >> 8));
}

void Cpu286::check(const Segment &g, uint16_t off, int size, bool write, bool stack) const
{
    const unsigned last = unsigned(off) + unsigned(size) - 1;
    // Writable data that grows upwards, which is nearly everything.
    if ((g.access & 0x1E) == 0x12 && last <= g.limit)
        return;
    const bool data = (g.access & 0x18) == 0x10;
    if (write ? !data || !(g.access & 0x02) : !data && (g.access & 0x1A) != 0x1A)
        gp();
    const bool expandDown = data && (g.access & 0x04);
    if (expandDown ? off <= g.limit || last > 0xFFFF : last > g.limit)
        faultCode(stack && protectedMode() ? 12 : 13, 0);
}

uint8_t Cpu286::read8(int seg, uint16_t off)
{
    check(s.seg[seg], off, 1, false, seg == SS);
    return busRead8(s.seg[seg].base + off);
}

uint16_t Cpu286::read16(int seg, uint16_t off)
{
    check(s.seg[seg], off, 2, false, seg == SS);
    return busRead16(s.seg[seg].base + off);
}

void Cpu286::write8(int seg, uint16_t off, uint8_t v)
{
    check(s.seg[seg], off, 1, true, seg == SS);
    busWrite8(s.seg[seg].base + off, v);
}

void Cpu286::write16(int seg, uint16_t off, uint16_t v)
{
    check(s.seg[seg], off, 2, true, seg == SS);
    busWrite16(s.seg[seg].base + off, v);
}

uint8_t Cpu286::in8(uint16_t port)
{
    needIopl();
    ++busCycles_;
    return bus_.ioRead(port);
}

uint16_t Cpu286::in16(uint16_t port)
{
    needIopl();
    ++busCycles_;
    return bus_.ioRead16(port);
}

void Cpu286::out8(uint16_t port, uint8_t v)
{
    needIopl();
    ++busCycles_;
    bus_.ioWrite(port, v);
}

void Cpu286::out16(uint16_t port, uint16_t v)
{
    needIopl();
    ++busCycles_;
    bus_.ioWrite16(port, v);
}

uint8_t Cpu286::fetch8()
{
    if (++length_ > kMaxInstruction || s.ip > s.seg[CS].limit)
        gp();
    return memory_.read((s.seg[CS].base + s.ip++) & kAddressMask);
}

uint16_t Cpu286::fetch16()
{
    const uint8_t lo = fetch8();
    return uint16_t(lo | fetch8() << 8);
}

void Cpu286::push(uint16_t v)
{
    write16(SS, uint16_t(s.regs[SP] - 2), v);
    s.regs[SP] -= 2;
}

uint16_t Cpu286::pop()
{
    const uint16_t v = read16(SS, s.regs[SP]);
    s.regs[SP] += 2;
    return v;
}

// ---------------------------------------------------------------------------
// Operand decode
// ---------------------------------------------------------------------------

void Cpu286::setReg8(int r, uint8_t v)
{
    uint16_t &w = s.regs[r & 3];
    w = uint16_t(r & 4 ? (w & 0x00FF) | v << 8 : (w & 0xFF00) | v);
}

void Cpu286::decodeModRm()
{
    const uint8_t b = fetch8();
    mod_ = b >> 6;
    reg_ = (b >> 3) & 7;
    rm_ = b & 7;
    if (mod_ == 3)
        return;

    const uint16_t *r = s.regs;
    uint16_t off = 0;
    int seg = DS;
    switch (rm_) {
    case 0: off = uint16_t(r[BX] + r[SI]); break;
    case 1: off = uint16_t(r[BX] + r[DI]); break;
    case 2: off = uint16_t(r[BP] + r[SI]); seg = SS; break;
    case 3: off = uint16_t(r[BP] + r[DI]); seg = SS; break;
    case 4: off = r[SI]; break;
    case 5: off = r[DI]; break;
    case 6: off = r[BP]; seg = SS; break;
    case 7: off = r[BX]; break;
    }
    if (mod_ == 0 && rm_ == 6) {
        off = fetch16();
        seg = DS;
    } else if (mod_ == 1) {
        off = uint16_t(off + int8_t(fetch8()));
    } else if (mod_ == 2) {
        off = uint16_t(off + fetch16());
    }
    if (mod_ != 0 && rm_ < 4)
        ++clocks_;  // base + index + displacement
    eaOff_ = off;
    eaSeg_ = segOverride_ >= 0 ? segOverride_ : seg;
}

void Cpu286::setRm8(uint8_t v)
{
    if (mod_ == 3)
        setReg8(rm_, v);
    else
        write8(eaSeg_, eaOff_, v);
}

void Cpu286::setRm16(uint16_t v)
{
    if (mod_ == 3)
        s.regs[rm_] = v;
    else
        write16(eaSeg_, eaOff_, v);
}

// ---------------------------------------------------------------------------
// ALU
// ---------------------------------------------------------------------------

void Cpu286::setSzp8(uint8_t v)
{
    setFlag(SF, v & 0x80);
    setFlag(ZF, v == 0);
    setFlag(PF, parityEven(v));
}

void Cpu286::setSzp16(uint16_t v)
{
    setFlag(SF, v & 0x8000);
    setFlag(ZF, v == 0);
    setFlag(PF, parityEven(uint8_t(v)));
}

// op: 0 ADD, 1 OR, 2 ADC, 3 SBB, 4 AND, 5 SUB, 6 XOR, 7 CMP
uint8_t Cpu286::alu8(int op, uint8_t a, uint8_t b)
{
    unsigned r = 0;
    const unsigned carry = (op == 2 || op == 3) && flag(CF);
    switch (op) {
    case 0: case 2: r = a + b + carry; setFlag(OF, (a ^ r) & (b ^ r) & 0x80); break;
    case 3: case 5: case 7: r = a - b - carry; setFlag(OF, (a ^ b) & (a ^ r) & 0x80); break;
    case 1: r = a | b; break;
    case 4: r = a & b; break;
    case 6: r = a ^ b; break;
    }
    if (op == 1 || op == 4 || op == 6) {
        s.flags &= uint16_t(~(CF | OF | AF));
    } else {
        setFlag(CF, r & 0x100);
        setFlag(AF, (a ^ b ^ r) & 0x10);
    }
    setSzp8(uint8_t(r));
    return uint8_t(r);
}

uint16_t Cpu286::alu16(int op, uint16_t a, uint16_t b)
{
    unsigned r = 0;
    const unsigned carry = (op == 2 || op == 3) && flag(CF);
    switch (op) {
    case 0: case 2: r = a + b + carry; setFlag(OF, (a ^ r) & (b ^ r) & 0x8000); break;
    case 3: case 5: case 7: r = a - b - carry; setFlag(OF, (a ^ b) & (a ^ r) & 0x8000); break;
    case 1: r = a | b; break;
    case 4: r = a & b; break;
    case 6: r = a ^ b; break;
    }
    if (op == 1 || op == 4 || op == 6) {
        s.flags &= uint16_t(~(CF | OF | AF));
    } else {
        setFlag(CF, r & 0x10000);
        setFlag(AF, (a ^ b ^ r) & 0x10);
    }
    setSzp16(uint16_t(r));
    return uint16_t(r);
}

// op: 0 ROL, 1 ROR, 2 RCL, 3 RCR, 4 and 6 SHL, 5 SHR, 7 SAR
uint16_t Cpu286::shift(int op, uint16_t v, unsigned count, bool wide)
{
    count &= 0x1F;
    if (!count)
        return v;
    const unsigned top = wide ? 0x8000 : 0x80, mask = wide ? 0xFFFF : 0xFF;
    unsigned r = v;
    bool cf = flag(CF), of = false;
    for (; count; --count) {
        const bool msb = r & top, lsb = r & 1;
        switch (op) {
        case 0: r = (r << 1 | msb) & mask; cf = msb; of = bool(r & top) != cf; break;
        case 1: r = r >> 1 | (lsb ? top : 0); cf = lsb; of = bool(r & top) != bool(r & top >> 1); break;
        case 2: r = (r << 1 | cf) & mask; cf = msb; of = bool(r & top) != cf; break;
        case 3: r = r >> 1 | (cf ? top : 0); cf = lsb; of = bool(r & top) != bool(r & top >> 1); break;
        case 4: case 6: r = (r << 1) & mask; cf = msb; of = bool(r & top) != cf; break;
        case 5: r >>= 1; cf = lsb; of = msb; break;
        case 7: r = r >> 1 | (msb ? top : 0); cf = lsb; of = false; break;
        }
    }
    setFlag(CF, cf);
    setFlag(OF, of);
    if (op >= 4) {
        setFlag(AF, op == 5 || op == 7 || (r & 0x10));
        if (wide) setSzp16(uint16_t(r));
        else setSzp8(uint8_t(r));
    }
    return uint16_t(r);
}

bool Cpu286::condition(int cc) const
{
    bool r = false;
    switch (cc >> 1) {
    case 0: r = flag(OF); break;
    case 1: r = flag(CF); break;
    case 2: r = flag(ZF); break;
    case 3: r = flag(CF) || flag(ZF); break;
    case 4: r = flag(SF); break;
    case 5: r = flag(PF); break;
    case 6: r = flag(SF) != flag(OF); break;
    case 7: r = flag(ZF) || flag(SF) != flag(OF); break;
    }
    return r != bool(cc & 1);
}

void Cpu286::popFlags(uint16_t v)
{
    uint16_t writable = 0x0FD5;
    if (protectedMode()) {
        writable |= NT;
        if (s.cpl == 0)
            writable |= IOPL;
        if (s.cpl > (s.flags & IOPL) >> 12)
            writable &= uint16_t(~IF);
    }
    s.flags = uint16_t((s.flags & ~writable) | (v & writable) | AlwaysSet);
}

// ---------------------------------------------------------------------------
// Descriptors
// ---------------------------------------------------------------------------

// False if the selector is outside its table.
bool Cpu286::findDescriptor(uint16_t selector, Descriptor &d)
{
    const bool local = selector & 4;
    if (local && !(s.ldt.access & 0x80))
        return false;
    const uint32_t base = local ? s.ldt.base : s.gdt.base;
    const uint16_t limit = local ? s.ldt.limit : s.gdt.limit;
    const uint16_t index = selector & 0xFFF8;
    if (unsigned(index) + 7 > limit)
        return false;
    d.address = base + index;
    d.limit = busRead16(d.address);
    d.base = busRead16(d.address + 2);
    const uint16_t high = busRead16(d.address + 4);
    d.base |= uint32_t(high & 0xFF) << 16;
    d.access = uint8_t(high >> 8);
    return true;
}

Cpu286::Descriptor Cpu286::descriptor(uint16_t selector, uint8_t vector, uint16_t ext)
{
    Descriptor d;
    if (!findDescriptor(selector, d))
        faultCode(vector, uint16_t((selector & 0xFFFC) | ext));
    return d;
}

void Cpu286::markAccessed(Descriptor &d)
{
    if (d.access & 1)
        return;
    d.access |= 1;
    busWrite8(d.address + 5, d.access);
}

Cpu286::Segment Cpu286::makeSegment(uint16_t selector, const Descriptor &d)
{
    return {selector, d.base, d.limit, d.access};
}

// MOV and POP to a segment register, LDS and LES.
void Cpu286::loadSegment(int reg, uint16_t selector)
{
    if (!protectedMode()) {
        loadRealSegment(reg, selector);
        return;
    }
    clocks_ += 15;
    if (reg == SS) {
        loadStack(selector, s.cpl, 13);
        return;
    }
    if (!(selector & 0xFFFC)) {
        s.seg[reg] = {selector, 0, 0, 0};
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

void Cpu286::loadStack(uint16_t selector, int cpl, uint8_t vector, uint16_t ext)
{
    const uint16_t code = uint16_t((selector & 0xFFFC) | ext);
    if (!(selector & 0xFFFC))
        faultCode(vector, ext);
    Descriptor d = descriptor(selector, vector, ext);
    if ((selector & 3) != cpl || d.dpl() != cpl || !d.isWritableData())
        faultCode(vector, code);
    if (!d.present())
        faultCode(12, code);
    markAccessed(d);
    s.seg[SS] = makeSegment(selector, d);
}

void Cpu286::loadCode(uint16_t selector, Descriptor &d, int cpl, uint16_t off)
{
    if (off > d.limit)
        gp();
    markAccessed(d);
    s.seg[CS] = makeSegment(uint16_t((selector & 0xFFFC) | cpl), d);
    s.cpl = uint8_t(cpl);
    s.ip = off;
}

// After a return to an outer level, data segments it may not see become null.
void Cpu286::dropInaccessible()
{
    for (int reg : {int(ES), int(DS)}) {
        Segment &g = s.seg[reg];
        const bool conforming = (g.access & 0x1C) == 0x1C;
        if (!conforming && ((g.access >> 5) & 3) < s.cpl)
            g = {0, 0, 0, 0};
    }
}

void Cpu286::loadLdt(uint16_t selector)
{
    if (!(selector & 0xFFFC)) {
        s.ldt = {selector, 0, 0, 0};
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

void Cpu286::loadTaskRegister(uint16_t selector)
{
    const uint16_t code = selector & 0xFFFC;
    if (!code || (selector & 4))
        gp(code);
    Descriptor d = descriptor(selector, 13);
    if (!d.isSystem() || d.systemType() != 1)
        gp(code);
    if (!d.present())
        faultCode(11, code);
    d.access |= 2;  // busy
    busWrite8(d.address + 5, d.access);
    s.tr = makeSegment(selector, d);
}

// ---------------------------------------------------------------------------
// Control transfer
// ---------------------------------------------------------------------------

void Cpu286::jump(uint16_t ip)
{
    clocks_ += 2 * waitStates_;  // refilling the empty queue at the target
    if (ip > s.seg[CS].limit)
        gp();
    s.ip = ip;
}

void Cpu286::farJump(uint16_t selector, uint16_t off)
{
    if (!protectedMode()) {
        loadRealSegment(CS, selector);
        s.ip = off;
        return;
    }
    clocks_ += 12;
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
    if ((type != 1 && type != 4 && type != 5) || d.dpl() < std::max<int>(s.cpl, rpl))
        gp(code);
    if (!d.present())
        faultCode(11, code);
    if (type == 1) {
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

void Cpu286::farCall(uint16_t selector, uint16_t off)
{
    if (!protectedMode()) {
        push(s.seg[CS].selector);
        push(s.ip);
        farJump(selector, off);
        return;
    }
    clocks_ += 13;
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
        push(s.seg[CS].selector);
        push(s.ip);
        loadCode(selector, d, s.cpl, off);
        return;
    }
    const int type = d.systemType();
    if ((type != 1 && type != 4 && type != 5) || d.dpl() < std::max<int>(s.cpl, rpl))
        gp(code);
    if (!d.present())
        faultCode(11, code);
    if (type == 1)
        switchTask(selector, SwitchKind::Call);
    else if (type == 5)
        switchTask(d.selector(), SwitchKind::Call);
    else
        callGate(d, selector);
}

// The stack for a more privileged level comes from the task state segment.
void Cpu286::privilegedStack(int level, uint16_t &ss, uint16_t &sp, uint16_t ext)
{
    const uint16_t at = uint16_t(2 + level * 4);
    if (!(s.tr.access & 0x80) || at + 3 > s.tr.limit)
        faultCode(10, uint16_t((s.tr.selector & 0xFFFC) | ext));
    sp = busRead16(s.tr.base + at);
    ss = busRead16(s.tr.base + at + 2);
}

void Cpu286::callGate(const Descriptor &gate, uint16_t)
{
    clocks_ += 15;
    const uint16_t target = gate.selector(), code = target & 0xFFFC;
    if (!code)
        gp();
    Descriptor c = descriptor(target, 13);
    if (c.isSystem() || !c.isCode() || c.dpl() > s.cpl)
        gp(code);
    if (!c.present())
        faultCode(11, code);

    const uint16_t oldCs = s.seg[CS].selector, oldIp = s.ip;
    if (c.isConforming() || c.dpl() == s.cpl) {
        push(oldCs);
        push(oldIp);
        loadCode(target, c, s.cpl, gate.offset());
        return;
    }
    clocks_ += 41 + 4 * gate.words();
    uint16_t parameters[32];
    const uint16_t oldSs = s.seg[SS].selector, oldSp = s.regs[SP];
    for (int i = 0; i < gate.words(); ++i)
        parameters[i] = read16(SS, uint16_t(oldSp + i * 2));
    uint16_t ss = 0, sp = 0;
    privilegedStack(c.dpl(), ss, sp, 0);
    loadStack(ss, c.dpl(), 10);
    s.regs[SP] = sp;
    push(oldSs);
    push(oldSp);
    for (int i = gate.words() - 1; i >= 0; --i)
        push(parameters[i]);
    push(oldCs);
    push(oldIp);
    loadCode(target, c, c.dpl(), gate.offset());
}

void Cpu286::farReturn(uint16_t release)
{
    const uint16_t sp = s.regs[SP];
    const uint16_t off = read16(SS, sp);
    const uint16_t selector = read16(SS, uint16_t(sp + 2));
    if (!protectedMode()) {
        s.regs[SP] = uint16_t(sp + 4 + release);
        farJump(selector, off);
        return;
    }
    clocks_ += 10;
    const uint16_t code = selector & 0xFFFC;
    const int rpl = selector & 3;
    if (!code)
        gp();
    Descriptor d = descriptor(selector, 13);
    if (rpl < s.cpl || d.isSystem() || !d.isCode() || (d.isConforming() ? d.dpl() > rpl : d.dpl() != rpl))
        gp(code);
    if (!d.present())
        faultCode(11, code);
    if (rpl == s.cpl) {
        s.regs[SP] = uint16_t(sp + 4 + release);
        loadCode(selector, d, rpl, off);
        return;
    }
    clocks_ += 30;
    const uint16_t newSp = read16(SS, uint16_t(sp + 4 + release));
    const uint16_t newSs = read16(SS, uint16_t(sp + 6 + release));
    loadStack(newSs, rpl, 13);
    s.regs[SP] = uint16_t(newSp + release);
    loadCode(selector, d, rpl, off);
    dropInaccessible();
}

void Cpu286::interruptReturn()
{
    if (protectedMode() && flag(NT)) {
        const uint16_t link = busRead16(s.tr.base);
        switchTask(link, SwitchKind::Iret);
        return;
    }
    const uint16_t sp = s.regs[SP];
    const uint16_t off = read16(SS, sp);
    const uint16_t selector = read16(SS, uint16_t(sp + 2));
    const uint16_t flags = read16(SS, uint16_t(sp + 4));
    if (!protectedMode()) {
        s.regs[SP] = uint16_t(sp + 6);
        farJump(selector, off);
        popFlags(flags);
        return;
    }
    clocks_ += 14;
    const uint16_t code = selector & 0xFFFC;
    const int rpl = selector & 3;
    if (!code)
        gp();
    Descriptor d = descriptor(selector, 13);
    if (rpl < s.cpl || d.isSystem() || !d.isCode() || (d.isConforming() ? d.dpl() > rpl : d.dpl() != rpl))
        gp(code);
    if (!d.present())
        faultCode(11, code);
    if (rpl == s.cpl) {
        s.regs[SP] = uint16_t(sp + 6);
        popFlags(flags);
        loadCode(selector, d, rpl, off);
        return;
    }
    clocks_ += 24;
    const uint16_t newSp = read16(SS, uint16_t(sp + 6));
    const uint16_t newSs = read16(SS, uint16_t(sp + 8));
    popFlags(flags);  // judged by the level being left
    loadStack(newSs, rpl, 13);
    s.regs[SP] = newSp;
    loadCode(selector, d, rpl, off);
    dropInaccessible();
}

// ---------------------------------------------------------------------------
// Task switching
// ---------------------------------------------------------------------------

void Cpu286::switchTask(uint16_t selector, SwitchKind kind, uint16_t ext)
{
    clocks_ += 160;
    const uint16_t code = uint16_t((selector & 0xFFFC) | ext);
    const bool back = kind == SwitchKind::Iret;
    const uint8_t bad = back ? 10 : 13;
    if (!(selector & 0xFFFC) || (selector & 4))
        faultCode(bad, code);
    Descriptor d = descriptor(selector, bad, ext);
    if (!d.isSystem() || d.systemType() != (back ? 3 : 1))
        faultCode(bad, code);
    if (!d.present())
        faultCode(11, code);
    if (d.limit < 43)
        faultCode(10, code);

    // Save the outgoing task.
    const uint32_t old = s.tr.base;
    const uint16_t oldSelector = s.tr.selector;
    busWrite16(old + 14, s.ip);
    busWrite16(old + 16, uint16_t(back ? s.flags & ~NT : s.flags));
    static const int order[8] = {AX, CX, DX, BX, SP, BP, SI, DI};
    for (int i = 0; i < 8; ++i)
        busWrite16(old + 18 + uint32_t(i) * 2, s.regs[order[i]]);
    for (int i = 0; i < 4; ++i)
        busWrite16(old + 34 + uint32_t(i) * 2, s.seg[i].selector);
    if (kind != SwitchKind::Call) {
        const uint32_t at = s.gdt.base + (oldSelector & 0xFFF8) + 5;
        busWrite8(at, uint8_t(busRead8(at) & ~2));
    }

    // Load the incoming one.
    if (kind == SwitchKind::Call)
        busWrite16(d.base, oldSelector);
    if (!back) {
        d.access |= 2;
        busWrite8(d.address + 5, d.access);
    }
    s.tr = makeSegment(selector, d);
    s.msw |= TS;
    s.ip = busRead16(d.base + 14);
    s.flags = uint16_t((busRead16(d.base + 16) & 0x7FD5) | AlwaysSet);
    if (kind == SwitchKind::Call)
        s.flags |= NT;
    for (int i = 0; i < 8; ++i)
        s.regs[order[i]] = busRead16(d.base + 18 + uint32_t(i) * 2);
    uint16_t selectors[4];
    for (int i = 0; i < 4; ++i) {
        selectors[i] = busRead16(d.base + 34 + uint32_t(i) * 2);
        s.seg[i] = {selectors[i], 0, 0, 0};
    }
    const uint16_t ldt = busRead16(d.base + 42);
    s.ldt = {ldt, 0, 0, 0};
    s.cpl = uint8_t(selectors[CS] & 3);

    // From here on faults belong to the new task.
    saved_ = s;
    startIp_ = s.ip;
    auto invalid = [&](uint16_t sel) { faultCode(10, uint16_t((sel & 0xFFFC) | ext)); };

    if (ldt & 0xFFFC) {
        Descriptor l;
        if ((ldt & 4) || !findDescriptor(ldt, l) || !l.isSystem() || l.systemType() != 2 || !l.present())
            invalid(ldt);
        s.ldt = makeSegment(ldt, l);
        saved_.ldt = s.ldt;
    }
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
    for (int reg : {int(DS), int(ES)}) {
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
    saved_ = s;
    if (s.ip > s.seg[CS].limit)
        gp();
}

// ---------------------------------------------------------------------------
// Interrupts and faults
// ---------------------------------------------------------------------------

void Cpu286::interrupt(uint8_t vector, Source source, bool hasCode, uint16_t errorCode)
{
    clocks_ += 23;
    if (!protectedMode()) {
        const unsigned at = unsigned(vector) * 4;
        if (at + 3 > s.idt.limit)
            fault(8);
        const uint16_t off = busRead16(s.idt.base + at);
        const uint16_t selector = busRead16(s.idt.base + at + 2);
        push(s.flags);
        push(s.seg[CS].selector);
        push(s.ip);
        s.flags &= uint16_t(~(IF | TF));
        loadRealSegment(CS, selector);
        s.ip = off;
        return;
    }

    clocks_ += 17;
    const uint16_t ext = source == Source::Software ? 0 : 1;
    const unsigned at = unsigned(vector) * 8;
    const uint16_t gateCode = uint16_t(at | 2 | ext);
    if (at + 7 > s.idt.limit)
        gp(gateCode);
    Descriptor gate;
    gate.limit = busRead16(s.idt.base + at);
    gate.base = busRead16(s.idt.base + at + 2);
    gate.access = uint8_t(busRead16(s.idt.base + at + 4) >> 8);
    const int type = gate.access & 0x1F;
    if (type < 5 || type > 7 || (source == Source::Software && gate.dpl() < s.cpl))
        gp(gateCode);
    if (!gate.present())
        faultCode(11, gateCode);

    if (type == 5) {
        switchTask(gate.selector(), SwitchKind::Call, ext);
        if (hasCode)
            push(errorCode);
        return;
    }

    const uint16_t target = gate.selector(), code = uint16_t((target & 0xFFFC) | ext);
    if (!(target & 0xFFFC))
        gp(ext);
    Descriptor c = descriptor(target, 13, ext);
    if (c.isSystem() || !c.isCode() || c.dpl() > s.cpl)
        gp(code);
    if (!c.present())
        faultCode(11, code);

    const uint16_t oldFlags = s.flags, oldCs = s.seg[CS].selector, oldIp = s.ip;
    int level = s.cpl;
    if (!c.isConforming() && c.dpl() < s.cpl) {
        clocks_ += 38;
        level = c.dpl();
        const uint16_t oldSs = s.seg[SS].selector, oldSp = s.regs[SP];
        uint16_t ss = 0, sp = 0;
        privilegedStack(level, ss, sp, ext);
        loadStack(ss, level, 10, ext);
        s.regs[SP] = sp;
        push(oldSs);
        push(oldSp);
    }
    push(oldFlags);
    push(oldCs);
    push(oldIp);
    if (hasCode)
        push(errorCode);
    s.flags &= uint16_t(~(TF | NT));
    if (type == 6)
        s.flags &= uint16_t(~IF);
    loadCode(target, c, level, gate.offset());
}

// Reports a fault, escalating to a double fault and then to shutdown.
void Cpu286::deliver(Fault f)
{
    auto contributory = [](uint8_t v) { return v == 0 || (v >= 10 && v <= 13); };
    saved_ = s;
    for (;;) {
        try {
            interrupt(f.vector, Source::Fault, f.hasCode, f.code);
            return;
        } catch (const Fault &next) {
            s = saved_;
            if (f.vector == 8) {
                shutdown_ = true;
                return;
            }
            if (next.vector == 8 || (contributory(f.vector) && contributory(next.vector)))
                f = {8, protectedMode(), 0};
            else
                f = next;
        }
    }
}

// ---------------------------------------------------------------------------
// Execution
// ---------------------------------------------------------------------------

int Cpu286::finishTiming()
{
    const int waits = busCycles_ * waitStates_;
    // The bus also has to bring in the code, a word at a time.
    const int bus = (busCycles_ + (length_ + 1) / 2) * (2 + waitStates_);
    return std::max({clocks_ + waits, bus, 1});
}

int Cpu286::step()
{
    clocks_ = busCycles_ = length_ = 0;
    if (shutdown_)
        return 4;

    saved_ = s;
    if (!std::exchange(inhibitInterrupts_, false) && flag(IF) && bus_.interruptPending()) {
        halted_ = false;
        inRep_ = false;  // IP already points at the whole string instruction
        const uint8_t vector = bus_.interruptAcknowledge();
        try {
            interrupt(vector, Source::External);
        } catch (const Fault &f) {
            s = saved_;
            deliver(f);
        }
        return finishTiming();
    }
    if (halted_)
        return 4;

    const bool trap = flag(TF);
    const bool continuing = std::exchange(inRep_, false);
    startIp_ = s.ip;
    segOverride_ = -1;
    rep_ = RepNone;
    lock_ = false;
    keepOnFault_ = 0;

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
            case 0xF0: lock_ = true; break;
            case 0xF1: break;  // undocumented; selects STOREALL and is otherwise ignored
            case 0xF2: rep_ = RepNz; break;
            case 0xF3: rep_ = RepZ; break;
            default: prefix = false; break;
            }
            if (!prefix)
                break;
        }
        if (lock_)
            needIopl();
        if (continuing)
            length_ = 0;  // already decoded; only the iteration costs time
        execute(op);
        if (inRep_)
            s.ip = startIp_;
        if (std::exchange(waiting_, false)) {
            // Starts over every few clocks, and interrupts are served in between.
            s.ip = startIp_;
            return finishTiming();
        }
    } catch (const Fault &f) {
        inRep_ = false;
        const uint16_t reported = f.vector == 0 ? s.flags : saved_.flags;
        for (int r = AX; r <= DI; ++r)
            if (keepOnFault_ >> r & 1)
                saved_.regs[r] = s.regs[r];
        s = saved_;
        s.flags = reported;
        s.ip = startIp_;
        deliver(f);
        return finishTiming();
    }

    if (trap && !inhibitInterrupts_) {
        inRep_ = false;
        halted_ = false;
        deliver({1, false, 0});
    }
    return finishTiming();
}

bool Cpu286::coprocessorBusy()
{
    const int busy = fpu_ ? fpu_->busyClocks() : 0;
    waiting_ = busy || heldBusy_;
    if (waiting_)
        clocks_ += busy ? std::min(busy, 16) : 16;
    return waiting_;
}

// ESC: the processor moves the 80287's operands, so they are subject to protection.
void Cpu286::escape(uint8_t op)
{
    decodeModRm();
    if (s.msw & (EM | TS))
        fault(7);
    clocks_ += 3;
    const bool memory = mod_ != 3;
    if (!fpu_) {
        // Nothing asks for the operand.
        if (memory)
            check(s.seg[eaSeg_], eaOff_, 2, false, eaSeg_ == SS);
        if (op == 0xDF && mod_ == 3 && reg_ == 4)
            s.regs[AX] = 0xFFFF;  // FNSTSW AX reads a floating bus
        return;
    }

    const unsigned opcode = unsigned(op & 7) << 8 | unsigned(mod_ << 6 | reg_ << 3 | rm_);
    if (Fpu::synchronizes(opcode) && coprocessorBusy())
        return;
    const Fpu::Operand operand = Fpu::operand(opcode);
    std::array<uint8_t, Fpu::kMaxOperand> data{};
    if (memory) {
        const Segment &g = s.seg[eaSeg_];
        check(g, eaOff_, 2, operand.write, eaSeg_ == SS);
        // Only the first word is checked in time to stop the instruction.
        const unsigned last = eaOff_ + unsigned(std::max(operand.size, 2)) - 1;
        const bool expandDown = (g.access & 0x1C) == 0x14;
        if (last > (expandDown ? 0xFFFFu : g.limit))
            fault(9);
    }
    const uint32_t base = s.seg[eaSeg_].base + eaOff_;
    for (int i = 0; !operand.write && i < operand.size; i += 2) {
        const uint16_t v = busRead16(base + uint32_t(i));
        data[size_t(i)] = uint8_t(v);
        data[size_t(i) + 1] = uint8_t(v >> 8);
    }
    const Fpu::Pointers at{s.seg[CS].selector, startIp_, s.seg[eaSeg_].selector, eaOff_};
    if (fpu_->execute(opcode, data.data(), at) && operand.write)
        for (int i = 0; i < operand.size; i += 2)
            busWrite16(base + uint32_t(i), uint16_t(data[size_t(i)] | data[size_t(i) + 1] << 8));
    if (opcode == 0x7E0)
        s.regs[AX] = fpu_->statusWord();  // FNSTSW AX
}

void Cpu286::aluOp(uint8_t op)
{
    const int kind = op >> 3;
    const bool compare = kind == 7;
    const int form = op & 7;
    if (form < 4)
        decodeModRm();
    const bool mem = form < 4 && mod_ != 3;
    clocks_ += form >= 4 ? 3 : !mem ? 2 : compare && form >= 2 ? 6 : 7;
    switch (form) {
    case 0: {
        const uint8_t r = alu8(kind, getRm8(), reg8(reg_));
        if (!compare) setRm8(r);
        break;
    }
    case 1: {
        const uint16_t r = alu16(kind, getRm16(), s.regs[reg_]);
        if (!compare) setRm16(r);
        break;
    }
    case 2: {
        const uint8_t r = alu8(kind, reg8(reg_), getRm8());
        if (!compare) setReg8(reg_, r);
        break;
    }
    case 3: {
        const uint16_t r = alu16(kind, s.regs[reg_], getRm16());
        if (!compare) s.regs[reg_] = r;
        break;
    }
    case 4: {
        const uint8_t r = alu8(kind, reg8(0), fetch8());
        if (!compare) setReg8(0, r);
        break;
    }
    case 5: {
        const uint16_t r = alu16(kind, s.regs[AX], fetch16());
        if (!compare) s.regs[AX] = r;
        break;
    }
    }
}

// The flags are architecturally undefined; these are the ones the chip leaves.
void Cpu286::divide(uint16_t divisor, bool wide, bool isSigned)
{
    const unsigned mask = wide ? 0xFFFF : 0xFF;
    const uint32_t bits = wide ? uint32_t(s.regs[DX]) << 16 | s.regs[AX] : s.regs[AX];
    clocks_ += (wide ? 22 : 14) + (isSigned ? 3 : 0);
    unsigned quotient = 0, remainder = 0;
    bool carry = false;
    if (!isSigned) {
        const int width = wide ? 16 : 8;
        if ((bits >> width) >= divisor) {
            // The flags are those of the divider's last trial subtraction.
            uint32_t partial = bits >> width;
            for (int i = width - 1; i > 0; --i) {
                if (partial >= divisor)
                    partial -= divisor;
                partial = (partial << 1 | (bits >> i & 1)) & (mask << 1 | 1);
            }
            if (wide) alu16(5, uint16_t(partial), divisor);
            else alu8(5, uint8_t(partial), uint8_t(divisor));
            fault(0);
        }
        quotient = bits / divisor;
        remainder = bits % divisor;
        carry = !(quotient & 1) || remainder + divisor > mask;
    } else {
        const int64_t n = wide ? int64_t(int32_t(bits)) : int64_t(int16_t(bits));
        const int64_t d = wide ? int64_t(int16_t(divisor)) : int64_t(int8_t(divisor));
        const int64_t limit = wide ? 32768 : 128;
        if (d == 0)
            fault(0);
        int64_t q = n / d, r = n % d;
        if (q >= limit || q < -limit) {
            // A flaw in the microcode lets one range of overflows through.
            const int64_t left = std::abs(n) - (limit * limit + limit * std::abs(d));
            if ((n < 0) == (d < 0) || left < (n < 0 ? 1 : 0) || left >= std::abs(d))
                fault(0);
            q = -limit;
            r = n < 0 ? -left : left;
        }
        quotient = unsigned(q) & mask;
        remainder = unsigned(r) & mask;
        carry = d > 0;
    }
    if (wide) {
        s.regs[AX] = uint16_t(quotient);
        s.regs[DX] = uint16_t(remainder);
        setSzp16(uint16_t(remainder));
    } else {
        s.regs[AX] = uint16_t(remainder << 8 | quotient);
        setSzp8(uint8_t(remainder));
    }
    setFlag(AF, true);
    setFlag(CF, carry);
    setFlag(OF, carry);
}

void Cpu286::group3(bool wide)
{
    decodeModRm();
    const bool mem = mod_ != 3;
    switch (reg_) {
    case 0: case 1:  // TEST (/1 is an undocumented alias)
        clocks_ += mem ? 6 : 3;
        if (wide) {
            const uint16_t v = getRm16();
            alu16(4, v, fetch16());
        } else {
            const uint8_t v = getRm8();
            alu8(4, v, fetch8());
        }
        break;
    case 2:  // NOT
        clocks_ += mem ? 7 : 2;
        if (wide) setRm16(uint16_t(~getRm16()));
        else setRm8(uint8_t(~getRm8()));
        break;
    case 3:  // NEG
        clocks_ += mem ? 7 : 2;
        if (wide) setRm16(alu16(5, 0, getRm16()));
        else setRm8(alu8(5, 0, getRm8()));
        break;
    case 4: case 5: {  // MUL, IMUL
        const bool isSigned = reg_ == 5;
        clocks_ += (wide ? 21 : 13) + (mem ? 3 : 0);
        bool high;
        if (wide) {
            const uint16_t v = getRm16();
            const uint32_t r = isSigned ? uint32_t(int32_t(int16_t(s.regs[AX])) * int16_t(v))
                                        : uint32_t(s.regs[AX]) * v;
            s.regs[AX] = uint16_t(r);
            s.regs[DX] = uint16_t(r >> 16);
            high = isSigned ? int32_t(r) != int16_t(r) : s.regs[DX] != 0;
            setSzp16(s.regs[DX]);
        } else {
            const uint8_t v = getRm8();
            const uint16_t r = isSigned ? uint16_t(int8_t(s.regs[AX]) * int8_t(v))
                                        : uint16_t(uint8_t(s.regs[AX]) * v);
            s.regs[AX] = r;
            high = isSigned ? int16_t(r) != int8_t(r) : (r >> 8) != 0;
            setSzp8(uint8_t(r >> 8));
        }
        setFlag(CF, high);
        setFlag(OF, high);
        setFlag(AF, true);
        break;
    }
    case 6: case 7:  // DIV, IDIV
        clocks_ += mem ? 3 : 0;
        divide(wide ? getRm16() : getRm8(), wide, reg_ == 7);
        break;
    }
}

void Cpu286::groupFeFf(bool wide)
{
    decodeModRm();
    const bool mem = mod_ != 3;
    if (!wide && reg_ > 1)
        fault(6);
    switch (reg_) {
    case 0: case 1: {  // INC, DEC: carry is preserved
        clocks_ += mem ? 7 : 2;
        const bool cf = flag(CF);
        const int op = reg_ == 0 ? 0 : 5;
        if (wide) {
            const uint16_t r = alu16(op, getRm16(), 1);
            setFlag(CF, cf);
            setRm16(r);
        } else {
            const uint8_t r = alu8(op, getRm8(), 1);
            setFlag(CF, cf);
            setRm8(r);
        }
        break;
    }
    case 2: {  // CALL near indirect
        clocks_ += mem ? 14 : 10;
        const uint16_t target = getRm16();
        push(s.ip);
        jump(target);
        break;
    }
    case 3: case 5: {  // CALL, JMP far indirect
        needMemory();
        clocks_ += reg_ == 3 ? 19 : 18;
        const uint16_t off = read16(eaSeg_, eaOff_);
        const uint16_t selector = read16(eaSeg_, uint16_t(eaOff_ + 2));
        if (reg_ == 3) farCall(selector, off);
        else farJump(selector, off);
        break;
    }
    case 4:  // JMP near indirect
        clocks_ += mem ? 14 : 10;
        jump(getRm16());
        break;
    case 6:  // PUSH
        clocks_ += mem ? 5 : 3;
        push(getRm16());
        break;
    case 7:
        fault(6);
    }
}

// Runs one iteration; step() re-enters while inRep_ is set so that interrupts
// and devices are serviced between iterations.
void Cpu286::stringOp(uint8_t op)
{
    const bool wide = op & 1;
    const uint16_t delta = uint16_t(flag(DF) ? (wide ? -2 : -1) : (wide ? 2 : 1));
    const bool repeating = rep_ != RepNone;
    uint16_t &si = s.regs[SI], &di = s.regs[DI];

    if (repeating) {
        if (length_)
            clocks_ += 5;
        if (s.regs[CX] == 0)
            return;
    }

    // The index registers and CX move as each access is issued, so a fault
    // leaves them already advanced. The privilege for ports is checked before that.
    if ((op & 0xFC) == 0x6C)
        needIopl();
    keepOnFault_ = 1u << SI | 1u << DI | 1u << CX;
    const uint16_t count = s.regs[CX];
    auto counted = [&](int by) { if (repeating) s.regs[CX] = uint16_t(count - by); };
    auto source = [&] { counted(1); return std::exchange(si, uint16_t(si + delta)); };
    auto target = [&] { counted(1); return std::exchange(di, uint16_t(di + delta)); };
    auto destination = [&] { counted(2); return std::exchange(di, uint16_t(di + delta)); };
    auto compared = [&] { return std::exchange(di, uint16_t(di + delta)); };
    bool compares = false;
    switch (op & 0xFE) {
    case 0x6C: {  // INS
        clocks_ += repeating ? 4 : 5;
        const uint16_t to = destination();
        check(s.seg[ES], to, wide ? 2 : 1, true, false);
        if (wide) write16(ES, to, in16(s.regs[DX]));
        else write8(ES, to, in8(s.regs[DX]));
        break;
    }
    case 0x6E:  // OUTS
        clocks_ += repeating ? 4 : 5;
        if (wide) out16(s.regs[DX], read16(dataSeg(), source()));
        else out8(s.regs[DX], read8(dataSeg(), source()));
        break;
    case 0xA4:  // MOVS
        clocks_ += repeating ? 4 : 5;
        if (wide) {
            const uint16_t v = read16(dataSeg(), source());
            write16(ES, destination(), v);
        } else {
            const uint8_t v = read8(dataSeg(), source());
            write8(ES, destination(), v);
        }
        break;
    case 0xA6:  // CMPS reads its second operand first
        clocks_ += repeating ? 9 : 8;
        if (wide) {
            const uint16_t b = read16(ES, compared());
            alu16(7, read16(dataSeg(), source()), b);
        } else {
            const uint8_t b = read8(ES, compared());
            alu8(7, read8(dataSeg(), source()), b);
        }
        compares = true;
        break;
    case 0xAA:  // STOS
        clocks_ += 3;
        if (wide) write16(ES, destination(), s.regs[AX]);
        else write8(ES, destination(), uint8_t(s.regs[AX]));
        break;
    case 0xAC:  // LODS
        clocks_ += repeating ? 4 : 5;
        if (wide) s.regs[AX] = read16(dataSeg(), source());
        else setReg8(0, read8(dataSeg(), source()));
        break;
    case 0xAE:  // SCAS
        clocks_ += repeating ? 8 : 7;
        if (wide) alu16(7, s.regs[AX], read16(ES, target()));
        else alu8(7, uint8_t(s.regs[AX]), read8(ES, target()));
        compares = true;
        break;
    }

    if (repeating) {
        s.regs[CX] = uint16_t(count - 1);
        inRep_ = s.regs[CX] != 0 && !(compares && flag(ZF) != (rep_ == RepZ));
    }
}

void Cpu286::enter()
{
    const uint16_t size = fetch16();
    const int level = fetch8() & 0x1F;
    clocks_ += level == 0 ? 11 : level == 1 ? 15 : 12 + 4 * level;
    push(s.regs[BP]);
    const uint16_t frame = s.regs[SP];
    if (level) {
        for (int i = 1; i < level; ++i) {
            s.regs[BP] -= 2;
            push(read16(SS, s.regs[BP]));
        }
        push(frame);
    }
    s.regs[BP] = frame;
    s.regs[SP] -= size;
}

void Cpu286::loadAll()
{
    needCpl0();
    clocks_ += 195;
    auto word = [this](uint32_t at) { return busRead16(0x800 + at); };
    auto cache = [&](uint32_t at, uint16_t selector) {
        const uint16_t high = word(at + 2);
        return Segment{selector, word(at) | uint32_t(high & 0xFF) << 16, word(at + 4), uint8_t(high >> 8)};
    };
    const uint16_t pe = s.msw & PE;  // LOADALL cannot leave protected mode
    s.msw = uint16_t(word(0x06) | 0xFFF0 | pe);
    s.flags = uint16_t((word(0x18) & 0x7FD5) | AlwaysSet);
    s.ip = word(0x1A);
    static const int order[8] = {DI, SI, BP, SP, BX, DX, CX, AX};
    for (uint32_t i = 0; i < 8; ++i)
        s.regs[order[i]] = word(0x26 + i * 2);
    s.seg[ES] = cache(0x36, word(0x24));
    s.seg[CS] = cache(0x3C, word(0x22));
    s.seg[SS] = cache(0x42, word(0x20));
    s.seg[DS] = cache(0x48, word(0x1E));
    const Segment gdt = cache(0x4E, 0), idt = cache(0x5A, 0);
    s.gdt = {gdt.base, gdt.limit};
    s.idt = {idt.base, idt.limit};
    s.ldt = cache(0x54, word(0x1C));
    s.tr = cache(0x60, word(0x16));
    s.cpl = protectedMode() ? (s.seg[SS].access >> 5) & 3 : 0;
}

void Cpu286::execute0F()
{
    const uint8_t op = fetch8();
    switch (op) {
    case 0x00: {
        decodeModRm();
        if (!protectedMode() || reg_ > 5)
            fault(6);
        clocks_ += mod_ == 3 ? 2 : 3;
        switch (reg_) {
        case 0: setRm16(s.ldt.selector); break;  // SLDT
        case 1: setRm16(s.tr.selector); break;   // STR
        case 2: needCpl0(); clocks_ += 15; loadLdt(getRm16()); break;
        case 3: needCpl0(); clocks_ += 15; loadTaskRegister(getRm16()); break;
        case 4: case 5: {  // VERR, VERW
            clocks_ += 12;
            const uint16_t selector = getRm16();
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
    case 0x01: {
        decodeModRm();
        switch (reg_) {
        case 0: case 1: {  // SGDT, SIDT
            needMemory();
            clocks_ += 11;
            const Table &t = reg_ == 0 ? s.gdt : s.idt;
            write16(eaSeg_, eaOff_, t.limit);
            write16(eaSeg_, uint16_t(eaOff_ + 2), uint16_t(t.base));
            write16(eaSeg_, uint16_t(eaOff_ + 4), uint16_t(0xFF00 | t.base >> 16));
            break;
        }
        case 2: case 3: {  // LGDT, LIDT
            needMemory();
            needCpl0();
            clocks_ += 11;
            Table t;
            t.limit = read16(eaSeg_, eaOff_);
            t.base = read16(eaSeg_, uint16_t(eaOff_ + 2));
            t.base |= uint32_t(read16(eaSeg_, uint16_t(eaOff_ + 4)) & 0xFF) << 16;
            (reg_ == 2 ? s.gdt : s.idt) = t;
            break;
        }
        case 4: clocks_ += mod_ == 3 ? 2 : 3; setRm16(s.msw); break;  // SMSW
        case 6: {  // LMSW: can set PE but not clear it
            needCpl0();
            clocks_ += mod_ == 3 ? 3 : 6;
            const uint16_t v = getRm16();
            s.msw = uint16_t((s.msw & ~0xE) | (v & 0xF));
            break;
        }
        default: fault(6);
        }
        break;
    }
    case 0x02: case 0x03: {  // LAR, LSL
        decodeModRm();
        if (!protectedMode())
            fault(6);
        clocks_ += mod_ == 3 ? 14 : 16;
        const uint16_t selector = getRm16();
        Descriptor d;
        bool ok = (selector & 0xFFFC) && findDescriptor(selector, d);
        if (ok && d.isSystem()) {
            const int type = d.systemType();
            ok = op == 0x02 ? type >= 1 && type <= 5 : type >= 1 && type <= 3;
        }
        if (ok && !(!d.isSystem() && d.isCode() && d.isConforming()))
            ok = d.dpl() >= std::max<int>(s.cpl, selector & 3);
        setFlag(ZF, ok);
        if (ok)
            s.regs[reg_] = op == 0x02 ? uint16_t(d.access << 8) : d.limit;
        break;
    }
    case 0x05: loadAll(); break;
    case 0x06: needCpl0(); clocks_ += 2; s.msw &= uint16_t(~TS); break;  // CLTS
    default: fault(6);
    }
}

void Cpu286::execute(uint8_t op)
{
    if (op < 0x40 && (op & 7) < 6) {
        aluOp(op);
        return;
    }

    switch (op) {
    case 0x06: case 0x0E: case 0x16: case 0x1E:  // PUSH sreg
        clocks_ += 3;
        push(s.seg[op >> 3].selector);
        break;
    case 0x07: case 0x17: case 0x1F: {  // POP sreg
        clocks_ += 5;
        const uint16_t v = pop();
        loadSegment(op >> 3, v);
        inhibitInterrupts_ = op == 0x17;
        break;
    }
    case 0x0F: execute0F(); break;

    case 0x27: case 0x2F: {  // DAA, DAS
        clocks_ += 3;
        const uint8_t old = reg8(0);
        const bool sub = op == 0x2F;
        const bool low = (old & 0x0F) > 9 || flag(AF);
        const bool high = old > 0x99 || flag(CF);
        const uint8_t r = alu8(sub ? 5 : 0, old, uint8_t((low ? 0x06 : 0) | (high ? 0x60 : 0)));
        setFlag(AF, low);
        setFlag(CF, high || (sub && low && old < 6));
        setReg8(0, r);
        break;
    }
    case 0x37: case 0x3F: {  // AAA, AAS
        clocks_ += 3;
        const bool adjust = (reg8(0) & 0x0F) > 9 || flag(AF);
        const bool sub = op == 0x3F;
        const uint16_t old = s.regs[AX];
        const int by = adjust ? 0x106 : 0;  // a carry out of AL reaches AH
        s.regs[AX] = uint16_t((sub ? old - by : old + by) & 0xFF0F);
        alu8(sub ? 5 : 0, uint8_t(old), uint8_t(by));
        setFlag(AF, adjust);
        setFlag(CF, adjust);
        break;
    }

    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
        clocks_ += 2;
        const bool cf = flag(CF);
        s.regs[op & 7] = alu16(op & 8 ? 5 : 0, s.regs[op & 7], 1);
        setFlag(CF, cf);
        break;
    }
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        clocks_ += 3;
        push(s.regs[op & 7]);
        break;
    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        clocks_ += 5;
        s.regs[op & 7] = pop();
        break;
    case 0x60: {  // PUSHA
        clocks_ += 17;
        const uint16_t sp = s.regs[SP];
        for (int r = AX; r <= DI; ++r)
            push(r == SP ? sp : s.regs[r]);
        break;
    }
    case 0x61:  // POPA
        clocks_ += 19;
        for (int r = DI; r >= AX; --r) {
            const uint16_t v = pop();
            if (r != SP)
                s.regs[r] = v;
        }
        break;
    case 0x62: {  // BOUND
        decodeModRm();
        needMemory();
        clocks_ += 13;
        const int16_t v = int16_t(s.regs[reg_]);
        const int16_t low = int16_t(read16(eaSeg_, eaOff_));
        const int16_t high = int16_t(read16(eaSeg_, uint16_t(eaOff_ + 2)));
        if (v < low || v > high)
            fault(5);
        break;
    }
    case 0x63: {  // ARPL
        decodeModRm();
        if (!protectedMode())
            fault(6);
        clocks_ += mod_ == 3 ? 10 : 11;
        const uint16_t v = getRm16();
        const bool raise = (v & 3) < (s.regs[reg_] & 3);
        setFlag(ZF, raise);
        if (raise)
            setRm16(uint16_t((v & ~3) | (s.regs[reg_] & 3)));
        break;
    }
    case 0x68: clocks_ += 3; push(fetch16()); break;
    case 0x6A: clocks_ += 3; push(uint16_t(int8_t(fetch8()))); break;
    case 0x69: case 0x6B: {  // IMUL reg, rm, immediate
        decodeModRm();
        clocks_ += mod_ == 3 ? 21 : 24;
        const int32_t a = int16_t(getRm16());
        const int32_t b = op == 0x69 ? int16_t(fetch16()) : int8_t(fetch8());
        const int32_t r = a * b;
        s.regs[reg_] = uint16_t(r);
        setSzp16(uint16_t(uint32_t(r) >> 16));
        setFlag(CF, r != int16_t(r));
        setFlag(OF, r != int16_t(r));
        setFlag(AF, true);
        break;
    }
    case 0x6C: case 0x6D: case 0x6E: case 0x6F:
        stringOp(op);
        break;

    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        const int8_t rel = int8_t(fetch8());
        const bool taken = condition(op & 0x0F);
        clocks_ += taken ? 9 : 3;
        if (taken)
            jump(uint16_t(s.ip + rel));
        break;
    }

    case 0x80: case 0x82: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : reg_ == 7 ? 6 : 7;
        const uint8_t a = getRm8();
        const uint8_t r = alu8(reg_, a, fetch8());
        if (reg_ != 7) setRm8(r);
        break;
    }
    case 0x81: case 0x83: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : reg_ == 7 ? 6 : 7;
        const uint16_t a = getRm16();
        const uint16_t b = op == 0x81 ? fetch16() : uint16_t(int8_t(fetch8()));
        const uint16_t r = alu16(reg_, a, b);
        if (reg_ != 7) setRm16(r);
        break;
    }
    case 0x84:
        decodeModRm();
        clocks_ += mod_ == 3 ? 2 : 6;
        alu8(4, getRm8(), reg8(reg_));
        break;
    case 0x85:
        decodeModRm();
        clocks_ += mod_ == 3 ? 2 : 6;
        alu16(4, getRm16(), s.regs[reg_]);
        break;
    case 0x86: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : 5;
        const uint8_t v = getRm8();
        setRm8(reg8(reg_));
        setReg8(reg_, v);
        break;
    }
    case 0x87: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : 5;
        const uint16_t v = getRm16();
        setRm16(s.regs[reg_]);
        s.regs[reg_] = v;
        break;
    }
    case 0x88: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 3; setRm8(reg8(reg_)); break;
    case 0x89: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 3; setRm16(s.regs[reg_]); break;
    case 0x8A: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 5; setReg8(reg_, getRm8()); break;
    case 0x8B: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 5; s.regs[reg_] = getRm16(); break;
    case 0x8C:
        decodeModRm();
        if (reg_ > 3)
            fault(6);
        clocks_ += mod_ == 3 ? 2 : 3;
        setRm16(s.seg[reg_].selector);
        break;
    case 0x8D: decodeModRm(); needMemory(); clocks_ += 3; s.regs[reg_] = eaOff_; break;
    case 0x8E:
        decodeModRm();
        if (reg_ > 3 || reg_ == CS)
            fault(6);
        clocks_ += mod_ == 3 ? 2 : 5;
        loadSegment(reg_, getRm16());
        inhibitInterrupts_ = reg_ == SS;
        break;
    case 0x8F: {
        decodeModRm();
        if (reg_)
            fault(6);
        clocks_ += 5;
        const uint16_t v = pop();
        keepOnFault_ = 1u << SP;
        setRm16(v);
        break;
    }

    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
        clocks_ += 3;
        std::swap(s.regs[AX], s.regs[op & 7]);
        break;
    case 0x98: clocks_ += 2; s.regs[AX] = uint16_t(int8_t(s.regs[AX])); break;
    case 0x99: clocks_ += 2; s.regs[DX] = s.regs[AX] & 0x8000 ? 0xFFFF : 0; break;
    case 0x9A: {
        clocks_ += 15;
        const uint16_t off = fetch16();
        farCall(fetch16(), off);
        break;
    }
    case 0x9B:  // WAIT
        if ((s.msw & (MP | TS)) == (MP | TS))
            fault(7);
        clocks_ += 3;
        coprocessorBusy();
        break;
    case 0x9C: clocks_ += 3; push(s.flags); break;
    case 0x9D: clocks_ += 5; popFlags(pop()); break;
    case 0x9E: clocks_ += 2; s.flags = uint16_t((s.flags & 0xFF2A) | (reg8(4) & 0xD5)); break;
    case 0x9F: clocks_ += 2; setReg8(4, uint8_t(s.flags)); break;

    case 0xA0: clocks_ += 5; setReg8(0, read8(dataSeg(), fetch16())); break;
    case 0xA1: clocks_ += 5; s.regs[AX] = read16(dataSeg(), fetch16()); break;
    case 0xA2: clocks_ += 3; write8(dataSeg(), fetch16(), reg8(0)); break;
    case 0xA3: clocks_ += 3; write16(dataSeg(), fetch16(), s.regs[AX]); break;
    case 0xA4: case 0xA5: case 0xA6: case 0xA7:
    case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
        stringOp(op);
        break;
    case 0xA8: clocks_ += 3; alu8(4, reg8(0), fetch8()); break;
    case 0xA9: clocks_ += 3; alu16(4, s.regs[AX], fetch16()); break;

    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        clocks_ += 2;
        setReg8(op & 7, fetch8());
        break;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        clocks_ += 2;
        s.regs[op & 7] = fetch16();
        break;

    case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: {
        const bool wide = op & 1;
        decodeModRm();
        const unsigned v = wide ? getRm16() : getRm8();
        const unsigned count = op < 0xD0 ? fetch8() : op < 0xD2 ? 1 : reg8(1);
        if (op == 0xD0 || op == 0xD1)
            clocks_ += mod_ == 3 ? 2 : 7;
        else
            clocks_ += (mod_ == 3 ? 5 : 8) + int(count & 0x1F);
        const uint16_t r = shift(reg_, uint16_t(v), count, wide);
        if (wide) setRm16(r);
        else setRm8(uint8_t(r));
        break;
    }
    case 0xC2: {
        clocks_ += 13;
        const uint16_t n = fetch16();
        const uint16_t target = pop();
        s.regs[SP] += n;
        jump(target);
        break;
    }
    case 0xC3: clocks_ += 13; jump(pop()); break;
    case 0xC4: case 0xC5: {
        decodeModRm();
        needMemory();
        clocks_ += 7;
        const uint16_t off = read16(eaSeg_, eaOff_);
        loadSegment(op == 0xC4 ? ES : DS, read16(eaSeg_, uint16_t(eaOff_ + 2)));
        s.regs[reg_] = off;
        break;
    }
    case 0xC6: case 0xC7: {
        decodeModRm();
        const uint16_t v = op == 0xC6 ? fetch8() : fetch16();
        if (reg_)
            fault(6);
        clocks_ += mod_ == 3 ? 2 : 3;
        if (op == 0xC6) setRm8(uint8_t(v));
        else setRm16(v);
        break;
    }
    case 0xC8: enter(); break;
    case 0xC9:  // LEAVE
        clocks_ += 5;
        s.regs[SP] = s.regs[BP];
        s.regs[BP] = pop();
        break;
    case 0xCA: clocks_ += 17; farReturn(fetch16()); break;
    case 0xCB: clocks_ += 17; farReturn(0); break;
    case 0xCC: interrupt(3, Source::Software); break;
    case 0xCD: interrupt(fetch8(), Source::Software); break;
    case 0xCE:
        clocks_ += 3;
        if (flag(OF))
            interrupt(4, Source::Software);
        break;
    case 0xCF: clocks_ += 19; interruptReturn(); break;

    case 0xD4: {  // AAM
        clocks_ += 16;
        const uint8_t base = fetch8();
        const uint8_t al = reg8(0);
        if (base == 0) {
            s.flags &= uint16_t(~(CF | OF | AF));
            setSzp8(al >> 1);
            fault(0);
        }
        s.regs[AX] = uint16_t((al / base) << 8 | al % base);
        s.flags &= uint16_t(~(CF | OF | AF));
        setSzp8(al % base);
        break;
    }
    case 0xD5: {  // AAD: the final step is an 8-bit ADD
        clocks_ += 14;
        const uint8_t base = fetch8();
        s.regs[AX] = alu8(0, uint8_t(reg8(4) * base), reg8(0));
        setFlag(OF, flag(CF));
        break;
    }
    case 0xD6: clocks_ += 2; setReg8(0, flag(CF) ? 0xFF : 0); break;  // SALC
    case 0xD7:
        clocks_ += 5;
        setReg8(0, read8(dataSeg(), uint16_t(s.regs[BX] + reg8(0))));
        break;
    case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        escape(op);
        break;

    case 0xE0: case 0xE1: case 0xE2: {  // LOOPNZ, LOOPZ, LOOP
        const int8_t rel = int8_t(fetch8());
        const bool taken = --s.regs[CX] != 0 && (op == 0xE2 || flag(ZF) == (op == 0xE1));
        clocks_ += taken ? 10 : 4;
        if (taken)
            jump(uint16_t(s.ip + rel));
        break;
    }
    case 0xE3: {
        const int8_t rel = int8_t(fetch8());
        clocks_ += s.regs[CX] ? 4 : 10;
        if (!s.regs[CX])
            jump(uint16_t(s.ip + rel));
        break;
    }
    case 0xE4: clocks_ += 5; setReg8(0, in8(fetch8())); break;
    case 0xE5: clocks_ += 5; s.regs[AX] = in16(fetch8()); break;
    case 0xE6: clocks_ += 3; out8(fetch8(), reg8(0)); break;
    case 0xE7: clocks_ += 3; out16(fetch8(), s.regs[AX]); break;
    case 0xE8: {
        clocks_ += 9;
        const uint16_t rel = fetch16();
        push(s.ip);
        jump(uint16_t(s.ip + rel));
        break;
    }
    case 0xE9: {
        clocks_ += 9;
        const uint16_t rel = fetch16();
        jump(uint16_t(s.ip + rel));
        break;
    }
    case 0xEA: {
        clocks_ += 13;
        const uint16_t off = fetch16();
        farJump(fetch16(), off);
        break;
    }
    case 0xEB: {
        clocks_ += 9;
        const int8_t rel = int8_t(fetch8());
        jump(uint16_t(s.ip + rel));
        break;
    }
    case 0xEC: clocks_ += 5; setReg8(0, in8(s.regs[DX])); break;
    case 0xED: clocks_ += 5; s.regs[AX] = in16(s.regs[DX]); break;
    case 0xEE: clocks_ += 3; out8(s.regs[DX], reg8(0)); break;
    case 0xEF: clocks_ += 3; out16(s.regs[DX], s.regs[AX]); break;

    case 0xF4: needCpl0(); clocks_ += 2; halted_ = true; break;
    case 0xF5: clocks_ += 2; s.flags ^= CF; break;
    case 0xF6: group3(false); break;
    case 0xF7: group3(true); break;
    case 0xF8: clocks_ += 2; setFlag(CF, false); break;
    case 0xF9: clocks_ += 2; setFlag(CF, true); break;
    case 0xFA: needIopl(); clocks_ += 3; setFlag(IF, false); break;
    case 0xFB:
        needIopl();
        clocks_ += 2;
        if (!flag(IF)) inhibitInterrupts_ = true;
        setFlag(IF, true);
        break;
    case 0xFC: clocks_ += 2; setFlag(DF, false); break;
    case 0xFD: clocks_ += 2; setFlag(DF, true); break;
    case 0xFE: groupFeFf(false); break;
    case 0xFF: groupFeFf(true); break;
    default: fault(6);  // 64h-67h
    }
}

} // namespace fb

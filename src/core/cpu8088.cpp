#include "cpu8088.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

namespace fb {

namespace {
bool parityEven(uint8_t v)
{
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return !(v & 1);
}
} // namespace

void Cpu8088::reset()
{
    std::fill(std::begin(regs), std::end(regs), uint16_t(0));
    sregs[ES] = sregs[SS] = sregs[DS] = 0;
    sregs[CS] = 0xFFFF;
    ip = 0;
    flags_ = AlwaysSet;
    halted_ = nmi_ = inhibitInterrupts_ = intrSampledEarly_ = inRep_ = waiting_ = false;
    memory_.flush();
    queue_ = 0;
}

// ---------------------------------------------------------------------------
// Bus access
// ---------------------------------------------------------------------------

uint8_t Cpu8088::read8(uint16_t seg, uint16_t off)
{
    ++busBytes_;
    return memory_.read(linear(seg, off));
}

// The 8088 has an 8-bit bus, so every word access costs one extra 4-clock bus
// cycle over the published 8086 timings. Offsets wrap within the segment.
uint16_t Cpu8088::read16(uint16_t seg, uint16_t off)
{
    clocks_ += 4;
    const uint8_t lo = read8(seg, off);
    return uint16_t(lo | read8(seg, uint16_t(off + 1)) << 8);
}

void Cpu8088::write8(uint16_t seg, uint16_t off, uint8_t v)
{
    ++busBytes_;
    memory_.write(linear(seg, off), v);
}

void Cpu8088::write16(uint16_t seg, uint16_t off, uint16_t v)
{
    clocks_ += 4;
    write8(seg, off, uint8_t(v));
    write8(seg, uint16_t(off + 1), uint8_t(v >> 8));
}

uint8_t Cpu8088::in8(uint16_t port)
{
    ++busBytes_;
    return bus_.ioRead(port);
}

void Cpu8088::out8(uint16_t port, uint8_t v)
{
    ++busBytes_;
    // INTR is sampled before the write completes, so an interrupt that this
    // write unmasks is only recognised after the following instruction. The
    // BIOS's interrupt mask test depends on it.
    intrSampledEarly_ = true;
    bus_.ioWrite(port, v);
}

uint8_t Cpu8088::fetch8()
{
    ++codeBytes_;
    return memory_.read(linear(sregs[CS], ip++));
}

uint16_t Cpu8088::fetch16()
{
    const uint8_t lo = fetch8();
    return uint16_t(lo | fetch8() << 8);
}

void Cpu8088::push(uint16_t v)
{
    regs[SP] -= 2;
    write16(sregs[SS], regs[SP], v);
}

uint16_t Cpu8088::pop()
{
    const uint16_t v = read16(sregs[SS], regs[SP]);
    regs[SP] += 2;
    return v;
}

// ---------------------------------------------------------------------------
// Operand decode
// ---------------------------------------------------------------------------

void Cpu8088::setReg8(int r, uint8_t v)
{
    uint16_t &w = regs[r & 3];
    w = uint16_t(r & 4 ? (w & 0x00FF) | v << 8 : (w & 0xFF00) | v);
}

void Cpu8088::decodeModRm()
{
    const uint8_t b = fetch8();
    mod_ = b >> 6;
    reg_ = (b >> 3) & 7;
    rm_ = b & 7;
    if (mod_ == 3)
        return;

    uint16_t off = 0;
    int seg = DS;
    int clocks = 0;
    switch (rm_) {
    case 0: off = uint16_t(regs[BX] + regs[SI]); clocks = 7; break;
    case 1: off = uint16_t(regs[BX] + regs[DI]); clocks = 8; break;
    case 2: off = uint16_t(regs[BP] + regs[SI]); clocks = 8; seg = SS; break;
    case 3: off = uint16_t(regs[BP] + regs[DI]); clocks = 7; seg = SS; break;
    case 4: off = regs[SI]; clocks = 5; break;
    case 5: off = regs[DI]; clocks = 5; break;
    case 6: off = regs[BP]; clocks = 5; seg = SS; break;
    case 7: off = regs[BX]; clocks = 5; break;
    }
    if (mod_ == 0 && rm_ == 6) {
        off = fetch16();
        clocks = 6;
        seg = DS;
    } else if (mod_ == 1) {
        off = uint16_t(off + int8_t(fetch8()));
        clocks += 4;
    } else if (mod_ == 2) {
        off = uint16_t(off + fetch16());
        clocks += 4;
    }
    clocks_ += clocks;
    eaOff_ = off;
    eaSeg_ = sregs[segOverride_ >= 0 ? segOverride_ : seg];
}

uint8_t Cpu8088::getRm8() { return mod_ == 3 ? reg8(rm_) : read8(eaSeg_, eaOff_); }
uint16_t Cpu8088::getRm16() { return mod_ == 3 ? regs[rm_] : read16(eaSeg_, eaOff_); }

void Cpu8088::setRm8(uint8_t v)
{
    if (mod_ == 3)
        setReg8(rm_, v);
    else
        write8(eaSeg_, eaOff_, v);
}

void Cpu8088::setRm16(uint16_t v)
{
    if (mod_ == 3)
        regs[rm_] = v;
    else
        write16(eaSeg_, eaOff_, v);
}

// ---------------------------------------------------------------------------
// ALU
// ---------------------------------------------------------------------------

void Cpu8088::setSzp8(uint8_t v)
{
    setFlag(SF, v & 0x80);
    setFlag(ZF, v == 0);
    setFlag(PF, parityEven(v));
}

void Cpu8088::setSzp16(uint16_t v)
{
    setFlag(SF, v & 0x8000);
    setFlag(ZF, v == 0);
    setFlag(PF, parityEven(uint8_t(v)));
}

// op: 0 ADD, 1 OR, 2 ADC, 3 SBB, 4 AND, 5 SUB, 6 XOR, 7 CMP
uint8_t Cpu8088::alu8(int op, uint8_t a, uint8_t b)
{
    unsigned r = 0;
    const unsigned carry = (op == 2 || op == 3) && flag(CF);
    switch (op) {
    case 0: case 2:
        r = a + b + carry;
        setFlag(OF, (a ^ r) & (b ^ r) & 0x80);
        break;
    case 3: case 5: case 7:
        r = a - b - carry;
        setFlag(OF, (a ^ b) & (a ^ r) & 0x80);
        break;
    case 1: r = a | b; break;
    case 4: r = a & b; break;
    case 6: r = a ^ b; break;
    }
    if (op == 1 || op == 4 || op == 6) {
        flags_ &= uint16_t(~(CF | OF | AF));
    } else {
        setFlag(CF, r & 0x100);
        setFlag(AF, (a ^ b ^ r) & 0x10);
    }
    setSzp8(uint8_t(r));
    return uint8_t(r);
}

uint16_t Cpu8088::alu16(int op, uint16_t a, uint16_t b)
{
    unsigned r = 0;
    const unsigned carry = (op == 2 || op == 3) && flag(CF);
    switch (op) {
    case 0: case 2:
        r = a + b + carry;
        setFlag(OF, (a ^ r) & (b ^ r) & 0x8000);
        break;
    case 3: case 5: case 7:
        r = a - b - carry;
        setFlag(OF, (a ^ b) & (a ^ r) & 0x8000);
        break;
    case 1: r = a | b; break;
    case 4: r = a & b; break;
    case 6: r = a ^ b; break;
    }
    if (op == 1 || op == 4 || op == 6) {
        flags_ &= uint16_t(~(CF | OF | AF));
    } else {
        setFlag(CF, r & 0x10000);
        setFlag(AF, (a ^ b ^ r) & 0x10);
    }
    setSzp16(uint16_t(r));
    return uint16_t(r);
}

// The 8088 does not mask shift counts, so CL = 255 really shifts 255 times.
// op: 0 ROL, 1 ROR, 2 RCL, 3 RCR, 4 SHL, 5 SHR, 6 SETMO (undocumented), 7 SAR
uint8_t Cpu8088::shift8(int op, uint8_t v, unsigned count)
{
    for (; count; --count) {
        const bool msb = v & 0x80, lsb = v & 1, cf = flag(CF);
        switch (op) {
        case 0: v = uint8_t(v << 1 | msb); setFlag(CF, msb); setFlag(OF, bool(v & 0x80) != msb); break;
        case 1: v = uint8_t(v >> 1 | lsb << 7); setFlag(CF, lsb); setFlag(OF, (v ^ v << 1) & 0x80); break;
        case 2: v = uint8_t(v << 1 | cf); setFlag(CF, msb); setFlag(OF, bool(v & 0x80) != msb); break;
        case 3: v = uint8_t(v >> 1 | cf << 7); setFlag(CF, lsb); setFlag(OF, (v ^ v << 1) & 0x80); break;
        case 4:
            v = uint8_t(v << 1);
            setFlag(CF, msb);
            setFlag(OF, bool(v & 0x80) != msb);
            setFlag(AF, v & 0x10);
            setSzp8(v);
            break;
        case 5: v >>= 1; setFlag(CF, lsb); setFlag(OF, msb); setFlag(AF, false); setSzp8(v); break;
        case 6: v = 0xFF; flags_ &= uint16_t(~(CF | OF | AF)); setSzp8(v); break;
        case 7:
            v = uint8_t(v >> 1 | (v & 0x80));
            setFlag(CF, lsb);
            setFlag(OF, false);
            setFlag(AF, false);
            setSzp8(v);
            break;
        }
    }
    return v;
}

uint16_t Cpu8088::shift16(int op, uint16_t v, unsigned count)
{
    for (; count; --count) {
        const bool msb = v & 0x8000, lsb = v & 1, cf = flag(CF);
        switch (op) {
        case 0: v = uint16_t(v << 1 | msb); setFlag(CF, msb); setFlag(OF, bool(v & 0x8000) != msb); break;
        case 1: v = uint16_t(v >> 1 | lsb << 15); setFlag(CF, lsb); setFlag(OF, (v ^ v << 1) & 0x8000); break;
        case 2: v = uint16_t(v << 1 | cf); setFlag(CF, msb); setFlag(OF, bool(v & 0x8000) != msb); break;
        case 3: v = uint16_t(v >> 1 | cf << 15); setFlag(CF, lsb); setFlag(OF, (v ^ v << 1) & 0x8000); break;
        case 4:
            v = uint16_t(v << 1);
            setFlag(CF, msb);
            setFlag(OF, bool(v & 0x8000) != msb);
            setFlag(AF, v & 0x10);
            setSzp16(v);
            break;
        case 5: v >>= 1; setFlag(CF, lsb); setFlag(OF, msb); setFlag(AF, false); setSzp16(v); break;
        case 6: v = 0xFFFF; flags_ &= uint16_t(~(CF | OF | AF)); setSzp16(v); break;
        case 7:
            v = uint16_t(v >> 1 | (v & 0x8000));
            setFlag(CF, lsb);
            setFlag(OF, false);
            setFlag(AF, false);
            setSzp16(v);
            break;
        }
    }
    return v;
}

bool Cpu8088::condition(int cc) const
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

// ---------------------------------------------------------------------------
// Execution
// ---------------------------------------------------------------------------

void Cpu8088::interrupt(uint8_t vector)
{
    clocks_ += 51;
    const uint16_t newIp = read16(0, uint16_t(vector * 4));
    const uint16_t newCs = read16(0, uint16_t(vector * 4 + 2));
    push(flags_);
    flags_ &= uint16_t(~(IF | TF));
    push(sregs[CS]);
    push(ip);
    jumpFar(newCs, newIp);
}

int Cpu8088::finishTiming()
{
    // Opcode bytes not already in the prefetch queue stall the EU for a bus
    // cycle each; clocks in which the EU leaves the bus idle refill the queue.
    const int missing = std::max(0, codeBytes_ - queue_);
    const int idle = std::max(0, clocks_ - busBytes_ * 4);
    const int total = clocks_ + missing * 4;
    if (flushQueue_)
        queue_ = 1;  // published branch timings already include the refetch
    else
        queue_ = std::min(4, std::max(0, queue_ - codeBytes_) + idle / 4);
    return std::max(total, 1);
}

int Cpu8088::step()
{
    clocks_ = busBytes_ = codeBytes_ = 0;
    flushQueue_ = false;

    const bool inhibited = std::exchange(inhibitInterrupts_, false);
    const bool sampledEarly = std::exchange(intrSampledEarly_, false);
    if (!inhibited) {
        const bool takeNmi = nmi_;
        if (takeNmi || (!sampledEarly && flag(IF) && bus_.interruptPending())) {
            halted_ = false;
            if (std::exchange(inRep_, false))
                ip = repResumeIp_;
            uint8_t vector = 2;
            if (takeNmi)
                nmi_ = false;
            else {
                vector = bus_.interruptAcknowledge();
                clocks_ += 10;
            }
            interrupt(vector);
            return finishTiming();
        }
    }
    if (halted_)
        return 4;

    const bool trap = flag(TF);
    const bool continuing = std::exchange(inRep_, false);
    const uint16_t startIp = ip;
    uint16_t lastPrefixIp = ip;
    segOverride_ = -1;
    rep_ = RepNone;

    uint8_t op;
    for (;;) {
        const uint16_t at = ip;
        opcodeIp_ = at;
        op = fetch8();
        bool prefix = true;
        switch (op) {
        case 0x26: segOverride_ = ES; break;
        case 0x2E: segOverride_ = CS; break;
        case 0x36: segOverride_ = SS; break;
        case 0x3E: segOverride_ = DS; break;
        case 0xF0: case 0xF1: break;  // LOCK (F1 is an alias)
        case 0xF2: rep_ = RepNz; break;
        case 0xF3: rep_ = RepZ; break;
        default: prefix = false; break;
        }
        if (!prefix)
            break;
        clocks_ += 2;
        lastPrefixIp = at;
    }
    if (continuing)
        clocks_ = codeBytes_ = 0;  // already decoded; only the iteration costs time

    execute(op);

    if (std::exchange(waiting_, false)) {
        // Sampled again every few clocks, and interrupts are served in between.
        ip = startIp;
        return finishTiming();
    }
    if (inRep_) {
        // Silicon quirk: an interrupted REP resumes at the *last* prefix only.
        repResumeIp_ = lastPrefixIp;
        ip = startIp;
    }
    if (trap && !inhibitInterrupts_) {
        if (std::exchange(inRep_, false))
            ip = repResumeIp_;
        interrupt(1);
    }
    return finishTiming();
}

// ESC: the processor works out the operand's address and reads the first word,
// which tells the 8087 where to find or put the rest.
void Cpu8088::escape(uint8_t op)
{
    decodeModRm();
    clocks_ += mod_ == 3 ? 2 : 8;
    if (!fpu_) {
        if (mod_ != 3) read16(eaSeg_, eaOff_);
        return;
    }
    const unsigned opcode = unsigned(op & 7) << 8 | unsigned(mod_ << 6 | reg_ << 3 | rm_);
    if (Fpu::synchronizes(opcode) && fpu_->busyClocks()) {
        // Assemblers put a WAIT before each instruction because the 8087 cannot
        // take two at once. Code without one is held up here instead of failing.
        clocks_ = std::min(fpu_->busyClocks(), 16);
        waiting_ = true;
        return;
    }
    const Fpu::Operand operand = Fpu::operand(opcode);
    const Fpu::Pointers at{sregs[CS], opcodeIp_, eaSeg_, eaOff_};
    std::array<uint8_t, Fpu::kMaxOperand> data{};
    // The 8087 counts up a 20-bit address, so operands do not wrap within the segment.
    const uint32_t first = linear(eaSeg_, eaOff_);
    if (mod_ != 3) {
        if (operand.write || !operand.size)
            read16(eaSeg_, eaOff_);
        else
            clocks_ += 4 * operand.size / 2;  // the 8-bit bus again
    }
    for (int i = 0; !operand.write && i < operand.size; ++i) {
        ++busBytes_;
        data[size_t(i)] = bus_.memRead((first + uint32_t(i)) & 0xFFFFF);
    }
    const bool store = fpu_->execute(opcode, data.data(), at);
    if (!operand.write || !store)
        return;
    clocks_ += 4 * operand.size / 2;
    for (int i = 0; i < operand.size; ++i) {
        ++busBytes_;
        bus_.memWrite((first + uint32_t(i)) & 0xFFFFF, data[size_t(i)]);
    }
}

void Cpu8088::aluOp(uint8_t op)
{
    const int kind = op >> 3;
    switch (op & 7) {
    case 0: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : kind == 7 ? 9 : 16;
        const uint8_t r = alu8(kind, getRm8(), reg8(reg_));
        if (kind != 7) setRm8(r);
        break;
    }
    case 1: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : kind == 7 ? 9 : 16;
        const uint16_t r = alu16(kind, getRm16(), regs[reg_]);
        if (kind != 7) setRm16(r);
        break;
    }
    case 2: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : 9;
        const uint8_t r = alu8(kind, reg8(reg_), getRm8());
        if (kind != 7) setReg8(reg_, r);
        break;
    }
    case 3: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : 9;
        const uint16_t r = alu16(kind, regs[reg_], getRm16());
        if (kind != 7) regs[reg_] = r;
        break;
    }
    case 4: {
        clocks_ += 4;
        const uint8_t r = alu8(kind, reg8(0), fetch8());
        if (kind != 7) setReg8(0, r);
        break;
    }
    case 5: {
        clocks_ += 4;
        const uint16_t r = alu16(kind, regs[AX], fetch16());
        if (kind != 7) regs[AX] = r;
        break;
    }
    }
}

void Cpu8088::divide8(uint8_t divisor, bool isSigned)
{
    const uint16_t num = regs[AX];
    if (!isSigned) {
        if (divisor == 0 || num / divisor > 0xFF) {
            clocks_ += 16;  // the microcode detects overflow before dividing
            interrupt(0);
            return;
        }
        clocks_ += 80;
        regs[AX] = uint16_t((num % divisor) << 8 | (num / divisor));
        return;
    }
    const int n = int16_t(num), d = int8_t(divisor);
    // The 8088 microcode rejects a quotient of -128 as well as real overflows.
    if (d == 0 || n / d > 127 || n / d < -127) {
        clocks_ += 40;
        interrupt(0);
        return;
    }
    clocks_ += 101;
    int q = n / d;
    if (rep_ != RepNone)
        q = -q;  // a REP prefix flips the microcode's sign flag
    regs[AX] = uint16_t(uint8_t(n % d) << 8 | uint8_t(q));
}

void Cpu8088::divide16(uint16_t divisor, bool isSigned)
{
    const uint32_t num = uint32_t(regs[DX]) << 16 | regs[AX];
    if (!isSigned) {
        if (divisor == 0 || num / divisor > 0xFFFF) {
            clocks_ += 16;
            interrupt(0);
            return;
        }
        clocks_ += 144;
        regs[AX] = uint16_t(num / divisor);
        regs[DX] = uint16_t(num % divisor);
        return;
    }
    const int64_t n = int32_t(num), d = int16_t(divisor);
    if (d == 0 || n / d > 32767 || n / d < -32767) {
        clocks_ += 40;
        interrupt(0);
        return;
    }
    clocks_ += 165;
    int64_t q = n / d;
    if (rep_ != RepNone)
        q = -q;
    regs[AX] = uint16_t(q);
    regs[DX] = uint16_t(n % d);
}

void Cpu8088::group3(bool wide)
{
    decodeModRm();
    const bool mem = mod_ != 3;
    switch (reg_) {
    case 0: case 1:  // TEST (/1 is an undocumented alias)
        clocks_ += mem ? 11 : 5;
        if (wide) {
            const uint16_t v = getRm16();
            alu16(4, v, fetch16());
        } else {
            const uint8_t v = getRm8();
            alu8(4, v, fetch8());
        }
        break;
    case 2:  // NOT
        clocks_ += mem ? 16 : 3;
        if (wide) setRm16(uint16_t(~getRm16()));
        else setRm8(uint8_t(~getRm8()));
        break;
    case 3:  // NEG
        clocks_ += mem ? 16 : 3;
        if (wide) setRm16(alu16(5, 0, getRm16()));
        else setRm8(alu8(5, 0, getRm8()));
        break;
    case 4: case 5: {  // MUL, IMUL
        const bool isSigned = reg_ == 5;
        clocks_ += mem ? 6 : 0;
        bool high;
        if (wide) {
            clocks_ += isSigned ? 141 : 126;
            const uint16_t v = getRm16();
            uint32_t r = isSigned ? uint32_t(int32_t(int16_t(regs[AX])) * int16_t(v))
                                  : uint32_t(regs[AX]) * v;
            if (rep_ != RepNone)
                r = 0u - r;
            regs[AX] = uint16_t(r);
            regs[DX] = uint16_t(r >> 16);
            high = isSigned ? int32_t(r) != int16_t(r) : regs[DX] != 0;
            setSzp16(regs[DX]);
        } else {
            clocks_ += isSigned ? 89 : 74;
            const uint8_t v = getRm8();
            uint16_t r = isSigned ? uint16_t(int8_t(regs[AX]) * int8_t(v))
                                  : uint16_t(uint8_t(regs[AX]) * v);
            if (rep_ != RepNone)
                r = uint16_t(0 - r);
            regs[AX] = r;
            high = isSigned ? int16_t(r) != int8_t(r) : (r >> 8) != 0;
            setSzp8(uint8_t(r >> 8));
        }
        setFlag(CF, high);
        setFlag(OF, high);
        setFlag(AF, false);
        break;
    }
    case 6: case 7:  // DIV, IDIV
        clocks_ += mem ? 6 : 0;
        if (wide) divide16(getRm16(), reg_ == 7);
        else divide8(getRm8(), reg_ == 7);
        break;
    }
}

void Cpu8088::groupFeFf(bool wide)
{
    decodeModRm();
    const bool mem = mod_ != 3;
    switch (reg_) {
    case 0: case 1: {  // INC, DEC: carry is preserved
        clocks_ += mem ? 15 : wide ? 2 : 3;
        const bool cf = flag(CF);
        const int op = reg_ == 0 ? 0 : 5;
        if (wide) setRm16(alu16(op, getRm16(), 1));
        else setRm8(alu8(op, getRm8(), 1));
        setFlag(CF, cf);
        break;
    }
    case 2: {  // CALL near indirect
        clocks_ += mem ? 13 : 12;
        const uint16_t target = getRm16();
        push(ip);
        jump(target);
        break;
    }
    case 3: {  // CALL far indirect
        clocks_ += 29;
        const uint16_t off = read16(eaSeg_, eaOff_);
        const uint16_t seg = read16(eaSeg_, uint16_t(eaOff_ + 2));
        push(sregs[CS]);
        push(ip);
        jumpFar(seg, off);
        break;
    }
    case 4:  // JMP near indirect
        clocks_ += mem ? 14 : 11;
        jump(getRm16());
        break;
    case 5: {  // JMP far indirect
        clocks_ += 16;
        const uint16_t off = read16(eaSeg_, eaOff_);
        jumpFar(read16(eaSeg_, uint16_t(eaOff_ + 2)), off);
        break;
    }
    case 6: case 7:  // PUSH
        clocks_ += mem ? 16 : 11;
        if (mod_ == 3 && rm_ == SP) {
            push(uint16_t(regs[SP] - 2));  // 8088 pushes the decremented SP
        } else {
            push(getRm16());
        }
        break;
    }
}

// Runs one iteration; step() re-enters while inRep_ is set so that interrupts
// and devices are serviced between iterations.
void Cpu8088::stringOp(uint8_t op)
{
    const bool wide = op & 1;
    const uint16_t delta = uint16_t(flag(DF) ? (wide ? -2 : -1) : (wide ? 2 : 1));
    const int kind = op & 0xFE;
    const bool repeating = rep_ != RepNone;

    if (repeating) {
        if (codeBytes_)
            clocks_ += 9;
        if (regs[CX] == 0)
            return;
    }

    bool compares = false;
    switch (kind) {
    case 0xA4:  // MOVS
        clocks_ += repeating ? 17 : 18;
        if (wide) write16(sregs[ES], regs[DI], read16(dataSeg(), regs[SI]));
        else write8(sregs[ES], regs[DI], read8(dataSeg(), regs[SI]));
        regs[SI] += delta;
        regs[DI] += delta;
        break;
    case 0xA6:  // CMPS
        clocks_ += 22;
        if (wide) {
            const uint16_t a = read16(dataSeg(), regs[SI]);
            alu16(7, a, read16(sregs[ES], regs[DI]));
        } else {
            const uint8_t a = read8(dataSeg(), regs[SI]);
            alu8(7, a, read8(sregs[ES], regs[DI]));
        }
        regs[SI] += delta;
        regs[DI] += delta;
        compares = true;
        break;
    case 0xAA:  // STOS
        clocks_ += repeating ? 10 : 11;
        if (wide) write16(sregs[ES], regs[DI], regs[AX]);
        else write8(sregs[ES], regs[DI], uint8_t(regs[AX]));
        regs[DI] += delta;
        break;
    case 0xAC:  // LODS
        clocks_ += repeating ? 13 : 12;
        if (wide) regs[AX] = read16(dataSeg(), regs[SI]);
        else setReg8(0, read8(dataSeg(), regs[SI]));
        regs[SI] += delta;
        break;
    case 0xAE:  // SCAS
        clocks_ += 15;
        if (wide) alu16(7, regs[AX], read16(sregs[ES], regs[DI]));
        else alu8(7, uint8_t(regs[AX]), read8(sregs[ES], regs[DI]));
        regs[DI] += delta;
        compares = true;
        break;
    }

    if (repeating) {
        --regs[CX];
        inRep_ = regs[CX] != 0 && !(compares && flag(ZF) != (rep_ == RepZ));
    }
}

void Cpu8088::execute(uint8_t op)
{
    if (op < 0x40 && (op & 7) < 6) {
        aluOp(op);
        return;
    }

    switch (op) {
    case 0x06: case 0x0E: case 0x16: case 0x1E:  // PUSH sreg
        clocks_ += 10;
        push(sregs[op >> 3]);
        break;
    case 0x07: case 0x0F: case 0x17: case 0x1F:  // POP sreg (0F is POP CS)
        clocks_ += 8;
        sregs[op >> 3] = pop();
        inhibitInterrupts_ = true;
        break;

    case 0x27: case 0x2F: {  // DAA, DAS
        clocks_ += 4;
        const uint8_t old = reg8(0);
        const bool oldCf = flag(CF), oldAf = flag(AF);
        const bool sub = op == 0x2F;
        uint8_t adjust = 0;
        if ((old & 0x0F) > 9 || oldAf)
            adjust = 0x06;
        const bool high = old > (oldAf ? 0x9F : 0x99) || oldCf;
        if (high)
            adjust |= 0x60;
        const uint8_t r = alu8(sub ? 5 : 0, old, adjust);  // also yields the 8088's OF
        setFlag(AF, adjust & 0x06);
        setFlag(CF, high);
        setReg8(0, r);
        break;
    }
    case 0x37: case 0x3F: {  // AAA, AAS
        clocks_ += 8;
        const uint8_t old = reg8(0);
        const bool adjust = (old & 0x0F) > 9 || flag(AF);
        const uint8_t r = alu8(op == 0x3F ? 5 : 0, old, adjust ? 6 : 0);
        if (adjust)
            setReg8(4, uint8_t(reg8(4) + (op == 0x3F ? -1 : 1)));
        setFlag(AF, adjust);
        setFlag(CF, adjust);
        setReg8(0, r & 0x0F);
        break;
    }

    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
        clocks_ += 2;
        const bool cf = flag(CF);
        regs[op & 7] = alu16(op & 8 ? 5 : 0, regs[op & 7], 1);
        setFlag(CF, cf);
        break;
    }
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        clocks_ += 11;
        push(op == 0x54 ? uint16_t(regs[SP] - 2) : regs[op & 7]);
        break;
    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        clocks_ += 8;
        regs[op & 7] = pop();
        break;

    // 60-6F decode as aliases of the conditional jumps on the 8088.
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:
    case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: case 0x6E: case 0x6F:
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        const int8_t rel = int8_t(fetch8());
        const bool taken = condition(op & 0x0F);
        clocks_ += taken ? 16 : 4;
        if (taken)
            jump(uint16_t(ip + rel));
        break;
    }

    case 0x80: case 0x82: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 4 : reg_ == 7 ? 10 : 17;
        const uint8_t a = getRm8();
        const uint8_t r = alu8(reg_, a, fetch8());
        if (reg_ != 7) setRm8(r);
        break;
    }
    case 0x81: case 0x83: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 4 : reg_ == 7 ? 10 : 17;
        const uint16_t a = getRm16();
        const uint16_t b = op == 0x81 ? fetch16() : uint16_t(int8_t(fetch8()));
        const uint16_t r = alu16(reg_, a, b);
        if (reg_ != 7) setRm16(r);
        break;
    }
    case 0x84:
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : 9;
        alu8(4, getRm8(), reg8(reg_));
        break;
    case 0x85:
        decodeModRm();
        clocks_ += mod_ == 3 ? 3 : 9;
        alu16(4, getRm16(), regs[reg_]);
        break;
    case 0x86: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 4 : 17;
        const uint8_t v = getRm8();
        setRm8(reg8(reg_));
        setReg8(reg_, v);
        break;
    }
    case 0x87: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 4 : 17;
        const uint16_t v = getRm16();
        setRm16(regs[reg_]);
        regs[reg_] = v;
        break;
    }
    case 0x88: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 9; setRm8(reg8(reg_)); break;
    case 0x89: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 9; setRm16(regs[reg_]); break;
    case 0x8A: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 8; setReg8(reg_, getRm8()); break;
    case 0x8B: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 8; regs[reg_] = getRm16(); break;
    case 0x8C: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 9; setRm16(sregs[reg_ & 3]); break;
    case 0x8D: decodeModRm(); clocks_ += 2; regs[reg_] = eaOff_; break;
    case 0x8E:
        decodeModRm();
        clocks_ += mod_ == 3 ? 2 : 8;
        sregs[reg_ & 3] = getRm16();
        inhibitInterrupts_ = true;
        break;
    case 0x8F: {
        decodeModRm();
        clocks_ += mod_ == 3 ? 8 : 17;
        const uint16_t v = pop();
        setRm16(v);
        break;
    }

    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
        clocks_ += 3;
        std::swap(regs[AX], regs[op & 7]);
        break;
    case 0x98: clocks_ += 2; regs[AX] = uint16_t(int8_t(regs[AX])); break;
    case 0x99: clocks_ += 5; regs[DX] = regs[AX] & 0x8000 ? 0xFFFF : 0; break;
    case 0x9A: {
        clocks_ += 28;
        const uint16_t off = fetch16();
        const uint16_t seg = fetch16();
        push(sregs[CS]);
        push(ip);
        jumpFar(seg, off);
        break;
    }
    case 0x9B:  // WAIT until the 8087 is done; without one the TEST pin is always active
        clocks_ += 3;
        if (fpu_ && (fpu_->busyClocks() || fpu_->interrupt())) {
            clocks_ += std::min(fpu_->busyClocks(), 16);
            waiting_ = true;
        }
        break;
    case 0x9C: clocks_ += 10; push(flags_); break;
    case 0x9D: clocks_ += 8; setFlags(pop()); break;
    case 0x9E: clocks_ += 4; flags_ = uint16_t((flags_ & 0xFF2A) | (reg8(4) & 0xD5)); break;
    case 0x9F: clocks_ += 4; setReg8(4, uint8_t(flags_)); break;

    case 0xA0: clocks_ += 10; setReg8(0, read8(dataSeg(), fetch16())); break;
    case 0xA1: clocks_ += 10; regs[AX] = read16(dataSeg(), fetch16()); break;
    case 0xA2: clocks_ += 10; write8(dataSeg(), fetch16(), reg8(0)); break;
    case 0xA3: clocks_ += 10; write16(dataSeg(), fetch16(), regs[AX]); break;
    case 0xA4: case 0xA5: case 0xA6: case 0xA7:
    case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
        stringOp(op);
        break;
    case 0xA8: clocks_ += 4; alu8(4, reg8(0), fetch8()); break;
    case 0xA9: clocks_ += 4; alu16(4, regs[AX], fetch16()); break;

    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        clocks_ += 4;
        setReg8(op & 7, fetch8());
        break;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        clocks_ += 4;
        regs[op & 7] = fetch16();
        break;

    // C0/C1/C8/C9 are aliases of C2/C3/CA/CB.
    case 0xC0: case 0xC2: {
        clocks_ += 20;
        const uint16_t n = fetch16();
        jump(pop());
        regs[SP] += n;
        break;
    }
    case 0xC1: case 0xC3: clocks_ += 16; jump(pop()); break;
    case 0xC4: case 0xC5:
        decodeModRm();
        clocks_ += 16;
        regs[reg_] = read16(eaSeg_, eaOff_);
        sregs[op == 0xC4 ? ES : DS] = read16(eaSeg_, uint16_t(eaOff_ + 2));
        break;
    case 0xC6: decodeModRm(); clocks_ += mod_ == 3 ? 4 : 10; setRm8(fetch8()); break;
    case 0xC7: decodeModRm(); clocks_ += mod_ == 3 ? 4 : 10; setRm16(fetch16()); break;
    case 0xC8: case 0xCA: {
        clocks_ += 25;
        const uint16_t n = fetch16();
        const uint16_t off = pop();
        jumpFar(pop(), off);
        regs[SP] += n;
        break;
    }
    case 0xC9: case 0xCB: {
        clocks_ += 26;
        const uint16_t off = pop();
        jumpFar(pop(), off);
        break;
    }
    case 0xCC: clocks_ += 1; interrupt(3); break;
    case 0xCD: interrupt(fetch8()); break;
    case 0xCE:
        clocks_ += flag(OF) ? 2 : 4;
        if (flag(OF)) interrupt(4);
        break;
    case 0xCF: {
        clocks_ += 32;
        const uint16_t off = pop();
        const uint16_t seg = pop();
        setFlags(pop());
        jumpFar(seg, off);
        break;
    }

    case 0xD0: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 15; setRm8(shift8(reg_, getRm8(), 1)); break;
    case 0xD1: decodeModRm(); clocks_ += mod_ == 3 ? 2 : 15; setRm16(shift16(reg_, getRm16(), 1)); break;
    case 0xD2: case 0xD3: {
        decodeModRm();
        const unsigned count = uint8_t(regs[CX]);
        clocks_ += (mod_ == 3 ? 8 : 20) + 4 * int(count);
        if (op == 0xD2) setRm8(shift8(reg_, getRm8(), count));
        else setRm16(shift16(reg_, getRm16(), count));
        break;
    }
    case 0xD4: {  // AAM
        clocks_ += 83;
        const uint8_t base = fetch8();
        if (base == 0) {
            flags_ &= uint16_t(~(CF | OF | AF));
            setSzp8(0);
            interrupt(0);
            break;
        }
        const uint8_t al = reg8(0);
        regs[AX] = uint16_t((al / base) << 8 | al % base);
        flags_ &= uint16_t(~(CF | OF | AF));
        setSzp8(al % base);
        break;
    }
    case 0xD5: {  // AAD: the final step is a real 8-bit ADD
        clocks_ += 60;
        const uint8_t base = fetch8();
        regs[AX] = alu8(0, uint8_t(reg8(4) * base), reg8(0));
        break;
    }
    case 0xD6: clocks_ += 3; setReg8(0, flag(CF) ? 0xFF : 0); break;  // SALC
    case 0xD7:
        clocks_ += 11;
        setReg8(0, read8(dataSeg(), uint16_t(regs[BX] + reg8(0))));
        break;
    case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        escape(op);
        break;

    case 0xE0: case 0xE1: case 0xE2: {  // LOOPNZ, LOOPZ, LOOP
        const int8_t rel = int8_t(fetch8());
        const bool taken = --regs[CX] != 0 && (op == 0xE2 || flag(ZF) == (op == 0xE1));
        clocks_ += taken ? (op == 0xE2 ? 17 : op == 0xE1 ? 18 : 19) : 5;
        if (taken)
            jump(uint16_t(ip + rel));
        break;
    }
    case 0xE3: {
        const int8_t rel = int8_t(fetch8());
        clocks_ += regs[CX] ? 6 : 18;
        if (!regs[CX])
            jump(uint16_t(ip + rel));
        break;
    }
    case 0xE4: clocks_ += 10; setReg8(0, in8(fetch8())); break;
    case 0xE5: {
        clocks_ += 14;
        const uint8_t port = fetch8();
        const uint8_t lo = in8(port);
        regs[AX] = uint16_t(lo | in8(uint16_t(port + 1)) << 8);
        break;
    }
    case 0xE6: clocks_ += 10; out8(fetch8(), reg8(0)); break;
    case 0xE7: {
        clocks_ += 14;
        const uint8_t port = fetch8();
        out8(port, reg8(0));
        out8(uint16_t(port + 1), reg8(4));
        break;
    }
    case 0xE8: {
        clocks_ += 19;
        const uint16_t rel = fetch16();
        push(ip);
        jump(uint16_t(ip + rel));
        break;
    }
    case 0xE9: {
        clocks_ += 15;
        const uint16_t rel = fetch16();
        jump(uint16_t(ip + rel));
        break;
    }
    case 0xEA: {
        clocks_ += 15;
        const uint16_t off = fetch16();
        jumpFar(fetch16(), off);
        break;
    }
    case 0xEB: {
        clocks_ += 15;
        const int8_t rel = int8_t(fetch8());
        jump(uint16_t(ip + rel));
        break;
    }
    case 0xEC: clocks_ += 8; setReg8(0, in8(regs[DX])); break;
    case 0xED: {
        clocks_ += 12;
        const uint8_t lo = in8(regs[DX]);
        regs[AX] = uint16_t(lo | in8(uint16_t(regs[DX] + 1)) << 8);
        break;
    }
    case 0xEE: clocks_ += 8; out8(regs[DX], reg8(0)); break;
    case 0xEF:
        clocks_ += 12;
        out8(regs[DX], reg8(0));
        out8(uint16_t(regs[DX] + 1), reg8(4));
        break;

    case 0xF4: clocks_ += 2; halted_ = true; break;
    case 0xF5: clocks_ += 2; flags_ ^= CF; break;
    case 0xF6: group3(false); break;
    case 0xF7: group3(true); break;
    case 0xF8: clocks_ += 2; setFlag(CF, false); break;
    case 0xF9: clocks_ += 2; setFlag(CF, true); break;
    case 0xFA: clocks_ += 2; setFlag(IF, false); break;
    case 0xFB:
        clocks_ += 2;
        if (!flag(IF)) inhibitInterrupts_ = true;
        setFlag(IF, true);
        break;
    case 0xFC: clocks_ += 2; setFlag(DF, false); break;
    case 0xFD: clocks_ += 2; setFlag(DF, true); break;
    case 0xFE: groupFeFf(false); break;
    case 0xFF: groupFeFf(true); break;
    }
}

} // namespace fb

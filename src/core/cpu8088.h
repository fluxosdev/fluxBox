// Intel 8088 interpreter.
//
// Behaviour (including the undocumented opcodes and most "undefined" flags)
// follows real silicon; timing uses Intel's published clock counts plus the
// 8088's extra bus cycle per word access and a 4-byte prefetch queue model.
#pragma once

#include "fpu8087.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace fb {

class CpuBus {
public:
    virtual ~CpuBus() = default;
    virtual uint8_t memRead(uint32_t addr) = 0;
    virtual void memWrite(uint32_t addr, uint8_t value) = 0;
    virtual uint8_t ioRead(uint16_t port) = 0;
    virtual void ioWrite(uint16_t port, uint8_t value) = 0;
    // Word cycles, which only 16-bit adapters see whole.
    virtual uint16_t ioRead16(uint16_t port)
    {
        const uint8_t lo = ioRead(port);
        return uint16_t(lo | ioRead(uint16_t(port + 1)) << 8);
    }
    virtual void ioWrite16(uint16_t port, uint16_t value)
    {
        ioWrite(port, uint8_t(value));
        ioWrite(uint16_t(port + 1), uint8_t(value >> 8));
    }
    virtual bool interruptPending() = 0;
    virtual uint8_t interruptAcknowledge() = 0;
    // The host's copy of a 4 KB page of plain memory, so that the processors can skip
    // the calls above; null if accesses must go through them. ROM is not writable.
    virtual uint8_t *directPage(uint32_t, bool /*write*/) { return nullptr; }
    // The processor clocks that accesses since the last call have to wait for the bus.
    // Asking takes over counting them.
    virtual int takeWaitClocks() { return 0; }
};

// The memory as the 8088 and the 80286 see it. Remembers where the host keeps pages
// of plain memory, so that most accesses do not have to go through the bus.
class DirectMemory {
public:
    explicit DirectMemory(CpuBus &bus) : bus_(bus) {}

    uint8_t read(uint32_t addr)
    {
        const Page &p = page(addr);
        return p.read ? p.read[addr & 0xFFF] : bus_.memRead(addr);
    }
    void write(uint32_t addr, uint8_t v)
    {
        const Page &p = page(addr);
        if (p.write)
            p.write[addr & 0xFFF] = v;
        else
            bus_.memWrite(addr, v);
    }
    // For when CpuBus::directPage() would answer differently from before.
    void flush() { pages_ = {}; }

private:
    struct Page {
        uint32_t number = ~0u;
        const uint8_t *read = nullptr;
        uint8_t *write = nullptr;
    };
    const Page &page(uint32_t addr)
    {
        const uint32_t number = addr >> 12;
        Page &p = pages_[number % kPages];
        if (p.number != number)
            p = {number, bus_.directPage(addr & ~0xFFFu, false), bus_.directPage(addr & ~0xFFFu, true)};
        return p;
    }

    static constexpr size_t kPages = 256;  // all that an 8088 can address
    CpuBus &bus_;
    std::array<Page, kPages> pages_{};
};

class Cpu8088 {
public:
    enum Reg16 { AX, CX, DX, BX, SP, BP, SI, DI };
    enum Seg { ES, CS, SS, DS };
    enum Flag : uint16_t {
        CF = 0x0001, PF = 0x0004, AF = 0x0010, ZF = 0x0040, SF = 0x0080,
        TF = 0x0100, IF = 0x0200, DF = 0x0400, OF = 0x0800,
        AlwaysSet = 0xF002
    };

    explicit Cpu8088(CpuBus &bus) : bus_(bus), memory_(bus) { reset(); }

    void reset();

    // Executes one instruction (or one iteration of a REP string instruction,
    // or one interrupt entry) and returns the clock cycles it took.
    int step();

    void raiseNmi() { nmi_ = true; }
    void attach(Fpu *fpu) { fpu_ = fpu; }  // an 8087 sharing the bus
    void fillPrefetchQueue() { queue_ = 4; }

    bool halted() const { return halted_; }
    bool midRep() const { return inRep_; }

    uint16_t regs[8];
    uint16_t sregs[4];
    uint16_t ip;

    uint16_t flags() const { return flags_; }
    void setFlags(uint16_t f) { flags_ = uint16_t((f & 0x0FD5) | AlwaysSet); }

private:
    // --- bus access -------------------------------------------------------
    static uint32_t linear(uint16_t seg, uint16_t off) {
        return ((uint32_t(seg) << 4) + off) & 0xFFFFF;
    }
    uint8_t read8(uint16_t seg, uint16_t off);
    uint16_t read16(uint16_t seg, uint16_t off);
    void write8(uint16_t seg, uint16_t off, uint8_t v);
    void write16(uint16_t seg, uint16_t off, uint16_t v);
    uint8_t in8(uint16_t port);
    void out8(uint16_t port, uint8_t v);
    uint8_t fetch8();
    uint16_t fetch16();
    void push(uint16_t v);
    uint16_t pop();

    // --- operand decode ---------------------------------------------------
    uint8_t reg8(int r) const { return uint8_t(r & 4 ? regs[r & 3] >> 8 : regs[r & 3]); }
    void setReg8(int r, uint8_t v);
    void decodeModRm();
    uint8_t getRm8();
    uint16_t getRm16();
    void setRm8(uint8_t v);
    void setRm16(uint16_t v);
    uint16_t dataSeg() const { return sregs[segOverride_ >= 0 ? segOverride_ : DS]; }

    // --- flags / ALU ------------------------------------------------------
    bool flag(uint16_t f) const { return (flags_ & f) != 0; }
    void setFlag(uint16_t f, bool on) { flags_ = uint16_t(on ? flags_ | f : flags_ & ~f); }
    void setSzp8(uint8_t v);
    void setSzp16(uint16_t v);
    uint8_t alu8(int op, uint8_t a, uint8_t b);
    uint16_t alu16(int op, uint16_t a, uint16_t b);
    uint8_t shift8(int op, uint8_t v, unsigned count);
    uint16_t shift16(int op, uint16_t v, unsigned count);
    bool condition(int cc) const;

    // --- instruction groups -----------------------------------------------
    void interrupt(uint8_t vector);
    void jump(uint16_t newIp) { ip = newIp; flushQueue_ = true; }
    void jumpFar(uint16_t seg, uint16_t off) { sregs[CS] = seg; jump(off); }
    void execute(uint8_t op);
    void aluOp(uint8_t op);
    void group3(bool wide);
    void groupFeFf(bool wide);
    void stringOp(uint8_t op);
    void divide8(uint8_t divisor, bool isSigned);
    void divide16(uint16_t divisor, bool isSigned);
    void escape(uint8_t op);
    int finishTiming();

    CpuBus &bus_;
    DirectMemory memory_;
    Fpu *fpu_ = nullptr;
    uint16_t flags_ = AlwaysSet;

    bool halted_ = false;
    bool nmi_ = false;
    bool inhibitInterrupts_ = false;  // one-instruction shadow after MOV SS / STI
    bool intrSampledEarly_ = false;   // the last instruction ended with an I/O write
    bool inRep_ = false;              // between iterations of a REP string op
    bool waiting_ = false;            // WAIT found the TEST pin inactive
    uint16_t repResumeIp_ = 0;        // where an interrupted REP resumes

    // Per-instruction decode state.
    int segOverride_ = -1;
    enum { RepNone, RepNz, RepZ } rep_ = RepNone;
    int mod_ = 0, reg_ = 0, rm_ = 0;
    uint16_t eaSeg_ = 0, eaOff_ = 0;
    uint16_t opcodeIp_ = 0;           // of the opcode itself, after any prefixes

    // Per-instruction timing state.
    int clocks_ = 0;
    int busBytes_ = 0;
    int codeBytes_ = 0;
    int queue_ = 0;
    bool flushQueue_ = false;
};

} // namespace fb

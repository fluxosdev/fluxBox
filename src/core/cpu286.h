// Intel 80286 interpreter: real mode, protected mode, task switching and the
// undocumented LOADALL.
//
// Results, including most "undefined" flags, are checked against captures from
// a real 80286. Timing uses Intel's published clock counts plus wait states and
// a bus-bandwidth limit; it is close on average, not cycle exact.
#pragma once

#include "cpu8088.h"

#include <cstdint>

namespace fb {

class Cpu286 {
public:
    enum Reg16 { AX, CX, DX, BX, SP, BP, SI, DI };
    enum Seg { ES, CS, SS, DS };
    enum Flag : uint16_t {
        CF = 0x0001, PF = 0x0004, AF = 0x0010, ZF = 0x0040, SF = 0x0080, TF = 0x0100,
        IF = 0x0200, DF = 0x0400, OF = 0x0800, IOPL = 0x3000, NT = 0x4000,
        AlwaysSet = 0x0002
    };
    enum Msw : uint16_t { PE = 1, MP = 2, EM = 4, TS = 8 };

    // A segment register with its hidden descriptor cache.
    struct Segment {
        uint16_t selector = 0;
        uint32_t base = 0;
        uint16_t limit = 0xFFFF;
        uint8_t access = 0;  // P, DPL, S, type, A; 0 = unusable
    };
    struct Table {
        uint32_t base = 0;
        uint16_t limit = 0;
    };

    explicit Cpu286(CpuBus &bus) : bus_(bus), memory_(bus) { reset(); }

    void reset();

    // Executes one instruction (or one iteration of a REP string instruction,
    // or one interrupt entry) and returns the clock cycles it took.
    int step();

    // The board calls it when CpuBus::directPage() would answer differently from before.
    void flushMemory() { memory_.flush(); }

    void setWaitStates(int perMemoryCycle) { waitStates_ = perMemoryCycle; }
    void attach(Fpu *fpu) { fpu_ = fpu; }  // an 80287
    // Holds the BUSY pin active besides the coprocessor itself, as the AT's board
    // does after an error.
    void holdBusy(bool on) { heldBusy_ = on; }

    bool halted() const { return halted_; }
    bool midRep() const { return inRep_; }
    // Set after a fault while handling a double fault. The CPU stays dead until
    // reset(); the AT's board answers the shutdown cycle with a reset.
    bool isShutdown() const { return shutdown_; }

    // The whole programmer-visible state, so that a faulting instruction can be
    // undone in one assignment.
    struct State {
        uint16_t regs[8];
        Segment seg[4];
        uint16_t ip;
        uint16_t flags;
        uint16_t msw;
        Table gdt, idt;
        Segment ldt, tr;
        uint8_t cpl;
    };
    State s;

    void loadRealSegment(int reg, uint16_t selector);

private:
    struct Fault {
        uint8_t vector;
        bool hasCode;
        uint16_t code;
    };
    enum class Source { Software, External, Fault };
    enum class SwitchKind { Jump, Call, Iret };

    [[noreturn]] static void fault(uint8_t vector) { throw Fault{vector, false, 0}; }
    [[noreturn]] void faultCode(uint8_t vector, uint16_t code) const { throw Fault{vector, protectedMode(), code}; }
    [[noreturn]] void gp(uint16_t code = 0) const { faultCode(13, code); }

    bool protectedMode() const { return s.msw & PE; }

    // --- bus access -------------------------------------------------------
    uint8_t busRead8(uint32_t a);
    uint16_t busRead16(uint32_t a);
    void busWrite8(uint32_t a, uint8_t v);
    void busWrite16(uint32_t a, uint16_t v);
    void check(const Segment &g, uint16_t off, int size, bool write, bool stack) const;
    uint8_t read8(int seg, uint16_t off);
    uint16_t read16(int seg, uint16_t off);
    void write8(int seg, uint16_t off, uint8_t v);
    void write16(int seg, uint16_t off, uint16_t v);
    uint8_t in8(uint16_t port);
    uint16_t in16(uint16_t port);
    void out8(uint16_t port, uint8_t v);
    void out16(uint16_t port, uint16_t v);
    uint8_t fetch8();
    uint16_t fetch16();
    void push(uint16_t v);
    uint16_t pop();

    // --- operand decode ---------------------------------------------------
    uint8_t reg8(int r) const { return uint8_t(r & 4 ? s.regs[r & 3] >> 8 : s.regs[r & 3]); }
    void setReg8(int r, uint8_t v);
    void decodeModRm();
    void needMemory() const { if (mod_ == 3) fault(6); }
    uint8_t getRm8() { return mod_ == 3 ? reg8(rm_) : read8(eaSeg_, eaOff_); }
    uint16_t getRm16() { return mod_ == 3 ? s.regs[rm_] : read16(eaSeg_, eaOff_); }
    void setRm8(uint8_t v);
    void setRm16(uint16_t v);
    int dataSeg() const { return segOverride_ >= 0 ? segOverride_ : int(DS); }

    // --- flags / ALU ------------------------------------------------------
    bool flag(uint16_t f) const { return (s.flags & f) != 0; }
    void setFlag(uint16_t f, bool on) { s.flags = uint16_t(on ? s.flags | f : s.flags & ~f); }
    void setSzp8(uint8_t v);
    void setSzp16(uint16_t v);
    uint8_t alu8(int op, uint8_t a, uint8_t b);
    uint16_t alu16(int op, uint16_t a, uint16_t b);
    uint16_t shift(int op, uint16_t v, unsigned count, bool wide);
    bool condition(int cc) const;
    void popFlags(uint16_t v);
    void needIopl() const { if (protectedMode() && s.cpl > (s.flags & IOPL) >> 12) gp(); }
    void needCpl0() const { if (protectedMode() && s.cpl) gp(); }

    // --- protection -------------------------------------------------------
    struct Descriptor {
        uint16_t limit = 0;
        uint32_t base = 0;
        uint8_t access = 0;
        uint32_t address = 0;  // where it lives, for the accessed and busy bits
        // The same words read as a gate.
        uint16_t offset() const { return limit; }
        uint16_t selector() const { return uint16_t(base); }
        int words() const { return (base >> 16) & 0x1F; }
        int dpl() const { return (access >> 5) & 3; }
        bool present() const { return access & 0x80; }
        bool isSystem() const { return !(access & 0x10); }
        bool isCode() const { return (access & 0x18) == 0x18; }
        bool isConforming() const { return access & 0x04; }
        bool isWritableData() const { return (access & 0x1A) == 0x12; }
        bool isReadable() const { return (access & 0x18) == 0x10 || (access & 0x1A) == 0x1A; }
        int systemType() const { return access & 0x0F; }
    };
    bool findDescriptor(uint16_t selector, Descriptor &d);
    Descriptor descriptor(uint16_t selector, uint8_t vector, uint16_t ext = 0);
    void markAccessed(Descriptor &d);
    static Segment makeSegment(uint16_t selector, const Descriptor &d);
    void loadSegment(int reg, uint16_t selector);
    void loadStack(uint16_t selector, int cpl, uint8_t vector, uint16_t ext = 0);
    void loadCode(uint16_t selector, Descriptor &d, int cpl, uint16_t off);
    void dropInaccessible();
    void farJump(uint16_t selector, uint16_t off);
    void farCall(uint16_t selector, uint16_t off);
    void farReturn(uint16_t release);
    void interruptReturn();
    void callGate(const Descriptor &gate, uint16_t selector);
    void privilegedStack(int level, uint16_t &ss, uint16_t &sp, uint16_t ext);
    void switchTask(uint16_t selector, SwitchKind kind, uint16_t ext = 0);
    void interrupt(uint8_t vector, Source source, bool hasCode = false, uint16_t code = 0);
    void deliver(Fault f);
    void loadAll();
    void loadTaskRegister(uint16_t selector);
    void loadLdt(uint16_t selector);

    // --- instruction groups -----------------------------------------------
    void jump(uint16_t ip);
    void execute(uint8_t op);
    void execute0F();
    void aluOp(uint8_t op);
    void group3(bool wide);
    void groupFeFf(bool wide);
    void stringOp(uint8_t op);
    void divide(uint16_t divisor, bool wide, bool isSigned);
    void enter();
    void escape(uint8_t op);
    bool coprocessorBusy();
    int finishTiming();

    CpuBus &bus_;
    DirectMemory memory_;
    Fpu *fpu_ = nullptr;
    bool heldBusy_ = false;
    int waitStates_ = 0;

    bool halted_ = false, shutdown_ = false;
    bool inhibitInterrupts_ = false;  // one-instruction shadow after MOV SS / POP SS / STI
    bool inRep_ = false;              // between iterations of a REP string op
    bool waiting_ = false;            // the instruction found the 80287 busy

    // Per-instruction state.
    State saved_{};                   // to undo a faulting instruction
    uint16_t startIp_ = 0;
    int length_ = 0;
    bool lock_ = false;
    unsigned keepOnFault_ = 0;        // bit mask of registers a fault does not restore
    int segOverride_ = -1;
    enum { RepNone, RepNz, RepZ } rep_ = RepNone;
    int mod_ = 0, reg_ = 0, rm_ = 0;
    int eaSeg_ = 0;
    uint16_t eaOff_ = 0;
    int clocks_ = 0;
    int busCycles_ = 0;
};

} // namespace fb

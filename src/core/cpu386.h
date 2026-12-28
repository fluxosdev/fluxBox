// Intel 80386DX and 80486 interpreter: real, protected and virtual 8086 mode, paging,
// 16- and 32-bit task switching.
//
// Results, including most "undefined" flags, are checked against captures from a
// real 80386. Timing uses Intel's published clock counts plus wait states and a
// bus-bandwidth limit; it is close on average, not cycle exact. The debug
// registers can be read and written, but breakpoints never trigger.
//
// The 80486 adds its own instructions, alignment checks, write protection for the
// supervisor and coprocessor errors as exception 16. It leaves the same undefined flags
// as the 80386. Its timing assumes that code and data are in the on-chip cache, which
// is not emulated otherwise.
#pragma once

#include "cpu8088.h"

#include <array>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace fb {

class Recompiler386;

class Cpu386 {
public:
    enum Reg { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };
    enum Seg { ES, CS, SS, DS, FS, GS };
    enum Flag : uint32_t {
        CF = 0x0001, PF = 0x0004, AF = 0x0010, ZF = 0x0040, SF = 0x0080, TF = 0x0100,
        IF = 0x0200, DF = 0x0400, OF = 0x0800, IOPL = 0x3000, NT = 0x4000,
        RF = 0x10000, VM = 0x20000,
        AC = 0x40000, ID = 0x200000,  // 80486 only
        AlwaysSet = 0x0002
    };
    enum Cr0 : uint32_t {
        PE = 1, MP = 2, EM = 4, TS = 8, ET = 16, PG = 0x80000000,
        NE = 0x20, WP = 0x10000, AM = 0x40000, NW = 0x20000000, CD = 0x40000000  // 80486 only
    };

    // A segment register with its hidden descriptor cache.
    struct Segment {
        uint16_t selector = 0;
        uint8_t access = 0;    // P, DPL, S, type, A; 0 = unusable
        bool big = false;      // the D or B bit: 32-bit code or stack
        uint32_t base = 0;
        uint32_t limit = 0xFFFF;  // in bytes
    };
    struct Table {
        uint32_t base = 0;
        uint16_t limit = 0;
    };

    explicit Cpu386(CpuBus &bus);
    ~Cpu386();

    // Makes it an 80486 from the next reset on. `signature` is its family, model and
    // stepping, as in CPUID.
    void become486(uint16_t signature);
    bool is486() const { return is486_; }
    void reset();

    // Executes one instruction (or one iteration of a REP string instruction,
    // or one interrupt entry) and returns the clock cycles it took.
    int step();

    // Translates the program into code for the host, if this host can run such code.
    // From then on use run(), which has the same results and clock counts as step().
    static bool canRecompile();
    bool enableRecompiler();
    const Recompiler386 *recompiler() const { return recompiler_.get(); }
    // Executes instructions for about `clocks` and returns the clocks they took. It
    // comes back early around every port access, so that the board can bring its
    // devices up to date. The coprocessor has been ticked for the clocks returned.
    int run(int clocks);
    // The board has skipped this many clocks of a halted processor.
    void idled(int64_t clocks);
    // Something other than this processor wrote to a page known from directPage().
    void memoryWritten(const uint8_t *page, uint32_t offset);

    void setWaitStates(int perMemoryCycle);
    void attach(Fpu *fpu) { fpu_ = fpu; }  // an 80387, or the 80486's own
    // Whether coprocessor errors are exceptions, and not left to the board's interrupt.
    bool handlesFpuErrors() const { return is486_ && (s.cr0 & NE); }
    // Holds the BUSY pin active besides the coprocessor itself, as the AT's board
    // does after an error.
    void holdBusy(bool on) { heldBusy_ = on; }
    // Forgets cached translations. The board calls it when CpuBus::directPage()
    // would answer differently from before.
    void flushTlb();

    bool halted() const { return halted_; }
    bool midRep() const { return inRep_; }
    // Set after a fault while handling a double fault. The CPU stays dead until
    // reset(); the board answers the shutdown cycle with a reset.
    bool isShutdown() const { return shutdown_; }

    struct State {
        uint32_t regs[8];
        uint32_t eip;
        uint32_t eflags;
        Segment seg[6];
        uint32_t cr0, cr2, cr3;
        uint32_t dr[8];
        uint32_t tr[8];  // the test registers, TR6 and TR7
        Table gdt, idt;
        Segment ldt, task;
        uint8_t cpl;
    };
    State s;

    void loadRealSegment(int reg, uint16_t selector);

private:
    friend class Recompiler386;
    friend class Compiler386;
    friend struct Recompiled386;

    struct Fault {
        uint8_t vector;
        bool hasCode;
        uint16_t code;
    };
    enum class Source { Software, Breakpoint, External, Fault };
    enum class SwitchKind { Jump, Call, Iret };

    [[noreturn]] static void fault(uint8_t vector) { throw Fault{vector, false, 0}; }
    [[noreturn]] void faultCode(uint8_t vector, uint16_t code) const { throw Fault{vector, protectedMode(), code}; }
    [[noreturn]] void gp(uint16_t code = 0) const { faultCode(13, code); }
    [[noreturn]] void pageFault(uint32_t linear, bool present, bool write, bool user);

    // EFLAGS bits that only 32-bit operands reach.
    uint32_t highFlags() const { return is486_ ? uint32_t(AC | ID) : 0; }
    bool checksAlignment() const { return is486_ && s.cpl == 3 && (s.cr0 & AM) && (s.eflags & AC); }
    void checkAlignment(uint32_t linear, uint32_t size, bool write, bool user)
    {
        if (user && (linear & (size - 1)) && checksAlignment()) {
            translate(linear, write, user);  // page faults come first
            throw Fault{17, true, 0};
        }
    }

    bool protectedMode() const { return s.cr0 & PE; }
    bool virtual86() const { return s.eflags & VM; }
    // Protected mode with real selectors: neither real nor virtual 8086 mode.
    bool usesDescriptors() const { return (s.cr0 & PE) && !(s.eflags & VM); }
    bool userLevel() const { return s.cpl == 3; }

    // --- linear memory ----------------------------------------------------
    // Works as a translation lookaside buffer and, without paging, as a cache of
    // the board's answers to directPage().
    struct CodePage;  // a page that the recompiler has translated code from
    static constexpr uint32_t kNoPage = 0x800;  // matches nothing, not even with the lowest bits of an address
    struct TlbEntry {
        uint32_t page = kNoPage;  // linear
        uint32_t physical = 0;
        uint8_t *host = nullptr;       // for reads
        uint8_t *hostWrite = nullptr;  // for writes
        CodePage *code = nullptr;
        uint8_t rights = 0;
    };
    enum : uint8_t { UserRead = 1, UserWrite = 2, SystemWrite = 4 };
    static constexpr size_t kTlbSize = 512;

    TlbEntry &translate(uint32_t linear, bool write, bool user);
    void fillTlb(TlbEntry &e, uint32_t linear, bool write, bool user);
    void flushPage(uint32_t linear);
    uint32_t physicalRead32(uint32_t a);
    void physicalWrite8(uint32_t a, uint8_t v) { bus_.memWrite(a, v); }
    template <typename T> T readLinear(uint32_t a, bool user);
    template <typename T> void writeLinear(uint32_t a, T v, bool user);
    template <typename T> T readSystem(uint32_t a) { return readLinear<T>(a, false); }
    template <typename T> void writeSystem(uint32_t a, T v) { writeLinear<T>(a, v, false); }

    // --- segmented memory -------------------------------------------------
    uint32_t linear(int seg, uint32_t off, unsigned size, bool write) const;
    template <typename T> T read(int seg, uint32_t off) { return readLinear<T>(linear(seg, off, sizeof(T), false), userLevel()); }
    template <typename T> void write(int seg, uint32_t off, T v) { writeLinear<T>(linear(seg, off, sizeof(T), true), v, userLevel()); }
    void checkPort(uint16_t port, int size);
    template <typename T> T in(uint16_t port);
    template <typename T> void out(uint16_t port, T v);

    uint8_t fetch8();
    template <typename T> T fetch();
    uint32_t stackMask() const { return s.seg[SS].big ? 0xFFFFFFFF : 0xFFFF; }
    void setSp(uint32_t v) { s.regs[ESP] = (s.regs[ESP] & ~stackMask()) | (v & stackMask()); }
    template <typename T> void push(T v);
    template <typename T> T pop();
    template <typename T> T peekStack(uint32_t above) { return read<T>(SS, (s.regs[ESP] + above) & stackMask()); }
    void pushSelector(uint16_t v, bool wide);

    // --- operand decode ---------------------------------------------------
    template <typename T> T reg(int r) const
    {
        if constexpr (sizeof(T) == 1)
            return uint8_t(r & 4 ? s.regs[r & 3] >> 8 : s.regs[r]);
        else
            return T(s.regs[r]);
    }
    template <typename T> void setReg(int r, T v)
    {
        if constexpr (sizeof(T) == 4)
            s.regs[r] = v;
        else if constexpr (sizeof(T) == 2)
            s.regs[r] = (s.regs[r] & 0xFFFF0000) | v;
        else if (r & 4)
            s.regs[r & 3] = (s.regs[r & 3] & 0xFFFF00FF) | uint32_t(v) << 8;
        else
            s.regs[r] = (s.regs[r] & 0xFFFFFF00) | v;
    }
    void decodeModRm();
    void decode32();
    void needMemory() const { if (mod_ == 3) fault(6); }
    template <typename T> T getRm() { return mod_ == 3 ? reg<T>(rm_) : read<T>(eaSeg_, eaOff_); }
    template <typename T> void setRm(T v)
    {
        if (mod_ == 3) setReg<T>(rm_, v);
        else write<T>(eaSeg_, eaOff_, v);
    }
    int dataSeg() const { return segOverride_ >= 0 ? segOverride_ : int(DS); }
    uint32_t addressMask() const { return address32_ ? 0xFFFFFFFF : 0xFFFF; }
    // CX or ECX, SI or ESI and so on, depending on the address size.
    uint32_t index(int r) const { return s.regs[r] & addressMask(); }
    void setIndex(int r, uint32_t v) { s.regs[r] = (s.regs[r] & ~addressMask()) | (v & addressMask()); }
    void checkLock(uint8_t op);

    // --- flags / ALU ------------------------------------------------------
    bool flag(uint32_t f) const { return (s.eflags & f) != 0; }
    void setFlag(uint32_t f, bool on) { s.eflags = on ? s.eflags | f : s.eflags & ~f; }
    template <typename T> void setSzp(T v);
    template <typename T> T alu(int op, T a, T b);
    template <typename T> T increment(T v, bool down);
    template <typename T> T shift(int op, T v, unsigned count);
    template <typename T> T doubleShift(T to, T from, unsigned count, bool left);
    template <typename T> void multiplyFlags(T a, T b, bool isSigned, bool large);
    template <typename T> void multiply(T v, bool isSigned);
    template <typename T> T multiplyInto(T a, T b);
    template <typename T> void divide(T divisor, bool isSigned);
    template <typename T> void divideFlags(T remainder, T divisor, bool negative);
    bool condition(int cc) const;
    void popFlags(uint32_t v, bool wide, bool fromIret = false);
    int iopl() const { return s.eflags >> 12 & 3; }
    void needIopl() const { if (protectedMode() && s.cpl > iopl()) gp(); }
    void needVirtualIopl() const { if (virtual86() && iopl() < 3) gp(); }
    void needCpl0() const { if (s.cpl) gp(); }

    // --- protection -------------------------------------------------------
    struct Descriptor {
        uint32_t low = 0, high = 0;
        uint32_t address = 0;  // where it lives, for the accessed and busy bits

        uint32_t base() const { return low >> 16 | (high & 0xFF) << 16 | (high & 0xFF000000); }
        uint32_t limit() const
        {
            const uint32_t v = (low & 0xFFFF) | (high & 0xF0000);
            return high & 0x800000 ? v << 12 | 0xFFF : v;
        }
        uint8_t access() const { return uint8_t(high >> 8); }
        bool big() const { return high & 0x400000; }
        // The same words read as a gate.
        uint32_t offset() const { return (low & 0xFFFF) | (high & 0x0800 ? high & 0xFFFF0000 : 0); }
        uint16_t selector() const { return uint16_t(low >> 16); }
        int parameters() const { return high & 0x1F; }

        int dpl() const { return high >> 13 & 3; }
        bool present() const { return high & 0x8000; }
        bool isSystem() const { return !(high & 0x1000); }
        bool isCode() const { return (high & 0x1800) == 0x1800; }
        bool isConforming() const { return high & 0x0400; }
        bool isWritableData() const { return (high & 0x1A00) == 0x1200; }
        bool isReadable() const { return (high & 0x1800) == 0x1000 || (high & 0x1A00) == 0x1A00; }
        int systemType() const { return high >> 8 & 0x0F; }
    };
    bool findDescriptor(uint16_t selector, Descriptor &d);
    Descriptor descriptor(uint16_t selector, uint8_t vector, uint16_t ext = 0);
    void markAccessed(Descriptor &d);
    static Segment makeSegment(uint16_t selector, const Descriptor &d);
    void loadSegment(int reg, uint16_t selector);
    void loadStack(uint16_t selector, int cpl, uint8_t vector, uint16_t ext = 0);
    void loadCode(uint16_t selector, Descriptor &d, int cpl, uint32_t off);
    void setLevel(int cpl) { s.cpl = uint8_t(cpl); codePage_ = 1; }
    void enterVirtual86(const uint16_t (&selectors)[6]);
    void dropInaccessible();
    void farJump(uint16_t selector, uint32_t off);
    template <typename W> void farCall(uint16_t selector, uint32_t off);
    template <typename W> void farReturn(uint32_t release);
    template <typename W> void interruptReturn();
    template <typename W> void callGate(const Descriptor &gate);
    Descriptor returnTarget(uint16_t selector);
    void privilegedStack(int level, uint16_t &ss, uint32_t &esp, uint16_t ext);
    void switchTask(uint16_t selector, SwitchKind kind, uint16_t ext = 0);
    void saveTask(uint32_t flags);
    void interrupt(uint8_t vector, Source source, bool hasCode = false, uint16_t code = 0);
    template <typename W> void enterHandler(const Descriptor &gate, uint16_t ext, bool hasCode, uint16_t code);
    void deliver(Fault f);
    void loadTaskRegister(uint16_t selector);
    void loadLdt(uint16_t selector);

    // --- instruction groups -----------------------------------------------
    template <typename W> void jump(uint32_t ip);
    template <typename W> void execute(uint8_t op);
    template <typename W> void execute0F();
    template <typename W> void execute486(uint8_t op);
    template <typename T> void compareExchange();
    template <typename T> void exchangeAdd();
    void identify();
    template <typename T> void aluOp(int kind, int form);
    template <typename T> void aluImmediate(T b);
    template <typename T> void shiftGroup(uint8_t op);
    template <typename T> void group3();
    template <typename T> void incDec();
    template <typename W> void group5();
    template <typename T, typename W> void stringOp(uint8_t op);
    template <typename W> void bitTest(int op, bool immediate);
    template <typename W> void enter();
    template <typename W> void selectorChecks(uint8_t op);
    template <typename W> void systemGroup();
    void moveSpecial(uint8_t op);
    void setCr0(uint32_t v);
    void escape(uint8_t op);
    bool coprocessorBusy();

    // --- timing -----------------------------------------------------------
    int finishTiming() const { return duration(clocks_, busCycles_, length_); }
    int duration(int clocks, int busCycles, int length) const;
    // The clocks of an 80486 for an instruction, without those for prefixes and an index
    // register. `op` is 1xxh after 0Fh. The code above counts for an 80386; where it knows
    // both processors already the answer is kCounted, and where neither, kEstimated.
    static int clocks486(unsigned op, int reg, bool memory, bool taken);
    static constexpr int kCounted = -1, kEstimated = -2;
    void settle486();
    void estimate486() { if (is486_) clocks_ = clocks_ * 2 / 3; }
    struct StringClocks {
        uint8_t once, each, start;  // alone, for each time it is repeated, and once more for that
    };
    const StringClocks &stringClocks(uint8_t op) const;
    // Of a multiplication, without those for the bits of the multiplier.
    int multiplyClocks(bool memory) const { return is486_ ? 10 : memory ? 9 : 6; }

    void beginInstruction();
    int runInstruction();
    int repeatString(int budget);
    int repeatBlock(int budget);

    // Undo log for faulting instructions: the registers are saved before every
    // instruction, the rest only by those that change it before they are done.
    void checkpoint() { saved_ = s; savedAll_ = true; }
    void rollBack();

    CpuBus &bus_;
    Fpu *fpu_ = nullptr;
    bool is486_ = false;
    uint16_t signature_ = 0x0308;     // component and revision: an 80386DX, stepping D1
    bool heldBusy_ = false;
    int waitStates_ = 0;
    std::array<TlbEntry, kTlbSize> tlb_{};
    // The page instructions are being fetched from.
    uint32_t codePage_ = 1;
    const uint8_t *code_ = nullptr;

    bool halted_ = false, shutdown_ = false;
    bool inhibitInterrupts_ = false;  // one-instruction shadow after MOV SS / POP SS / STI
    bool inRep_ = false;              // between iterations of a REP string op
    bool waiting_ = false;            // the instruction found the 80387 busy

    // Per-instruction state.
    State saved_{};
    bool savedAll_ = false;
    uint32_t savedRegs_[8] = {};
    uint32_t savedFlags_ = 0;
    uint32_t startIp_ = 0;
    int length_ = 0;
    bool lock_ = false;
    bool operand32_ = false, address32_ = false;
    int segOverride_ = -1;
    enum { RepNone, RepNz, RepZ } rep_ = RepNone;
    int mod_ = 0, reg_ = 0, rm_ = 0;
    int eaSeg_ = 0;
    uint32_t eaOff_ = 0;
    int clocks_ = 0;
    int extraClocks_ = 0;    // the part of them that settle486() keeps
    int busCycles_ = 0;
    unsigned opcode_ = 0;    // as for clocks486()
    bool taken_ = false;     // it was a jump, and has jumped
    uint8_t stringOp_ = 0;   // the opcode of a repeated string instruction
    uint32_t repEnd_ = 0;    // the address after it

    // What code made by the recompiler reads and writes besides the state above.
    struct FastTlbEntry {
        uint32_t readPage = kNoPage, writePage = kNoPage;  // linear; kNoPage if accesses have to take the long way
        uint64_t addend = 0;                   // from linear to host addresses
    };
    struct FastSegment {
        int64_t readLimit = -1, writeLimit = -1;  // -1 if accesses have to take the long way
        uint32_t base = 0;
    };
    struct Generated {
        FastTlbEntry tlb[2][kTlbSize];  // for the supervisor and for level 3
        FastSegment seg[6];
        uint32_t mode = 0;       // what the current code was translated for
        int32_t left = 0;        // clocks
        uint32_t flags = 0;      // arithmetic flags: OF in bit 0, the low byte of EFLAGS in bits 8-15
        uint32_t deferred = 0;   // these operands still have to be turned into flags
        uint32_t operandA = 0, operandB = 0, operandC = 0;
        uint32_t scratch = 0;
        uint32_t eip = 0, next = 0, before = 0, cost = 0;  // for a call to the interpreter
        int32_t link = -1;       // the jump that left the generated code
        bool leave = false;      // translated code may not go on
        bool yield = false;      // the board has to look at its devices
    };
    Generated gen_;
    std::unique_ptr<Recompiler386> recompiler_;
};

} // namespace fb

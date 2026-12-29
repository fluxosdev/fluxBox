#include "recompiler386.h"

#if defined(__x86_64__) || defined(_M_X64)
#define FLUXBOX_X64_HOST 1
#endif

#ifdef FLUXBOX_X64_HOST

#include "x64_assembler.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#endif

namespace fb {

using namespace x64;
using C = Cpu386;

namespace {
constexpr size_t kMemory = size_t(16) << 20;  // for translated code
constexpr size_t kBlockSpace = size_t(96) << 10;  // more than one block can take
constexpr size_t kMaxInstructions = 64;           // in a block
constexpr uint32_t kPageMask = 0xFFFFF000;

// Changes to an operand within this many clocks that make it count as variable.
constexpr int kManyChanges = 8;
constexpr int64_t kChangeWindow = 10'000'000;

// Bits of Generated::mode. The rest changes when old jumps are no longer valid.
constexpr uint32_t BigCode = 1, BigStack = 2, User = 4;
constexpr uint32_t Limited = 8;  // the code segment ends before the largest possible address
constexpr uint32_t FlatEs = 0x10, FlatSs = 0x20, FlatDs = 0x40;  // all 4 GB, from address 0
constexpr uint32_t Aligned = 0x80;  // operands have to be, or there is an exception
constexpr uint32_t ModeBits = 0xFF, Generation = 0x100;

// Generated::deferred: 0, or one of these with the operand size in bits 4 and up.
enum Deferred : uint32_t { None, Multiply, SignedMultiply, SignedDivide };

// The registers of the translated code. The program's are R8 to R15, and RAX, RCX,
// RDX and RSI are for anything.
constexpr Reg kCpu = RBP, kFlags = RBX, kLeft = RDI;
constexpr int guest(int reg) { return R8 + reg; }

constexpr uint32_t kArithmetic = C::CF | C::PF | C::AF | C::ZF | C::SF | C::OF;
// Bits of Generated::flags.
constexpr uint32_t kOf = 1, kCf = 0x100, kPf = 0x400, kAf = 0x1000, kZf = 0x4000, kSf = 0x8000;

void *allocate(size_t size)
{
#ifdef _WIN32
    return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
#else
    void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#endif
}

void release(void *p, size_t size)
{
#ifdef _WIN32
    (void)size;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, size);
#endif
}

bool overlaps(const Recompiled386 &b, uint32_t start, uint32_t offset, uint32_t size)
{
    for (uint32_t i = 0; i < size; ++i) {
        const uint32_t at = offset + i - start;
        if (at < b.size && std::none_of(b.gaps.begin(), b.gaps.end(),
                                        [at](const Recompiled386::Gap &g) { return at - g.at < g.size; }))
            return true;
    }
    return false;
}
} // namespace

// ---------------------------------------------------------------------------
// Translation of one block
// ---------------------------------------------------------------------------

class Compiler386 {
public:
    Compiler386(Recompiler386 &r, Recompiled386 &block, uint32_t limit)
        : r_(r), cpu_(r.cpu_), block_(block), limit_(limit), waits_(r.cpu_.waitStates_)
    {
        a_.p = r.next_;
    }

    // Fills in the block and moves Recompiler386::next_ behind its code.
    void compile();

private:
    enum class Kind { Normal, Ends, Interpret, Sync };

    struct Insn {
        uint32_t eip = 0;
        uint8_t length = 0;
        unsigned op = 0;  // 0F xx is 1xxh
        Kind kind = Kind::Normal;
        bool wide = false, wideAddress = false, lock = false, repeat = false, hasModRm = false;
        int override = -1, prefixes = 0;
        int mod = 3, reg = 0, rm = 0;
        int base = -1, index = -1, scale = 0, seg = C::DS;
        uint32_t disp = 0, imm = 0;
        int dispSize = 0, immSize = 0;
        const uint8_t *dispAt = nullptr, *immAt = nullptr;  // set if the program keeps changing it
        bool flagsNeeded = true;                            // after the instruction

        uint32_t next() const { return eip + length; }
        bool memory() const { return hasModRm && mod != 3; }
        int size() const { return wide ? 4 : 2; }
        int opSize() const { return op & 1 ? size() : 1; }
        bool patched() const { return dispAt || immAt; }
    };

    // Code that is rarely needed goes behind the rest of the block.
    struct Access {  // did not hit the translation cache
        uint8_t *site;
        const uint8_t *resume;
        size_t insn;
        int size;
        int extra;  // how often it is used, and later the clocks it costs if not aligned
        bool write, user, final;
    };
    struct Bail {  // to the interpreter
        std::vector<uint8_t *> sites;
        const uint8_t *resume = nullptr;  // null if the block ends there
        int before = 0, cost = 0;
        uint32_t deferred = 0;
    };
    struct Exit {
        uint8_t *site;
        uint32_t target;
        int link;  // -1: out of time
    };

    // How an instruction treats the arithmetic flags, and whether it may stop halfway.
    enum class Use { Sets, Ignores, Partial, Observes };

    bool decode(Insn &i, uint32_t offset);
    Use use(const Insn &i) const;

    template <typename T> Operand field(const T &member) const
    {
        return at(kCpu, int32_t(reinterpret_cast<const char *>(&member) - reinterpret_cast<const char *>(&cpu_)));
    }
    int32_t displacement(const void *member) const
    {
        return int32_t(static_cast<const char *>(member) - reinterpret_cast<const char *>(&cpu_));
    }
    bool mode(uint32_t bit) const { return block_.mode & bit; }
    int cost(int clocks, int bus, int length) const { return cpu_.duration(clocks, bus, length); }
    // How long an instruction takes, given what it takes on an 80386.
    int cost(const Insn &i, int clocks, int bus, bool taken = false) const
    {
        if (cpu_.is486_) {
            const int fixed = C::clocks486(i.op, i.reg, i.memory(), taken);
            clocks = fixed >= 0 ? fixed + i.prefixes + (i.index >= 0 && i.wideAddress)
                     : fixed == C::kEstimated ? clocks * 2 / 3 : clocks;
        }
        return cost(clocks, bus, i.length);
    }

    void bail(uint8_t *site) { bails_[current_].sites.push_back(site); }
    void address(const Insn &i);
    void access(int seg, int size, bool write, int accesses = 1, bool final = true);
    void stackAddress(int offset);
    void setStack(int offset);
    void setIndexed(const Insn &i, int reg, int from);
    void accessRm(const Insn &i, int size, bool write, int accesses = 1, bool final = true)
    {
        address(i);
        access(i.seg, size, write, accesses, final);
    }
    int source(int reg, int size, int temporary);
    void setGuest(int reg, int size, int from);
    void loadImm(const Insn &i, int to);
    void loadRm(const Insn &i, int size, int to, bool final = true);

    void saveFlags(const Insn &i, bool logic = false);
    void settleFlags();
    void hostFlags();
    Condition condition(int cc);
    void carryIn() { settleFlags(); a_.bitImm(4, 4, kFlags, 8); }
    void mergeCarryAndOverflow();
    // Leaves computing the flags to whoever needs them. The operands have been stored.
    void defer(const Insn &i, uint32_t kind, int size)
    {
        deferred_ = i.flagsNeeded ? kind | uint32_t(size) << 4 : 0;
        live_ = false;
    }

    bool translate(const Insn &i);
    void aluOp(const Insn &i, int kind, int form);
    void aluImmediate(const Insn &i, int kind, int size);
    bool shift(const Insn &i);
    bool shiftCountFits(const Insn &i) const;
    bool doubleShift(const Insn &i);
    bool bitTest(const Insn &i);
    bool multiplies(const Insn &i) const;
    void multiplySteps(int size, bool isSigned);
    void multiply(const Insn &i);
    void multiplyInto(const Insn &i);
    void divide(const Insn &i);
    void string(const Insn &i);
    void push(int reg, int size);
    void exchange(const Insn &i, int size);

    void leaveIfLate(uint32_t target);
    void exitTo(uint32_t target, int clocks);
    void prepareTarget(const Insn &i);
    void exitIndirect(int clocks);
    bool checkTarget(uint32_t target);
    void finish();

    Recompiler386 &r_;
    Cpu386 &cpu_;
    Recompiled386 &block_;
    const uint32_t limit_;
    const int waits_;
    Assembler a_;
    std::vector<Insn> code_;
    std::vector<Bail> bails_;
    std::vector<Access> accesses_;
    std::vector<Exit> exits_;
    size_t current_ = 0;
    int spent_ = 0;           // clocks of the instructions so far
    int clocks_ = 0;          // of the current one
    bool variable_ = false;   // and they are not known in advance
    bool live_ = false;       // the host's flags are the program's
    uint32_t deferred_ = 0;
};

// --- decoding --------------------------------------------------------------

bool Compiler386::decode(Insn &i, uint32_t offset)
{
    const uint8_t *const page = block_.page->host;
    const uint32_t start = offset;
    const bool big = mode(BigCode);
    bool fits = true;
    auto fetch = [&]() -> uint8_t {
        if (offset >= 0x1000 || offset - start >= 15) {
            fits = false;
            return 0;
        }
        return page[offset++];
    };
    auto constant = [&](int size, bool extend, const uint8_t *&changing) {
        const uint32_t from = offset;
        uint32_t v = 0;
        for (int b = 0; b < size; ++b)
            v |= uint32_t(fetch()) << (b * 8);
        if (fits && r_.changesOften(*block_.page, from, uint32_t(size)))
            changing = page + from;
        return !extend ? v : size == 1 ? uint32_t(int32_t(int8_t(v))) : size == 2 ? uint32_t(int32_t(int16_t(v))) : v;
    };

    i.wide = i.wideAddress = big;
    for (bool prefix = true; prefix && fits;) {
        i.op = fetch();
        switch (i.op) {
        case 0x26: i.override = C::ES; break;
        case 0x2E: i.override = C::CS; break;
        case 0x36: i.override = C::SS; break;
        case 0x3E: i.override = C::DS; break;
        case 0x64: i.override = C::FS; break;
        case 0x65: i.override = C::GS; break;
        case 0x66: i.wide = !big; break;
        case 0x67: i.wideAddress = !big; break;
        case 0xF0: i.lock = true; break;
        case 0xF2: case 0xF3: i.repeat = true; break;
        default: prefix = false; break;
        }
        i.prefixes += prefix;
    }
    if (i.op == 0x0F)
        i.op = 0x100u | fetch();
    const unsigned op = i.op;
    const int size = i.size();
    int more = 0;  // bytes
    auto in = [op](unsigned from, unsigned to) { return op >= from && op <= to; };

    // What follows the opcode, and who executes the instruction.
    if (op < 0x40 && (op & 7) < 6) {
        i.hasModRm = (op & 7) < 4;
        i.immSize = (op & 7) == 4 ? 1 : (op & 7) == 5 ? size : 0;
    } else if (in(0x70, 0x7F) || in(0xE0, 0xE3) || op == 0xEB) {
        i.immSize = 1;
        i.kind = Kind::Ends;
    } else if (op == 0xE8 || op == 0xE9 || in(0x180, 0x18F)) {
        i.immSize = size;
        i.kind = Kind::Ends;
    } else if (in(0x80, 0x83) || op == 0xC0 || op == 0xC1 || op == 0xC6 || op == 0xC7 || op == 0x69 || op == 0x6B) {
        i.hasModRm = true;
        i.immSize = op == 0x81 || op == 0xC7 || op == 0x69 ? size : 1;
    } else if (in(0x84, 0x8F) || in(0xD0, 0xD3) || op == 0x62 || op == 0x63 || op == 0xC4 || op == 0xC5 || in(0xF6, 0xF7)
               || in(0xFE, 0xFF)) {
        i.hasModRm = true;
    } else if (in(0xD8, 0xDF)) {
        i.hasModRm = true;
    } else if (op == 0x68 || op == 0xA9 || in(0xB8, 0xBF)) {
        i.immSize = size;
    } else if (op == 0x6A || op == 0xA8 || in(0xB0, 0xB7) || op == 0xD4 || op == 0xD5) {
        i.immSize = 1;
    } else if (in(0xA0, 0xA3)) {
        i.dispSize = i.wideAddress ? 4 : 2;
    } else if (op == 0xC2 || op == 0xC3) {
        i.immSize = op == 0xC2 ? 2 : 0;
        i.kind = Kind::Ends;
    } else if (op == 0xC8) {
        i.immSize = 2;
        more = 1;
    } else if (in(0x6C, 0x6F) || in(0xE4, 0xE7) || in(0xEC, 0xEF)) {  // ports
        i.immSize = in(0xE4, 0xE7) ? 1 : 0;
        i.kind = Kind::Sync;
    } else if (op == 0x9A || op == 0xEA) {
        i.immSize = size;
        more = 2;
        i.kind = Kind::Interpret;
    } else if (op == 0xCA || op == 0xCD) {
        i.immSize = op == 0xCA ? 2 : 1;
        i.kind = Kind::Interpret;
    } else if (op == 0x17 || op == 0x9D || op == 0xCB || op == 0xCC || op == 0xCE || op == 0xCF || op == 0xF1
               || op == 0xF4 || op == 0xFB) {
        i.kind = Kind::Interpret;
    } else if (op > 0xFF) {
        const bool new486 = cpu_.is486_ && (in(0x1B0, 0x1B1) || in(0x1C0, 0x1C1) || in(0x1C8, 0x1CF));
        i.hasModRm = op <= 0x103 || in(0x120, 0x126) || in(0x190, 0x19F) || (in(0x1A3, 0x1BF) && op != 0x1A8 && op != 0x1A9)
                     || in(0x1C0, 0x1C1);
        i.immSize = op == 0x1BA || op == 0x1A4 || op == 0x1AC ? 1 : 0;
        const bool known = in(0x100, 0x103) || in(0x190, 0x19F) || in(0x1A0, 0x1A1) || in(0x1A3, 0x1A5) || in(0x1A8, 0x1A9)
                           || in(0x1AB, 0x1AD) || op == 0x1AF || in(0x1B2, 0x1B7) || in(0x1BA, 0x1BF) || new486;
        if (!known || op == 0x1B2)
            i.kind = Kind::Interpret;  // control registers, LSS, invalid ones
    }

    if (i.hasModRm) {
        const uint8_t b = fetch();
        i.mod = b >> 6;
        i.reg = b >> 3 & 7;
        i.rm = b & 7;
        int displacement = i.mod == 1 ? 1 : i.mod == 2 ? i.wideAddress ? 4 : 2 : 0;
        if (i.mod != 3 && i.wideAddress) {
            i.base = i.rm;
            if (i.rm == 4) {
                const uint8_t sib = fetch();
                i.base = sib & 7;
                i.index = sib >> 3 & 7;
                i.scale = sib >> 6;
                if (i.index == 4)
                    i.index = -1;
            }
            if (i.base == 5 && i.mod == 0) {
                i.base = -1;
                displacement = 4;
            }
            if (i.base == C::ESP || i.base == C::EBP)
                i.seg = C::SS;
        } else if (i.mod != 3) {
            static constexpr int bases[] = {C::EBX, C::EBX, C::EBP, C::EBP, C::ESI, C::EDI, C::EBP, C::EBX};
            static constexpr int indexes[] = {C::ESI, C::EDI, C::ESI, C::EDI, -1, -1, -1, -1};
            i.base = bases[i.rm];
            i.index = indexes[i.rm];
            if (i.rm == 6 && i.mod == 0) {
                i.base = -1;
                displacement = 2;
            }
            if (i.base == C::EBP)
                i.seg = C::SS;
        }
        i.dispSize = displacement;

        const int group = i.reg;
        if ((op == 0xF6 || op == 0xF7) && group < 2)
            i.immSize = op == 0xF6 ? 1 : size;
        if (op == 0xFF && (group == 2 || group == 4))
            i.kind = Kind::Ends;
        if ((op == 0xFF && (group == 3 || group == 5 || group == 7)) || (op == 0xFE && group > 1)
            || (op == 0x8E && group == C::SS) || (op == 0x100 && (group == 2 || group == 3))
            || (op == 0x101 && group != 0 && group != 1 && group != 4))
            i.kind = Kind::Interpret;
    }
    if (i.override >= 0)
        i.seg = i.override;
    if (i.dispSize)
        i.disp = constant(i.dispSize, i.dispSize == 1 || !i.wideAddress, i.dispAt);
    if (i.immSize)
        i.imm = constant(i.immSize, true, i.immAt);
    for (; more > 0; --more)
        fetch();
    if (i.lock && i.kind != Kind::Sync)
        i.kind = Kind::Interpret;
    i.length = uint8_t(offset - start);
    if (!fits || i.eip > limit_ || limit_ - i.eip < i.length - 1u)
        return false;

    // An instruction that itself changes all the time is not worth translating.
    return !r_.changesOften(*block_.page, start, i.length - uint32_t(i.dispSize + i.immSize));
}

bool Compiler386::shiftCountFits(const Insn &i) const
{
    const unsigned count = i.op < 0xD0 ? i.imm & 0x1F : 1;
    // SHL and SHR of small operands by more than their size have results of their own.
    return !i.immAt && count && (i.reg < 4 || i.reg == 7 || count < unsigned(i.opSize()) * 8);
}

// The time a multiplication takes depends on its operands. That is only simple if the
// bus is never what holds it up.
bool Compiler386::multiplies(const Insn &i) const
{
    const int clocks = (i.memory() ? 3 : 0) + (i.index >= 0 && i.wideAddress ? 1 : 0) + 6 + 3;
    const int most = i.memory() ? 2 : 0;
    return !i.immAt && cost(clocks, most, i.length) == clocks + most * waits_;
}

Compiler386::Use Compiler386::use(const Insn &i) const
{
    if (i.kind != Kind::Normal || i.memory() || i.patched())
        return Use::Observes;
    const unsigned op = i.op;
    if (op < 0x40 && (op & 7) < 6)
        return op >> 3 == 2 || op >> 3 == 3 ? Use::Observes : Use::Sets;
    if (op >= 0x80 && op <= 0x83)
        return i.reg == 2 || i.reg == 3 ? Use::Observes : Use::Sets;
    if ((op >= 0x40 && op < 0x50) || op == 0xFE || (op == 0xFF && i.reg < 2))
        return Use::Partial;
    if ((op >= 0x88 && op <= 0x8B) || op == 0x86 || op == 0x87 || op == 0x8C || (op >= 0x90 && op <= 0x99)
        || (op >= 0xB0 && op <= 0xBF) || op == 0xFC || op == 0xFD || op == 0x1B6 || op == 0x1B7 || op == 0x1BE || op == 0x1BF)
        return op == 0x8C && i.reg > 5 ? Use::Observes : Use::Ignores;
    if (op >= 0x1C8 && op <= 0x1CF)
        return i.wide ? Use::Ignores : Use::Observes;
    switch (op) {
    case 0x84: case 0x85: case 0xA8: case 0xA9: return Use::Sets;
    case 0xF6: case 0xF7:
        if (i.reg == 4 || i.reg == 5)
            return multiplies(i) ? Use::Sets : Use::Observes;
        return i.reg < 2 || i.reg == 3 ? Use::Sets : i.reg == 2 ? Use::Ignores : Use::Observes;
    case 0x69: case 0x6B: case 0x1AF: return multiplies(i) ? Use::Sets : Use::Observes;
    case 0xC0: case 0xC1: case 0xD0: case 0xD1:
        return !shiftCountFits(i) || i.reg == 2 || i.reg == 3 ? Use::Observes : i.reg < 2 ? Use::Partial : Use::Sets;
    default: return Use::Observes;
    }
}

// --- operands --------------------------------------------------------------

// The offset of the memory operand, in EAX.
void Compiler386::address(const Insn &i)
{
    if (i.index >= 0 && i.wideAddress)
        ++clocks_;
    int base = i.base < 0 ? -1 : guest(i.base);
    int index = i.index < 0 ? -1 : guest(i.index);
    int scale = i.scale;
    if (index < 0 && scale) {  // without an index the scale applies to the base
        index = base;
        base = -1;
    }
    uint32_t disp = i.disp;
    if (i.dispAt) {
        a_.movImm64(RCX, uint64_t(reinterpret_cast<uintptr_t>(i.dispAt)));
        if (i.dispSize == 4)
            a_.mov(4, RCX, at(RCX));
        else
            a_.movsx(4, RCX, at(RCX), i.dispSize);
        if (base >= 0)
            a_.alu(ADD, 4, RCX, base);
        base = RCX;
        disp = 0;
    }
    if (base < 0 && index < 0)
        a_.movImm(RAX, i.wideAddress ? disp : disp & 0xFFFF);
    else if (index < 0 && !disp)
        i.wideAddress ? a_.mov(4, RAX, base) : a_.movzx(4, RAX, base, 2);
    else
        a_.lea(4, RAX, at(base, index, scale, int32_t(disp)));
    if (!i.wideAddress && (index >= 0 || disp || i.dispAt))
        a_.movzx(4, RAX, RAX, 2);
}

// Turns the offset in EAX into a host address in RAX. Everything that needs more than
// adding to it is left to code out of the way, or to the interpreter. `accesses` is how
// often the instruction uses the address. Unless this is `final`, it may still bail out.
void Compiler386::access(int seg, int size, bool write, int accesses, bool final)
{
    const uint32_t flat = seg == C::ES ? FlatEs : seg == C::SS ? FlatSs : seg == C::DS ? FlatDs : 0;
    if (!mode(flat)) {
        const C::FastSegment &g = cpu_.gen_.seg[seg];
        const Operand limit = field(write ? g.writeLimit : g.readLimit);
        if (size > 1) {
            a_.lea(8, RCX, at(RAX, size - 1));
            a_.alu(CMP, 8, RCX, limit);
        } else {
            a_.alu(CMP, 8, RAX, limit);
        }
        bail(a_.jcc(G));
        a_.alu(ADD, 4, RAX, field(g.base));
    }
    const bool user = mode(User);
    const C::FastTlbEntry &e = cpu_.gen_.tlb[user][0];
    static_assert(sizeof(C::FastTlbEntry) == 16 && C::kTlbSize == 512);
    a_.mov(4, RCX, RAX);
    a_.shift(SHR, 4, RCX, 8);
    a_.aluImm(AND, 4, RCX, 0x1FF0);
    a_.mov(4, RDX, RAX);
    a_.aluImm(AND, 4, RDX, kPageMask | uint32_t(size - 1));
    a_.alu(CMP, 4, RDX, at(kCpu, RCX, 0, displacement(write ? &e.writePage : &e.readPage)));
    uint8_t *const site = a_.jcc(NE);
    a_.alu(ADD, 8, RAX, at(kCpu, RCX, 0, displacement(&e.addend)));
    accesses_.push_back({site, a_.p, current_, size, accesses, write, user, final});
    live_ = false;
}

// The address `offset` bytes from the top of the stack, in EAX.
void Compiler386::stackAddress(int offset)
{
    a_.lea(4, RAX, at(guest(C::ESP), offset));
    if (!mode(BigStack))
        a_.movzx(4, RAX, RAX, 2);
}

void Compiler386::setStack(int offset)
{
    a_.lea(mode(BigStack) ? 4 : 2, guest(C::ESP), at(guest(C::ESP), offset));
}

// ESI, EDI and so on, or their lower halves.
void Compiler386::setIndexed(const Insn &i, int reg, int from) { a_.mov(i.wideAddress ? 4 : 2, guest(reg), from); }

// A host register with the value of a register of the program. AH to BH need the
// temporary one, and change the host's flags.
int Compiler386::source(int reg, int size, int temporary)
{
    if (size > 1 || reg < 4)
        return guest(reg);
    a_.mov(4, temporary, guest(reg & 3));
    a_.shift(SHR, 4, temporary, 8);
    live_ = false;
    return temporary;
}

void Compiler386::setGuest(int reg, int size, int from)
{
    if (size > 1 || reg < 4) {
        a_.mov(size, guest(reg), from);
        return;
    }
    if (from == guest(reg & 3)) {  // which is about to be turned
        a_.mov(4, RCX, from);
        from = RCX;
    }
    a_.shift(ROR, 4, guest(reg & 3), 8);
    a_.mov(1, guest(reg & 3), from);
    a_.shift(ROL, 4, guest(reg & 3), 8);
    live_ = false;
}

void Compiler386::loadImm(const Insn &i, int to)
{
    if (!i.immAt) {
        a_.movImm(to, i.imm);
        return;
    }
    a_.movImm64(to, uint64_t(reinterpret_cast<uintptr_t>(i.immAt)));
    if (i.immSize == 4)
        a_.mov(4, to, at(to));
    else
        a_.movsx(4, to, at(to), i.immSize);
}

// The value of the register or memory operand; the bits above it are undefined.
void Compiler386::loadRm(const Insn &i, int size, int to, bool final)
{
    if (i.memory()) {
        accessRm(i, size, false, 1, final);
        size == 4 ? a_.mov(4, to, at(RAX)) : a_.movzx(4, to, at(RAX), size);
        return;
    }
    if (const int from = source(i.rm, size, to); from != to)
        a_.mov(4, to, from);
}

// --- flags -----------------------------------------------------------------

// Keeps the flags of the host instruction just emitted.
void Compiler386::saveFlags(const Insn &i, bool logic)
{
    deferred_ = 0;
    live_ = false;
    if (!i.flagsNeeded)
        return;
    a_.lahf();
    a_.setcc(O, RAX);
    a_.mov(4, kFlags, RAX);
    if (logic && !r_.logicClearsAf_)
        a_.aluImm(AND, 4, kFlags, ~kAf);
    else
        live_ = true;
}

// Makes sure that the flags are in their register.
void Compiler386::settleFlags()
{
    if (!deferred_)
        return;
    a_.storeImm(4, field(cpu_.gen_.deferred), deferred_);
    a_.call(r_.flags_);
    deferred_ = 0;
}

void Compiler386::hostFlags()
{
    if (live_)
        return;
    settleFlags();
    a_.mov(4, RAX, kFlags);
    a_.aluImm(ADD, 1, RAX, 0x7F);
    a_.sahf();
}

// Emits a test for one of the 386's conditions; returns what to ask the host for.
Condition Compiler386::condition(int cc)
{
    if (live_)
        return Condition(cc);
    settleFlags();
    static constexpr uint32_t masks[] = {kOf, kCf, kZf, kCf | kZf, kSf, kPf};
    if (cc >= 12) {
        hostFlags();
        return Condition(cc);
    }
    a_.testImm(4, kFlags, masks[cc >> 1]);
    return cc & 1 ? E : NE;
}

// The host's carry and overflow replace those of the program; the rest stays.
void Compiler386::mergeCarryAndOverflow()
{
    a_.setcc(B, RCX);
    a_.setcc(O, RAX);
    a_.aluImm(AND, 4, kFlags, ~(kCf | 0xFFu));
    a_.movzx(4, RCX, RCX, 1);
    a_.shift(SHL, 4, RCX, 8);
    a_.movzx(4, RAX, RAX, 1);
    a_.alu(OR, 4, kFlags, RCX);
    a_.alu(OR, 4, kFlags, RAX);
    live_ = false;
}

// --- instructions ----------------------------------------------------------

// form: 0 to memory or register, 1 to register, 2 accumulator with a constant
void Compiler386::aluOp(const Insn &i, int kind, int form)
{
    const Alu op = Alu(kind);
    const int size = i.opSize();
    const bool compare = kind == 7, logic = kind == 1 || kind == 4 || kind == 6, carry = kind == 2 || kind == 3;
    if (form == 2) {
        clocks_ += 2;
        if (carry)
            settleFlags();
        if (i.immAt) {
            loadImm(i, RCX);
            if (carry) carryIn();
            a_.alu(op, size, guest(C::EAX), RCX);
        } else {
            if (carry) carryIn();
            a_.aluImm(op, size, guest(C::EAX), i.imm);
        }
        saveFlags(i, logic);
        return;
    }
    if (carry)
        settleFlags();
    const bool mem = i.memory();
    clocks_ += !mem ? 2 : form == 1 ? 6 : compare ? 5 : 7;
    if (form == 0 && mem) {
        accessRm(i, size, !compare, compare ? 1 : 2);
        const int from = source(i.reg, size, RCX);
        if (carry) carryIn();
        a_.aluStore(op, size, at(RAX), from);
        saveFlags(i, logic);
        return;
    }
    const int to = form == 0 ? i.rm : i.reg;
    if (mem)
        accessRm(i, size, false);
    const Operand from = mem ? at(RAX) : Operand(source(form == 0 ? i.reg : i.rm, size, RCX));
    const int target = source(to, size, RDX);
    if (carry) carryIn();
    a_.alu(op, size, target, from);
    saveFlags(i, logic);
    if (!compare && target == RDX)
        setGuest(to, 1, RDX);
}

void Compiler386::aluImmediate(const Insn &i, int kind, int size)
{
    const Alu op = Alu(kind);
    const bool compare = kind == 7, logic = kind == 1 || kind == 4 || kind == 6, carry = kind == 2 || kind == 3;
    clocks_ += !i.memory() ? 2 : compare ? 5 : 7;
    if (carry)
        settleFlags();
    if (i.memory())
        accessRm(i, size, !compare, compare ? 1 : 2);
    if (i.immAt)
        loadImm(i, RCX);
    const int target = i.memory() ? RAX : source(i.rm, size, RDX);
    if (carry) carryIn();
    const Operand to = i.memory() ? at(RAX) : Operand(target);
    if (i.immAt)
        a_.aluStore(op, size, to, RCX);
    else
        a_.aluImm(op, size, to, i.imm);
    saveFlags(i, logic);
    if (!compare && target == RDX)
        setGuest(i.rm, 1, RDX);
}

bool Compiler386::shift(const Insn &i)
{
    const bool byCl = i.op >= 0xD2;
    const int size = i.opSize(), bits = size * 8;
    if (!byCl && !shiftCountFits(i))
        return false;
    const int count = i.op < 0xD0 ? int(i.imm & 0x1F) : 1;
    const auto op = Shift(i.reg);
    const bool through = i.reg == 2 || i.reg == 3;
    const bool tooFar = byCl && size < 4 && i.reg >= 4 && i.reg != 7;  // is possible
    clocks_ += (i.memory() ? 7 : 3) + (through ? 6 : 0);

    if (i.reg < 4 || byCl)
        settleFlags();
    if (i.memory())
        accessRm(i, size, true, 2, !tooFar);
    const int target = i.memory() ? RAX : source(i.rm, size, RDX);
    const Operand to = i.memory() ? at(RAX) : Operand(target);
    uint8_t *skip = nullptr;
    if (byCl) {
        a_.mov(4, RCX, guest(C::ECX));
        a_.aluImm(AND, 4, RCX, 0x1F);
        skip = a_.jcc(E);
        if (tooFar) {
            a_.aluImm(CMP, 4, RCX, uint32_t(bits));
            bail(a_.jcc(AE));
        }
    }
    // With the last position on its own the overflow flag is right for any count.
    if (byCl) {
        a_.incDec(true, 4, RCX);
        if (through) carryIn();
        a_.shiftCl(op, size, to);
        a_.shift(op, size, to, 1);
    } else {
        if (through) carryIn();
        if (count > 1 && i.flagsNeeded) {
            a_.shift(op, size, to, count - 1);
            a_.shift(op, size, to, 1);
        } else {
            a_.shift(op, size, to, count);
        }
    }
    if (i.reg < 4) {
        if (i.flagsNeeded)
            mergeCarryAndOverflow();
    } else {
        saveFlags(i);
        if (i.flagsNeeded)
            a_.aluImm(OR, 4, kFlags, kAf);
    }
    if (target == RDX)
        setGuest(i.rm, 1, RDX);
    if (skip)
        a_.bind(skip);
    live_ = false;
    return true;
}

// SHLD and SHRD of registers by a constant.
bool Compiler386::doubleShift(const Insn &i)
{
    const uint32_t count = i.imm & 0x1F;
    if (i.memory() || !i.wide || i.immAt || !count)
        return false;
    clocks_ += 3;
    const bool left = i.op == 0x1A4;
    a_.encode(4, i.op, guest(i.reg), guest(i.rm));
    a_.byte(uint8_t(count));
    saveFlags(i);
    if (!i.flagsNeeded)
        return true;
    // Overflow: whether the last position changed the sign.
    a_.mov(4, RCX, guest(i.rm));
    if (left) {
        a_.shift(SHR, 4, RCX, 31);
        a_.mov(4, RDX, kFlags);
        a_.shift(SHR, 4, RDX, 8);
        a_.alu(XOR, 4, RCX, RDX);
        a_.aluImm(AND, 4, RCX, 1);
    } else {
        a_.alu(ADD, 4, RCX, RCX);
        a_.setcc(O, RCX);
        a_.movzx(4, RCX, RCX, 1);
    }
    a_.aluImm(AND, 4, kFlags, 0xFF00);
    a_.alu(OR, 4, kFlags, RCX);
    a_.aluImm(OR, 4, kFlags, kAf);
    live_ = false;
    return true;
}

bool Compiler386::bitTest(const Insn &i)
{
    const bool immediate = i.op == 0x1BA;
    const int op = immediate ? i.reg : int(i.op >> 3 & 7);
    if (i.memory() || i.immAt || op < 4)
        return false;
    const int size = i.size(), bit = int(i.imm) & (size * 8 - 1);
    clocks_ += 3;
    settleFlags();
    a_.mov(4, RDX, guest(i.rm));  // turned until the bit is the lowest one
    if (!immediate)
        a_.mov(4, RCX, guest(i.reg));
    if (op > 4)
        immediate ? a_.bitImm(op, size, guest(i.rm), bit) : a_.bit(op, size, guest(i.rm), RCX);
    live_ = false;
    if (!i.flagsNeeded)
        return true;
    if (!immediate)
        a_.shiftCl(ROR, size, RDX);
    else if (bit)
        a_.shift(ROR, size, RDX, bit);
    a_.mov(4, RCX, RDX);
    a_.alu(ADD, size, RCX, RCX);  // overflows if the two highest bits differ
    a_.setcc(O, RAX);
    a_.aluImm(AND, 4, kFlags, ~(kCf | 0xFFu));
    a_.movzx(4, RAX, RAX, 1);
    a_.aluImm(AND, 4, RDX, 1);
    a_.shift(SHL, 4, RDX, 8);
    a_.alu(OR, 4, kFlags, RAX);
    a_.alu(OR, 4, kFlags, RDX);
    return true;
}

// Takes the clocks for the bits of the multiplier in ECX, which has been extended to
// 32 bits, except the one that clocks_ has to include.
void Compiler386::multiplySteps(int size, bool isSigned)
{
    variable_ = true;
    if (!isSigned) {
        a_.aluImm(OR, 4, RCX, 4);
        a_.encode(4, 0x1BD, RAX, RCX);  // BSR
        a_.alu(SUB, 4, kLeft, RAX);
        return;
    }
    a_.mov(4, RDX, RCX);
    a_.shift(SAR, 4, RDX, 31);
    a_.mov(4, RSI, RCX);
    a_.alu(XOR, 4, RCX, RDX);
    a_.alu(SUB, 4, RCX, RDX);
    a_.aluImm(OR, 4, RCX, 4);
    a_.encode(4, 0x1BD, RAX, RCX);
    a_.test(4, RDX, RDX);
    uint8_t *const positive = a_.jccShort(E);
    a_.encode(4, 0x1BC, RCX, RSI);  // BSF
    a_.aluImm(ADD, 4, RCX, 3);
    a_.alu(CMP, 4, RAX, RCX);
    a_.cmov(L, RAX, RCX);
    a_.movImm(RCX, uint32_t(size * 8 - 1));
    a_.alu(CMP, 4, RAX, RCX);
    a_.cmov(G, RAX, RCX);
    a_.bindShort(positive);
    a_.alu(SUB, 4, kLeft, RAX);
}

// MUL and IMUL with the accumulator.
void Compiler386::multiply(const Insn &i)
{
    const int size = i.opSize();
    const bool isSigned = i.reg == 5;
    clocks_ += cpu_.multiplyClocks(i.memory()) + 1;
    loadRm(i, size, RCX);
    if (size < 4)
        isSigned ? a_.movsx(4, RCX, RCX, size) : a_.movzx(4, RCX, RCX, size);
    if (i.flagsNeeded) {
        a_.store(4, field(cpu_.gen_.operandA), guest(C::EAX));
        a_.store(4, field(cpu_.gen_.operandB), RCX);
    }
    if (size == 4) {
        a_.mov(4, RAX, guest(C::EAX));
        a_.group3(isSigned ? 5 : 4, 4, RCX);
        a_.mov(4, guest(C::EAX), RAX);
        a_.mov(4, guest(C::EDX), RDX);
    } else {
        isSigned ? a_.movsx(4, RAX, guest(C::EAX), size) : a_.movzx(4, RAX, guest(C::EAX), size);
        a_.imul(4, RAX, RCX);
        a_.mov(2, guest(C::EAX), RAX);
        if (size == 2) {
            a_.shift(SHR, 4, RAX, 16);
            a_.mov(2, guest(C::EDX), RAX);
        }
    }
    multiplySteps(size, isSigned);
    defer(i, isSigned ? SignedMultiply : Multiply, size);
}

// IMUL to any register.
void Compiler386::multiplyInto(const Insn &i)
{
    const int size = i.size();
    clocks_ += cpu_.multiplyClocks(i.memory()) + 1;
    loadRm(i, size, RCX);
    if (size < 4)
        a_.movsx(4, RCX, RCX, size);
    if (i.op == 0x1AF) {
        if (i.flagsNeeded) {
            a_.store(4, field(cpu_.gen_.operandA), guest(i.reg));
            a_.store(4, field(cpu_.gen_.operandB), RCX);
        }
        a_.imul(size, guest(i.reg), RCX);
    } else {
        if (i.flagsNeeded) {
            a_.store(4, field(cpu_.gen_.operandA), RCX);
            a_.storeImm(4, field(cpu_.gen_.operandB), i.imm);
        }
        a_.encode(4, 0x69, RAX, RCX);
        a_.dword(i.imm);
        a_.mov(size, guest(i.reg), RAX);
        a_.movImm(RCX, i.imm);
    }
    multiplySteps(size, true);
    defer(i, SignedMultiply, size);
}

void Compiler386::divide(const Insn &i)
{
    const int size = i.size();
    const bool isSigned = i.reg == 7;
    clocks_ += (i.memory() ? 3 : 0) + (size == 2 ? 22 : 38) + (isSigned ? 5 : 0);
    settleFlags();
    loadRm(i, size, RCX, false);
    if (!isSigned) {
        if (size == 4) {
            a_.mov(4, RDX, guest(C::EDX));
            a_.alu(CMP, 4, RDX, RCX);
            bail(a_.jcc(AE));
            a_.mov(4, RAX, guest(C::EAX));
        } else {
            a_.movzx(4, RCX, RCX, 2);
            a_.movzx(4, RDX, guest(C::EDX), 2);
            a_.alu(CMP, 4, RDX, RCX);
            bail(a_.jcc(AE));
            a_.movzx(4, RAX, guest(C::EAX), 2);
            a_.shift(SHL, 4, RDX, 16);
            a_.alu(OR, 4, RAX, RDX);
            a_.alu(XOR, 4, RDX, RDX);
        }
        a_.group3(6, 4, RCX);
        a_.mov(size, guest(C::EAX), RAX);
        a_.mov(size, guest(C::EDX), RDX);
        if (i.flagsNeeded) {  // of the last subtraction the divider tries
            a_.aluImm(AND, 4, RAX, 1);
            a_.group3(3, 4, RAX);
            a_.alu(AND, 4, RAX, RCX);
            a_.alu(ADD, 4, RDX, RAX);
            a_.alu(CMP, size, RDX, RCX);
        }
        saveFlags(i);
        return;
    }
    // In 64 bits nothing overflows; -1 and 0 are left out all the same.
    a_.movsx(8, RCX, RCX, size);
    a_.lea(4, RDX, at(RCX, 1));
    a_.aluImm(CMP, 4, RDX, 1);
    bail(a_.jcc(BE));
    if (size == 4) {
        a_.mov(4, RAX, guest(C::EAX));
        a_.mov(4, RDX, guest(C::EDX));
        a_.shift(SHL, 8, RDX, 32);
        a_.alu(OR, 8, RAX, RDX);
    } else {
        a_.movzx(4, RAX, guest(C::EAX), 2);
        a_.mov(4, RDX, guest(C::EDX));
        a_.shift(SHL, 4, RDX, 16);
        a_.alu(OR, 4, RAX, RDX);
        a_.movsx(8, RAX, RAX, 4);
    }
    a_.cdq(true);
    a_.group3(7, 8, RCX);
    a_.movsx(8, RSI, RAX, size);
    a_.alu(CMP, 8, RSI, RAX);
    bail(a_.jcc(NE));
    if (i.flagsNeeded) {
        a_.movsx(4, RSI, guest(C::EDX), 2);
        a_.store(4, field(cpu_.gen_.operandC), size == 4 ? guest(C::EDX) : int(RSI));
        a_.store(4, field(cpu_.gen_.operandA), RDX);
        a_.store(4, field(cpu_.gen_.operandB), RCX);
    }
    a_.mov(size, guest(C::EAX), RAX);
    a_.mov(size, guest(C::EDX), RDX);
    defer(i, SignedDivide, size);
}

// MOVS, STOS and LODS without a repeat prefix.
void Compiler386::string(const Insn &i)
{
    const int size = i.opSize();
    const unsigned op = i.op & 0xFE;
    const bool reads = op != 0xAA, writes = op != 0xAC;
    clocks_ += cpu_.stringClocks(uint8_t(op)).once;
    auto pointer = [&](int reg) {
        i.wideAddress ? a_.mov(4, RAX, guest(reg)) : a_.movzx(4, RAX, guest(reg), 2);
    };
    if (reads) {
        pointer(C::ESI);
        access(i.seg, size, false, 1, !writes);
        size == 4 ? a_.mov(4, RSI, at(RAX)) : a_.movzx(4, RSI, at(RAX), size);
    }
    if (writes) {
        if (reads)
            a_.store(4, field(cpu_.gen_.scratch), RSI);
        pointer(C::EDI);
        access(C::ES, size, true, 1, !reads);
        if (reads)
            a_.mov(4, RSI, field(cpu_.gen_.scratch));
        a_.store(size, at(RAX), reads ? int(RSI) : guest(C::EAX));
    } else {
        a_.mov(size, guest(C::EAX), RSI);
    }
    // Twice the size if the direction flag is set.
    a_.mov(4, RCX, field(cpu_.s.eflags));
    a_.aluImm(AND, 4, RCX, C::DF);
    a_.shift(SHR, 4, RCX, 9 - std::countr_zero(unsigned(size)));
    for (int reg : {int(C::ESI), int(C::EDI)}) {
        if (reg == C::ESI ? !reads : !writes)
            continue;
        a_.lea(4, RDX, at(guest(reg), size));
        a_.alu(SUB, 4, RDX, RCX);
        setIndexed(i, reg, RDX);
    }
}

void Compiler386::push(int reg, int size)
{
    stackAddress(-size);
    access(C::SS, size, true);
    a_.store(size, at(RAX), guest(reg));
    setStack(-size);
}

void Compiler386::exchange(const Insn &i, int size)
{
    clocks_ += i.memory() ? 5 : 3;
    if (i.memory()) {
        accessRm(i, size, true, 2);
        const int from = source(i.reg, size, RCX);
        a_.mov(size, RDX, at(RAX));
        a_.store(size, at(RAX), from);
        setGuest(i.reg, size, RDX);
        return;
    }
    if (const int from = source(i.rm, size, RCX); from != RCX)
        a_.mov(4, RCX, from);
    if (const int from = source(i.reg, size, RDX); from != RDX)
        a_.mov(4, RDX, from);
    setGuest(i.rm, size, RDX);
    setGuest(i.reg, size, RCX);
}

// --- leaving the block -----------------------------------------------------

void Compiler386::leaveIfLate(uint32_t target)
{
    exits_.push_back({a_.jcc(LE), target, -1});
}

// Goes on at a known address of the same code segment.
void Compiler386::exitTo(uint32_t target, int clocks)
{
    settleFlags();
    a_.aluImm(SUB, 4, kLeft, uint32_t(clocks));
    leaveIfLate(target);
    const uint32_t start = uint32_t(block_.host - block_.page->host);
    if (start + (target - block_.eip) < 0x1000) {
        r_.links_.push_back({&block_, target, a_.jmp(), nullptr});
        exits_.push_back({r_.links_.back().site, target, int(r_.links_.size()) - 1});
    } else {
        a_.movImm(RAX, target);
        a_.store(4, field(cpu_.s.eip), RAX);
        a_.jmp(r_.lookup_);
    }
}

// Makes a jump target of the value in AX or EAX; bails out if it is beyond the limit.
void Compiler386::prepareTarget(const Insn &i)
{
    if (!i.wide)
        a_.movzx(4, RAX, RAX, 2);
    if (mode(Limited) || (i.wide && !mode(BigCode))) {
        a_.alu(CMP, 4, RAX, field(cpu_.s.seg[C::CS].limit));
        bail(a_.jcc(A));
    }
}

// Goes on at the address in EAX.
void Compiler386::exitIndirect(int clocks)
{
    a_.store(4, field(cpu_.s.eip), RAX);
    a_.aluImm(SUB, 4, kLeft, uint32_t(clocks));
    a_.jcc(LE, r_.leave_);
    a_.jmp(r_.lookup_);
}

// A jump beyond the limit of the code segment is up to the interpreter.
bool Compiler386::checkTarget(uint32_t target)
{
    if (mode(Limited)) {
        a_.aluImm(CMP, 4, field(cpu_.s.seg[C::CS].limit), target);
        bail(a_.jcc(B));
        live_ = false;
        return true;
    }
    return target <= limit_;
}

// ---------------------------------------------------------------------------

// Emits code for an instruction; false if it has to be interpreted. Nothing the program
// can see may change before the last point where the code can still bail out.
bool Compiler386::translate(const Insn &i)
{
    const unsigned op = i.op;
    const int size = i.size();
    const bool mem = i.memory();
    clocks_ = 0;
    variable_ = false;

    if (op < 0x40 && (op & 7) < 6) {
        aluOp(i, int(op >> 3), int(op >> 1 & 3));
        return true;
    }
    if (op >= 0x40 && op < 0x50) {
        clocks_ += 2;
        if (i.flagsNeeded) carryIn();
        a_.incDec(op & 8, size, guest(op & 7));
        saveFlags(i);
        return true;
    }
    if (op >= 0x50 && op < 0x58) {
        clocks_ += 2;
        push(int(op & 7), size);
        return true;
    }
    if (op >= 0x58 && op < 0x60) {
        clocks_ += 4;
        stackAddress(0);
        access(C::SS, size, false);
        a_.mov(size, RCX, at(RAX));
        setStack(size);
        a_.mov(size, guest(op & 7), RCX);
        return true;
    }
    if (op >= 0x90 && op < 0x98) {
        clocks_ += 3;
        if (op != 0x90) {
            a_.mov(4, RCX, guest(C::EAX));
            a_.mov(size, guest(C::EAX), guest(op & 7));
            a_.mov(size, guest(op & 7), RCX);
        }
        return true;
    }
    if (op >= 0xB0 && op < 0xC0) {
        const int width = op < 0xB8 ? 1 : size;
        clocks_ += 2;
        if (!i.immAt && width == 4) {
            a_.movImm(guest(op & 7), i.imm);
        } else if (width > 1 || (op & 7) < 4) {
            loadImm(i, RCX);
            a_.mov(width, guest(op & 7), RCX);
        } else {
            loadImm(i, RCX);
            setGuest(op & 7, 1, RCX);
        }
        return true;
    }

    // --- ends of blocks
    if ((op >= 0x70 && op < 0x80) || (op >= 0x180 && op < 0x190) || op == 0xEB || op == 0xE9 || op == 0xE8
        || (op >= 0xE0 && op <= 0xE3)) {
        if (i.immAt)
            return false;
        const uint32_t target = i.wide ? i.next() + i.imm : (i.next() + i.imm) & 0xFFFF;
        const bool conditional = op < 0xE0 || op > 0xE3 ? op != 0xEB && op != 0xE9 && op != 0xE8 : true;
        settleFlags();
        if (!checkTarget(target))
            return false;
        int notTaken = 3, taken = 9 + 2 * waits_, bus = 0;
        uint8_t *skip = nullptr;
        if (op == 0xE8) {
            stackAddress(-size);
            access(C::SS, size, true);
            a_.storeImm(size, at(RAX), i.next());
            setStack(-size);
            bus = 1;
        } else if (op >= 0xE0 && op <= 0xE3) {
            const int counter = guest(C::ECX), width = i.wideAddress ? 4 : 2;
            if (op != 0xE3)
                a_.lea(width, counter, at(counter, -1));
            a_.test(width, counter, counter);
            if (op == 0xE3) {
                notTaken = 5;
                taken = 11 + 2 * waits_;
                skip = a_.jcc(NE);
            } else {
                notTaken = 13;
                taken = 13 + 2 * waits_;
                skip = a_.jcc(E);
                if (op != 0xE2) {
                    a_.testImm(4, kFlags, kZf);
                    uint8_t *const taking = a_.jcc(op == 0xE1 ? NE : E);
                    a_.bind(skip);
                    exitTo(i.next(), spent_ + cost(i, notTaken, 0));
                    a_.bind(taking);
                    exitTo(target, spent_ + cost(i, taken, 0, true));
                    return true;
                }
            }
        } else if (conditional) {
            skip = a_.jcc(Condition(condition(int(op & 15)) ^ 1));
        }
        exitTo(target, spent_ + cost(i, taken, bus, true));
        if (skip) {
            a_.bind(skip);
            exitTo(i.next(), spent_ + cost(i, notTaken, 0));
        }
        return true;
    }

    switch (op) {
    case 0x68: case 0x6A:
        clocks_ += 2;
        stackAddress(-size);
        access(C::SS, size, true);
        loadImm(i, RCX);
        a_.store(size, at(RAX), RCX);
        setStack(-size);
        return true;
    case 0x69: case 0x6B: case 0x1AF:
        if (!multiplies(i))
            return false;
        multiplyInto(i);
        return true;
    case 0x80: case 0x82: aluImmediate(i, i.reg, 1); return true;
    case 0x81: case 0x83: aluImmediate(i, i.reg, size); return true;
    case 0x84: case 0x85: {
        const int width = i.opSize();
        clocks_ += mem ? 5 : 2;
        if (mem)
            accessRm(i, width, false);
        const int b = source(i.reg, width, RCX);
        a_.test(width, mem ? at(RAX) : Operand(source(i.rm, width, RDX)), b);
        saveFlags(i, true);
        return true;
    }
    case 0x86: case 0x87: exchange(i, i.opSize()); return true;
    case 0x88: case 0x89: {
        const int width = i.opSize();
        clocks_ += 2;
        if (mem) {
            accessRm(i, width, true);
            a_.store(width, at(RAX), source(i.reg, width, RCX));
        } else {
            setGuest(i.rm, width, source(i.reg, width, RCX));
        }
        return true;
    }
    case 0x8A: case 0x8B: {
        const int width = i.opSize();
        clocks_ += mem ? 4 : 2;
        if (!mem) {
            setGuest(i.reg, width, source(i.rm, width, RCX));
        } else if (width > 1 || i.reg < 4) {
            accessRm(i, width, false);
            a_.mov(width, guest(i.reg), at(RAX));
        } else {
            accessRm(i, width, false);
            a_.movzx(4, RCX, at(RAX), 1);
            setGuest(i.reg, width, RCX);
        }
        return true;
    }
    case 0x8C:
        if (i.reg > 5)
            return false;
        clocks_ += 2;
        if (mem) {
            accessRm(i, 2, true);
            a_.movzx(4, RCX, field(cpu_.s.seg[i.reg].selector), 2);
            a_.store(2, at(RAX), RCX);
        } else {
            a_.movzx(4, RCX, field(cpu_.s.seg[i.reg].selector), 2);
            a_.mov(size, guest(i.rm), RCX);
        }
        return true;
    case 0x8D:
        if (!mem)
            return false;
        clocks_ += 2;
        address(i);
        a_.mov(size, guest(i.reg), RAX);
        live_ = false;  // a changing displacement is added
        return true;
    case 0x06: case 0x0E: case 0x16: case 0x1E:
    case 0x1A0: case 0x1A8: {  // PUSH sreg: writes 16 bits, whatever the size
        clocks_ += 2;
        const int reg = op == 0x1A0 ? int(C::FS) : op == 0x1A8 ? int(C::GS) : int(op >> 3);
        stackAddress(-size);
        access(C::SS, 2, true);
        a_.movzx(4, RCX, field(cpu_.s.seg[reg].selector), 2);
        a_.store(2, at(RAX), RCX);
        setStack(-size);
        return true;
    }
    case 0x98:
        clocks_ += 3;
        i.wide ? a_.movsx(4, guest(C::EAX), guest(C::EAX), 2) : a_.movsx(2, guest(C::EAX), guest(C::EAX), 1);
        return true;
    case 0x99:
        clocks_ += 2;
        i.wide ? a_.mov(4, RAX, guest(C::EAX)) : a_.movsx(4, RAX, guest(C::EAX), 2);
        a_.shift(SAR, 4, RAX, 31);
        a_.mov(size, guest(C::EDX), RAX);
        live_ = false;
        return true;
    case 0x9E:  // SAHF
        clocks_ += 3;
        settleFlags();
        a_.mov(4, RCX, guest(C::EAX));
        a_.aluImm(AND, 4, RCX, 0xD500);
        a_.movzx(4, kFlags, kFlags, 1);
        a_.aluImm(OR, 4, RCX, 0x0200);
        a_.alu(OR, 4, kFlags, RCX);
        live_ = false;
        return true;
    case 0x9F:  // LAHF
        clocks_ += 2;
        settleFlags();
        a_.mov(4, RCX, kFlags);
        a_.shift(SHR, 4, RCX, 8);
        setGuest(4, 1, RCX);
        return true;
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
        const int width = i.opSize();
        const bool write = op >= 0xA2;
        clocks_ += write ? 2 : 4;
        address(i);
        access(i.seg, width, write);
        write ? a_.store(width, at(RAX), guest(C::EAX)) : a_.mov(width, guest(C::EAX), at(RAX));
        return true;
    }
    case 0xA4: case 0xA5: case 0xAA: case 0xAB: case 0xAC: case 0xAD:
        if (i.repeat)
            return false;
        string(i);
        return true;
    case 0xA8: case 0xA9:
        clocks_ += 2;
        if (i.immAt) {
            loadImm(i, RCX);
            a_.test(i.opSize(), guest(C::EAX), RCX);
        } else {
            a_.testImm(i.opSize(), guest(C::EAX), i.imm);
        }
        saveFlags(i, true);
        return true;
    case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: return shift(i);
    case 0xC2: case 0xC3: {
        clocks_ += 13 + 2 * waits_;
        if (i.immAt)
            return false;
        settleFlags();
        stackAddress(0);
        access(C::SS, size, false, 1, !(mode(Limited) || (i.wide && !mode(BigCode))));
        a_.mov(size, RAX, at(RAX));
        const int clocks = spent_ + cost(i, clocks_, 1, true);
        prepareTarget(i);
        setStack(size + (op == 0xC2 ? int(i.imm & 0xFFFF) : 0));
        exitIndirect(clocks);
        return true;
    }
    case 0xC6: case 0xC7: {
        if (i.reg)
            return false;
        const int width = i.opSize();
        clocks_ += 2;
        if (mem) {
            accessRm(i, width, true);
            if (i.immAt) {
                loadImm(i, RCX);
                a_.store(width, at(RAX), RCX);
            } else {
                a_.storeImm(width, at(RAX), i.imm);
            }
        } else {
            loadImm(i, RCX);
            setGuest(i.rm, width, RCX);
        }
        return true;
    }
    case 0xC9:  // LEAVE
        clocks_ += 4;
        mode(BigStack) ? a_.mov(4, RAX, guest(C::EBP)) : a_.movzx(4, RAX, guest(C::EBP), 2);
        access(C::SS, size, false);
        a_.mov(size, RCX, at(RAX));
        a_.lea(mode(BigStack) ? 4 : 2, guest(C::ESP), at(guest(C::EBP), size));
        a_.mov(size, guest(C::EBP), RCX);
        return true;
    case 0xF5: case 0xF8: case 0xF9:
        clocks_ += 2;
        settleFlags();
        a_.aluImm(op == 0xF5 ? XOR : op == 0xF8 ? AND : OR, 4, kFlags, op == 0xF8 ? ~kCf : kCf);
        live_ = false;
        return true;
    case 0xFC: case 0xFD:
        clocks_ += 2;
        a_.aluImm(op == 0xFC ? AND : OR, 4, field(cpu_.s.eflags), op == 0xFC ? ~uint32_t(C::DF) : uint32_t(C::DF));
        live_ = false;
        return true;
    case 0xF6: case 0xF7: {
        const int width = i.opSize();
        if (i.reg < 2) {
            clocks_ += mem ? 5 : 2;
            if (mem)
                accessRm(i, width, false);
            if (i.immAt)
                loadImm(i, RCX);
            const Operand to = mem ? at(RAX) : Operand(source(i.rm, width, RDX));
            i.immAt ? a_.test(width, to, RCX) : a_.testImm(width, to, i.imm);
            saveFlags(i, true);
            return true;
        }
        if (i.reg < 4) {
            clocks_ += mem ? 6 : 2;
            if (mem)
                accessRm(i, width, true, 2);
            const int target = mem ? int(RAX) : source(i.rm, width, RDX);
            a_.group3(i.reg, width, mem ? at(RAX) : Operand(target));
            if (i.reg == 3)
                saveFlags(i);
            if (target == RDX)
                setGuest(i.rm, 1, RDX);
            return true;
        }
        if (i.reg < 6) {
            if (!multiplies(i))
                return false;
            multiply(i);
            return true;
        }
        if (width == 1)
            return false;
        divide(i);
        return true;
    }
    case 0xFE: case 0xFF: {
        const int width = i.opSize();
        if (i.reg < 2) {
            clocks_ += mem ? 6 : 2;
            if (i.flagsNeeded)
                settleFlags();
            if (mem)
                accessRm(i, width, true, 2);
            const int target = mem ? int(RAX) : source(i.rm, width, RDX);
            if (i.flagsNeeded)
                carryIn();
            a_.incDec(i.reg == 1, width, mem ? at(RAX) : Operand(target));
            saveFlags(i);
            if (target == RDX)
                setGuest(i.rm, 1, RDX);
            return true;
        }
        if (i.reg == 6) {
            clocks_ += mem ? 5 : 2;
            if (mem) {
                accessRm(i, size, false, 1, false);
                a_.mov(size, RCX, at(RAX));
                a_.store(4, field(cpu_.gen_.scratch), RCX);
                stackAddress(-size);
                access(C::SS, size, true, 1, false);
                a_.mov(4, RCX, field(cpu_.gen_.scratch));
                a_.store(size, at(RAX), RCX);
                setStack(-size);
            } else {
                push(i.rm, size);
            }
            return true;
        }
        if (i.reg != 2 && i.reg != 4)
            return false;
        // CALL and JMP indirect
        clocks_ += (mem ? 13 : 10) + 2 * waits_;
        settleFlags();
        const bool calls = i.reg == 2;
        const bool checked = mode(Limited) || (i.wide && !mode(BigCode));
        const int clocks = spent_ + cost(i, clocks_ + (i.index >= 0 && i.wideAddress ? 1 : 0), (mem ? 1 : 0) + (calls ? 1 : 0), true);
        if (mem) {
            accessRm(i, size, false, 1, !calls && !checked);
            a_.mov(size, RAX, at(RAX));
        } else {
            a_.mov(4, RAX, guest(i.rm));
        }
        prepareTarget(i);
        if (calls) {
            a_.store(4, field(cpu_.gen_.scratch), RAX);
            stackAddress(-size);
            access(C::SS, size, true, 1, !mem);
            a_.storeImm(size, at(RAX), i.next());
            setStack(-size);
            a_.mov(4, RAX, field(cpu_.gen_.scratch));
        }
        exitIndirect(clocks);
        return true;
    }
    case 0x190: case 0x191: case 0x192: case 0x193: case 0x194: case 0x195: case 0x196: case 0x197:
    case 0x198: case 0x199: case 0x19A: case 0x19B: case 0x19C: case 0x19D: case 0x19E: case 0x19F: {
        clocks_ += mem ? 5 : 4;
        settleFlags();
        if (mem) {
            accessRm(i, 1, true);
            a_.mov(8, RDX, RAX);
        }
        const Condition cc = condition(int(op & 15));
        a_.setcc(cc, RCX);
        if (mem)
            a_.store(1, at(RDX), RCX);
        else
            setGuest(i.rm, 1, RCX);
        return true;
    }
    case 0x1A3: case 0x1AB: case 0x1B3: case 0x1BB: case 0x1BA: return bitTest(i);
    case 0x1A4: case 0x1AC: return doubleShift(i);
    case 0x1B6: case 0x1B7: case 0x1BE: case 0x1BF: {
        const int from = op & 1 ? 2 : 1;
        clocks_ += mem ? 6 : 3;
        if (mem)
            accessRm(i, from, false);
        const Operand rm = mem ? at(RAX) : Operand(source(i.rm, from, RCX));
        if (from == size)
            a_.mov(2, guest(i.reg), rm);
        else
            op < 0x1BE ? a_.movzx(size, guest(i.reg), rm, from) : a_.movsx(size, guest(i.reg), rm, from);
        return true;
    }
    case 0x1C8: case 0x1C9: case 0x1CA: case 0x1CB: case 0x1CC: case 0x1CD: case 0x1CE: case 0x1CF:  // BSWAP
        if (!i.wide)
            return false;
        clocks_ += 1;
        a_.bswap(guest(op & 7));
        return true;
    default: return false;
    }
}

void Compiler386::compile()
{
    const uint8_t *const page = block_.page->host;
    const uint32_t start = uint32_t(block_.host - page);
    uint32_t offset = start;
    while (code_.size() < kMaxInstructions && offset < 0x1000) {
        Insn i;
        i.eip = block_.eip + (offset - start);
        if (!decode(i, offset))
            break;
        if (i.kind == Kind::Sync) {
            if (code_.empty()) {
                block_.sync = true;
                block_.size = i.length;
                block_.last = i.next() - 1;
                return;
            }
            break;
        }
        if (i.immAt)
            block_.gaps.push_back({uint16_t(i.immAt - block_.host), uint16_t(i.immSize)});
        if (i.dispAt)
            block_.gaps.push_back({uint16_t(i.dispAt - block_.host), uint16_t(i.dispSize)});
        offset += i.length;
        code_.push_back(i);
        if (i.kind != Kind::Normal)
            break;
    }
    if (code_.empty()) {
        // It crosses the page, or the program keeps changing it.
        block_.sync = true;
        block_.retry = r_.now_ + kChangeWindow;
        return;
    }
    block_.size = offset - start;
    block_.last = block_.eip + block_.size - 1;

    bool needed = true;
    for (size_t n = code_.size(); n-- > 0;) {
        code_[n].flagsNeeded = needed;
        const Use u = use(code_[n]);
        needed = u == Use::Observes || (u != Use::Sets && needed);
    }

    block_.code = a_.p;
    uint8_t *limitSite = nullptr;
    if (mode(Limited)) {
        a_.aluImm(CMP, 4, field(cpu_.s.seg[C::CS].limit), block_.last);
        limitSite = a_.jcc(B);
    }
    bails_.resize(code_.size());
    for (current_ = 0; current_ < code_.size(); ++current_) {
        const Insn &i = code_[current_];
        Bail &b = bails_[current_];
        b.before = spent_;
        b.deferred = deferred_;
        const uint32_t deferredBefore = deferred_;
        const size_t accesses = accesses_.size();
        uint8_t *const from = a_.p;
        const bool ends = i.kind != Kind::Normal;
        if (i.kind == Kind::Interpret || !translate(i)) {
            a_.p = from;
            accesses_.resize(accesses);
            b.sites.clear();
            deferred_ = deferredBefore;
            bail(a_.jmp());
            clocks_ = 0;
            b.cost = 0;
            deferred_ = 0;
            live_ = !ends;  // the way back from the interpreter loads them
        } else if (!ends) {
            int bus = 0;
            // Every access of the native instructions is one bus cycle, if aligned.
            for (size_t n = accesses; n < accesses_.size(); ++n)
                bus += accesses_[n].extra;
            // Multiplications add the rest of their clocks when they run.
            auto clocks = [&](int cycles) {
                return variable_ ? clocks_ + cycles * waits_ : cost(i, clocks_, cycles);
            };
            b.cost = clocks(bus);
            for (size_t n = accesses; n < accesses_.size(); ++n)
                accesses_[n].extra = clocks(bus + accesses_[n].extra) - b.cost;
            spent_ += b.cost;
        } else {
            // The costs of leaving are part of the exits already.
            for (size_t n = accesses; n < accesses_.size(); ++n)
                accesses_[n].extra = waits_;
        }
        b.resume = ends ? nullptr : a_.p;
    }
    current_ = code_.size() - 1;
    if (code_.back().kind == Kind::Normal)
        exitTo(code_.back().next(), spent_);
    if (limitSite)
        exits_.push_back({limitSite, block_.eip, -1});
    finish();
    r_.next_ = a_.p;
}

void Compiler386::finish()
{
    static_assert(sizeof(C::TlbEntry) == 40);
    const C::TlbEntry &e = cpu_.tlb_[0];
    for (const Access &x : accesses_) {
        // EAX is the linear address and ECX the offset in the fast table.
        a_.bind(x.site);
        current_ = x.insn;
        const C::FastTlbEntry &fast = cpu_.gen_.tlb[x.user][0];
        const auto toInterpreter = [&](Condition cc) { bail(a_.jcc(cc)); };
        uint8_t *other = nullptr;
        if (x.size > 1 && x.final && !mode(Aligned)) {
            // Not aligned, but within the page?
            a_.mov(4, RDX, RAX);
            a_.aluImm(AND, 4, RDX, kPageMask);
            a_.alu(CMP, 4, RDX, at(kCpu, RCX, 0, displacement(x.write ? &fast.writePage : &fast.readPage)));
            if (x.write)
                other = a_.jcc(NE);
            else
                toInterpreter(NE);
            a_.mov(4, RDX, RAX);
            a_.aluImm(AND, 4, RDX, 0xFFF);
            a_.aluImm(CMP, 4, RDX, uint32_t(0x1000 - x.size));
            toInterpreter(A);
            if (x.extra) {
                a_.aluImm(AND, 4, RDX, 3);
                a_.aluImm(CMP, 4, RDX, uint32_t(4 - x.size));
                uint8_t *const same = a_.jccShort(BE);
                a_.aluImm(SUB, 4, kLeft, uint32_t(x.extra));
                a_.bindShort(same);
            }
            a_.alu(ADD, 8, RAX, at(kCpu, RCX, 0, displacement(&fast.addend)));
            a_.jmp(x.resume);
        } else if (!x.write) {
            bail(a_.jmp());
        }
        if (!x.write)
            continue;
        // A page with translated code can be written to where there is none.
        if (other)
            a_.bind(other);
        a_.shift(SHR, 4, RCX, 1);
        a_.lea(4, RCX, at(RCX, RCX, 2, 0));
        a_.mov(4, RDX, RAX);
        a_.aluImm(AND, 4, RDX, kPageMask | uint32_t(x.size - 1));
        a_.alu(CMP, 4, RDX, at(kCpu, RCX, 0, displacement(&e.page)));
        toInterpreter(NE);
        a_.testImm(1, at(kCpu, RCX, 0, displacement(&e.rights)), x.user ? C::UserWrite : C::SystemWrite);
        toInterpreter(E);
        a_.mov(8, RDX, at(kCpu, RCX, 0, displacement(&e.code)));
        a_.test(8, RDX, RDX);
        toInterpreter(E);
        a_.mov(8, RSI, at(kCpu, RCX, 0, displacement(&e.hostWrite)));
        a_.test(8, RSI, RSI);
        toInterpreter(E);
        a_.mov(4, RCX, RAX);
        a_.aluImm(AND, 4, RCX, 0xFFF);
        a_.alu(ADD, 8, RSI, RCX);
        a_.mov(4, RAX, RCX);
        a_.shift(SHR, 4, RAX, 6);
        a_.mov(8, RDX, at(RDX, RAX, 3, 0));
        a_.shiftCl(SHR, 8, RDX);
        a_.testImm(1, RDX, (1u << x.size) - 1);
        toInterpreter(NE);
        a_.mov(8, RAX, RSI);
        a_.jmp(x.resume);
    }
    for (size_t n = 0; n < bails_.size(); ++n) {
        const Bail &b = bails_[n];
        if (b.sites.empty())
            continue;
        for (uint8_t *site : b.sites)
            a_.bind(site);
        if (b.deferred)
            a_.storeImm(4, field(cpu_.gen_.deferred), b.deferred);
        a_.movImm(RSI, code_[n].eip);
        a_.movImm(RDX, code_[n].next());
        a_.movImm(RCX, uint32_t(b.before));
        a_.movImm(RAX, b.resume ? uint32_t(b.cost) : ~0u);
        a_.call(r_.interpret_);
        if (b.resume)
            a_.jmp(b.resume);
    }
    for (const Exit &x : exits_) {
        a_.bind(x.site);
        if (x.link >= 0) {
            r_.links_[size_t(x.link)].stub = a_.p;
            a_.storeImm(4, field(cpu_.gen_.link), uint32_t(x.link));
        }
        a_.storeImm(4, field(cpu_.s.eip), x.target);
        a_.jmp(r_.leave_);
    }
}

// ---------------------------------------------------------------------------
// The fixed routines
// ---------------------------------------------------------------------------

bool Recompiler386::supported()
{
    // LAHF and SAHF are missing from the very first x86-64 processors.
#ifdef _MSC_VER
    int r[4] = {};
    __cpuid(r, int(0x80000001));
    return r[2] & 1;
#else
    unsigned a = 0, b = 0, c = 0, d = 0;
    return __get_cpuid(0x80000001, &a, &b, &c, &d) && (c & 1);
#endif
}

std::unique_ptr<Recompiler386> Recompiler386::create(Cpu386 &cpu)
{
    if (!supported())
        return nullptr;
    auto *const memory = static_cast<uint8_t *>(allocate(kMemory));
    if (!memory)
        return nullptr;
    return std::unique_ptr<Recompiler386>(new Recompiler386(cpu, memory));
}

Recompiler386::~Recompiler386() { release(memory_, kMemory); }

Recompiler386::Recompiler386(Cpu386 &cpu, uint8_t *memory) : cpu_(cpu), memory_(memory)
{
    auto field = [&cpu](const auto &member) {
        return at(kCpu, int32_t(reinterpret_cast<const char *>(&member) - reinterpret_cast<const char *>(&cpu)));
    };
    C::Generated &g = cpu.gen_;
    Assembler a;
    a.p = memory;

#ifdef _WIN32
    constexpr Reg first = RCX, second = RDX;
#else
    constexpr Reg first = RDI, second = RSI;
#endif
    constexpr Reg saved[] = {RBX, RBP, RSI, RDI, R12, R13, R14, R15};
    auto loadState = [&] {
        for (int i = 0; i < 8; ++i)
            a.mov(4, guest(i), field(cpu.s.regs[i]));
        a.mov(4, kFlags, field(g.flags));
        a.mov(4, kLeft, field(g.left));
    };
    auto storeState = [&] {
        for (int i = 0; i < 8; ++i)
            a.store(4, field(cpu.s.regs[i]), guest(i));
        a.store(4, field(g.flags), kFlags);
        a.store(4, field(g.left), kLeft);
    };

    // void enter(Cpu386 *, const uint8_t *code). Afterwards the stack is aligned to 16 bytes.
    enter_ = reinterpret_cast<void (*)(Cpu386 *, const uint8_t *)>(reinterpret_cast<uintptr_t>(a.p));
    for (Reg r : saved)
        a.pushReg(r);
    a.aluImm(SUB, 8, RSP, 8);
    a.mov(8, RAX, second);
    a.mov(8, kCpu, first);
    loadState();
    a.jumpTo(RAX);

    leave_ = a.p;
    storeState();
    const uint8_t *const leaveStored = a.p;
    a.aluImm(ADD, 8, RSP, 8);
    for (int i = 7; i >= 0; --i)
        a.popReg(saved[i]);
    a.ret();

    // Goes on at EAX, which has been stored as the instruction pointer.
    lookup_ = a.p;
    static_assert(sizeof(JumpEntry) == 32);
    a.mov(4, RCX, field(cpu.s.seg[C::CS].base));
    a.lea(4, RDX, at(RAX, RCX, 0, 0));
    a.aluImm(AND, 4, RDX, uint32_t(kJumpEntries - 1));
    a.shift(SHL, 4, RDX, 5);
    a.movImm64(RSI, uint64_t(reinterpret_cast<uintptr_t>(jumps_.data())));
    a.alu(ADD, 8, RDX, RSI);
    a.alu(CMP, 4, RAX, at(RDX, 0));
    a.jcc(NE, leave_);
    a.alu(CMP, 4, RCX, at(RDX, 4));
    a.jcc(NE, leave_);
    a.mov(4, RCX, field(g.mode));
    a.alu(CMP, 4, RCX, at(RDX, 8));
    a.jcc(NE, leave_);
    a.jumpTo(at(RDX, 16));

    // Calls back into C++. If that says so, the generated code is left for good.
    auto call = [&](bool (*function)(Cpu386 *) noexcept) {
        storeState();
        a.aluImm(SUB, 8, RSP, 40);  // aligned again, with the space Windows wants
        a.mov(8, first, kCpu);
        a.movImm64(RAX, uint64_t(reinterpret_cast<uintptr_t>(function)));
        a.callReg(RAX);
        a.aluImm(ADD, 8, RSP, 40);
        a.test(1, RAX, RAX);
        uint8_t *const stop = a.jcc(E);
        loadState();
        a.mov(4, RAX, kFlags);
        a.aluImm(ADD, 1, RAX, 0x7F);
        a.sahf();
        a.ret();
        a.bind(stop);
        a.aluImm(ADD, 8, RSP, 8);  // the return address
        a.jmp(leaveStored);
    };
    interpret_ = a.p;
    a.store(4, field(g.eip), RSI);
    a.store(4, field(g.next), RDX);
    a.store(4, field(g.before), RCX);
    a.store(4, field(g.cost), RAX);
    call(&Recompiler386::interpretThunk);
    flags_ = a.p;
    call(&Recompiler386::flagsThunk);

    // The manuals leave AF undefined after logical instructions; the 386 clears it.
    const auto probe = reinterpret_cast<uint32_t (*)()>(reinterpret_cast<uintptr_t>(a.p));
    a.byte(0x31), a.byte(0xD2);  // XOR EDX,EDX
    for (Alu op : {AND, OR, XOR}) {
        for (uint32_t v : {0u, 0x10u, 0xFFFFFFFFu}) {
            a.movImm(RCX, v);
            a.movImm(RAX, 0xFF00);
            a.sahf();
            a.aluImm(op, 4, RCX, 0x1F);
            a.lahf();
            a.alu(OR, 4, RDX, RAX);
            a.movImm(RAX, 0xFF00);
            a.sahf();
            a.test(4, RCX, RCX);
            a.lahf();
            a.alu(OR, 4, RDX, RAX);
        }
    }
    a.mov(4, RAX, RDX);
    a.ret();
    logicClearsAf_ = !(probe() & kAf);

    start_ = next_ = memory + ((a.p - memory + 63) & ~ptrdiff_t(63));
    unmapped();
}

bool Recompiler386::interpretThunk(Cpu386 *cpu) noexcept { return cpu->recompiler_->interpret(); }

bool Recompiler386::flagsThunk(Cpu386 *cpu) noexcept
{
    cpu->recompiler_->importFlags();
    cpu->recompiler_->exportFlags();
    return true;
}

// ---------------------------------------------------------------------------
// Flags and time
// ---------------------------------------------------------------------------

// Brings EFLAGS up to date with what the generated code left behind.
void Recompiler386::importFlags()
{
    C::Generated &g = cpu_.gen_;
    if (const uint32_t deferred = std::exchange(g.deferred, 0)) {
        auto compute = [&]<typename T>(T a, T b) {
            using Signed = std::make_signed_t<T>;
            constexpr int bits = int(sizeof(T)) * 8;
            if ((deferred & 15) == Multiply) {
                cpu_.multiplyFlags<T>(a, b, false, (uint64_t(a) * b) >> bits);
            } else if ((deferred & 15) == SignedMultiply) {
                const int64_t r = int64_t(Signed(a)) * Signed(b);
                cpu_.multiplyFlags<T>(a, b, true, r != Signed(r));
            } else {
                cpu_.divideFlags<T>(a, b, int32_t(g.operandC) < 0);
            }
        };
        const uint32_t a = g.operandA, b = g.operandB;
        switch (deferred >> 4) {
        case 1: compute(uint8_t(a), uint8_t(b)); break;
        case 2: compute(uint16_t(a), uint16_t(b)); break;
        default: compute(a, b); break;
        }
        return;
    }
    cpu_.s.eflags = (cpu_.s.eflags & ~kArithmetic) | (g.flags >> 8 & (kArithmetic & 0xFF)) | (g.flags & 1) << 11;
}

void Recompiler386::exportFlags()
{
    const uint32_t f = cpu_.s.eflags;
    cpu_.gen_.flags = (f & 0xD5) << 8 | 0x200 | (f >> 11 & 1);
    cpu_.gen_.deferred = 0;
}

// Tells the coprocessor about the clocks since the last time.
void Recompiler386::tickFpu(int used)
{
    if (!cpu_.fpu_)
        return;
    cpu_.fpu_->tick(used - fpuTicked_);
    fpuTicked_ = used;
}

// ---------------------------------------------------------------------------
// The interpreter
// ---------------------------------------------------------------------------

// Executes what generated code gave up on. False if it cannot go on after that.
bool Recompiler386::interpret()
{
    C::Generated &g = cpu_.gen_;
    importFlags();
    cpu_.s.eip = g.eip;
    g.leave = false;
    int used = 0;
    const auto error = [this] { return cpu_.fpu_ && cpu_.fpu_->interrupt(); };
    const bool before = error();
    do {
        tickFpu(budget_ - g.left + int(g.before) + used);
        cpu_.beginInstruction();
        used += cpu_.runInstruction() + cpu_.bus_.takeWaitClocks();
        // The coprocessor may keep it waiting.
    } while (cpu_.fpu_ && !g.leave && !cpu_.inRep_ && cpu_.s.eip == g.eip && int(g.before) + used < g.left);
    if (cpu_.inRep_)
        used += cpu_.repeatString(g.left - int(g.before) - used);
    repeating_ = !g.leave;
    if (error() != before)
        g.yield = true;

    bool goOn = g.cost != ~0u && !g.leave && !g.yield && cpu_.s.eip == g.next && !cpu_.inRep_ && !cpu_.inhibitInterrupts_
                && !cpu_.halted_ && !cpu_.shutdown_ && !(cpu_.s.eflags & (C::TF | C::RF));
    if (goOn) {
        const uint32_t mode = g.mode;
        updateMode();
        goOn = g.mode == mode;
    }
    g.left -= used + (goOn ? -int(g.cost) : int(g.before));
    exportFlags();
    return goOn;
}

// One step of the interpreter, on behalf of run().
void Recompiler386::single()
{
    C::Generated &g = cpu_.gen_;
    tickFpu(budget_ - g.left);
    const bool before = cpu_.fpu_ && cpu_.fpu_->interrupt();
    g.left -= cpu_.step() + cpu_.bus_.takeWaitClocks();
    repeating_ = false;
    if (cpu_.fpu_ && cpu_.fpu_->interrupt() != before)
        g.yield = true;
}

int Recompiler386::run(int budget)
{
    C::Generated &g = cpu_.gen_;
    g.left = budget_ = budget;
    g.yield = false;
    fpuTicked_ = 0;
    lastLink_ = -1;
    while (g.left > 0 && !g.yield) {
        const bool interrupt = (cpu_.s.eflags & C::IF) && cpu_.bus_.interruptPending();
        if (cpu_.shutdown_ || (cpu_.halted_ && !interrupt)) {
            g.left = std::min(g.left - 16, 0);  // nothing happens until the board does something
            break;
        }
        if (interrupt || cpu_.inhibitInterrupts_ || (cpu_.s.eflags & (C::TF | C::RF))) {
            lastLink_ = -1;
            single();
            continue;
        }
        if (cpu_.inRep_) {
            if ((cpu_.stringOp_ & 0xFC) == 0x6C && g.left != budget)
                break;  // ports
            if (!repeating_ || g.leave) {  // overwritten, perhaps by DMA since the last call
                single();
                continue;
            }
            tickFpu(budget - g.left);
            g.leave = false;
            g.left -= cpu_.repeatString(g.left);
            repeating_ = !g.leave;
            continue;
        }
        Block *const b = find();
        if (!b) {
            cpu_.codePage_ = 1;
            lastLink_ = -1;
            single();
            continue;
        }
        if (b->sync && g.left != budget)
            break;
        if (!b->code) {
            lastLink_ = -1;
            single();
            continue;
        }
        if (lastLink_ >= 0)
            link(lastLink_, *b);
        exportFlags();
        g.link = -1;
        enter_(&cpu_, b->code);
        lastLink_ = g.link;
        importFlags();
    }
    const int used = budget - g.left;
    tickFpu(used);
    now_ += used;
    return used;
}

// ---------------------------------------------------------------------------
// Blocks
// ---------------------------------------------------------------------------

// Derives from the segment registers what generated code needs to know about them.
void Recompiler386::updateMode()
{
    C::Generated &g = cpu_.gen_;
    static_assert(sizeof(C::Segment) == 12);  // no padding
    if (std::memcmp(lastSegments_, cpu_.s.seg, sizeof lastSegments_)) {
        std::memcpy(static_cast<void *>(lastSegments_), cpu_.s.seg, sizeof lastSegments_);
        uint32_t flat = 0;
        for (int i = 0; i < 6; ++i) {
            const C::Segment &s = cpu_.s.seg[i];
            const bool data = (s.access & 0x1C) == 0x10;  // not one that grows down
            const bool code = (s.access & 0x1A) == 0x1A;  // a readable one
            g.seg[i].base = s.base;
            g.seg[i].readLimit = data || code ? int64_t(s.limit) : -1;
            g.seg[i].writeLimit = data && (s.access & 0x02) ? int64_t(s.limit) : -1;
            if (!s.base && g.seg[i].writeLimit == 0xFFFFFFFF)
                flat |= i == C::ES ? FlatEs : i == C::SS ? FlatSs : i == C::DS ? FlatDs : 0;
        }
        const C::Segment &cs = cpu_.s.seg[C::CS];
        segmentMode_ = flat | (cs.big ? BigCode : 0) | (cpu_.s.seg[C::SS].big ? BigStack : 0)
                       | (cs.limit == (cs.big ? 0xFFFFFFFF : 0xFFFF) ? 0 : Limited);
    }
    g.mode = generation_ | segmentMode_ | (cpu_.userLevel() ? User : 0) | (cpu_.checksAlignment() ? Aligned : 0);
}

// The block at the current address; null if the interpreter has to look at it first.
Recompiled386 *Recompiler386::find()
{
    updateMode();
    const C::Segment &cs = cpu_.s.seg[C::CS];
    const uint32_t eip = cpu_.s.eip, linear = cs.base + eip, mode = cpu_.gen_.mode;
    if (eip > cs.limit)
        return nullptr;
    const size_t slot = linear & (kJumpEntries - 1);
    JumpEntry &j = jumps_[slot];
    if (j.eip == eip && j.base == cs.base && j.mode == mode && cs.limit >= j.block->last)
        return j.block;

    const C::TlbEntry &e = cpu_.tlb_[(linear >> 12) % C::kTlbSize];
    if (e.page != (linear & kPageMask) || !e.host || (cpu_.userLevel() && !(e.rights & C::UserRead)))
        return nullptr;
    const Key key{e.host + (linear & 0xFFF), eip, mode & ModeBits};
    Block *b = nullptr;
    if (const auto it = blocks_.find(key); it != blocks_.end()) {
        b = it->second;
        if (b->retry <= now_) {
            invalidate(*b);
            b = nullptr;
        }
    }
    if (!b) {
        b = &translate(key, e.host, cs.limit);
    } else if (cs.limit < b->last) {
        return nullptr;
    }
    if (b->code) {
        j = {eip, cs.base, mode, 0, b->code, b};
        if (std::find(b->entries.begin(), b->entries.end(), slot) == b->entries.end())
            b->entries.push_back(uint16_t(slot));
    }
    return b;
}

Recompiled386 &Recompiler386::translate(const Key &key, const uint8_t *host, uint32_t limit)
{
    if (size_t(memory_ + kMemory - next_) < kBlockSpace)
        flush();
    std::unique_ptr<C::CodePage> &page = pages_[host];
    const bool isNew = !page;
    if (isNew) {
        page = std::make_unique<C::CodePage>();
        page->host = host;
    }
    if (spare_.empty())
        spare_.push_back(&storage_.emplace_back());
    Block &b = *spare_.back();
    spare_.pop_back();
    b = {};
    b.host = key.host;
    b.eip = key.eip;
    b.mode = key.mode;
    b.page = page.get();
    Compiler386(*this, b, limit).compile();
    page->blocks.push_back(&b);
    blocks_[key] = &b;
    mark(b);
    if (isNew)
        for (C::TlbEntry &e : cpu_.tlb_)
            if (e.page != C::kNoPage && e.host == host)
                mapped(e);
    return b;
}

// Notes which bytes a block depends on.
void Recompiler386::mark(const Block &b)
{
    const uint32_t start = uint32_t(b.host - b.page->host);
    for (uint32_t at = start; at < start + b.size; ++at)
        if (b.gaps.empty() || overlaps(b, start, at, 1))
            b.page->bytes[at / 64] |= uint64_t(1) << at % 64;
}

void Recompiler386::link(int index, Block &to)
{
    const Link &l = links_[size_t(index)];
    const Block &from = *l.from;
    // It may have been left for something else than a block in the same page.
    if (!from.code || l.target != to.eip || from.mode != to.mode || from.page != to.page
        || to.host - from.host != ptrdiff_t(int32_t(to.eip - from.eip)))
        return;
    Assembler::patch(l.site, to.code);
    to.incoming.push_back(index);
}

void Recompiler386::invalidate(Block &b)
{
    for (int i : b.incoming)
        Assembler::patch(links_[size_t(i)].site, links_[size_t(i)].stub);
    b.incoming.clear();
    for (uint16_t slot : b.entries)
        if (jumps_[slot].block == &b)
            jumps_[slot] = {};
    blocks_.erase({b.host, b.eip, b.mode});
    std::erase(b.page->blocks, &b);
    // Links refer to a block with code until the next flush, which comes when the
    // memory for code is full. One without code would never bring that about.
    if (!b.code)
        spare_.push_back(&b);
    b.code = nullptr;
}

void Recompiler386::flush()
{
    blocks_.clear();
    pages_.clear();
    links_.clear();
    lastLink_ = -1;
    storage_.clear();
    spare_.clear();
    std::fill(jumps_.begin(), jumps_.end(), JumpEntry{});
    next_ = start_;
    cpu_.gen_.leave = true;
    for (C::TlbEntry &e : cpu_.tlb_) {
        e.code = nullptr;
        if (e.page != C::kNoPage)
            mapped(e);
    }
}

void Recompiler386::unmapped()
{
    for (auto &level : cpu_.gen_.tlb)
        for (C::FastTlbEntry &e : level)
            e.readPage = e.writePage = C::kNoPage;
    nextGeneration();
}

void Recompiler386::unmapped(const C::TlbEntry &e)
{
    for (auto &level : cpu_.gen_.tlb) {
        C::FastTlbEntry &f = level[size_t(&e - cpu_.tlb_.data())];
        if (e.page == C::kNoPage)
            f.readPage = f.writePage = C::kNoPage;
    }
    nextGeneration();
}

// Entries of the jump table no longer say what is at their address.
void Recompiler386::nextGeneration()
{
    generation_ += Generation;
    if (!generation_)
        std::fill(jumps_.begin(), jumps_.end(), JumpEntry{});
    cpu_.gen_.leave = true;
}

void Recompiler386::mapped(C::TlbEntry &e)
{
    const auto it = e.host ? pages_.find(e.host) : pages_.end();
    e.code = it == pages_.end() ? nullptr : it->second.get();
    const size_t index = size_t(&e - cpu_.tlb_.data());
    const bool writable = e.host && e.hostWrite == e.host && !e.code;
    for (int user = 0; user < 2; ++user) {
        C::FastTlbEntry &f = cpu_.gen_.tlb[user][index];
        f.readPage = e.host && (!user || (e.rights & C::UserRead)) ? e.page : C::kNoPage;
        f.writePage = writable && (e.rights & (user ? C::UserWrite : C::SystemWrite)) ? e.page : C::kNoPage;
        f.addend = uint64_t(reinterpret_cast<uintptr_t>(e.host)) - e.page;
    }
}

void Recompiler386::written(const uint8_t *host, uint32_t offset)
{
    if (const auto it = pages_.find(host); it != pages_.end())
        written(*it->second, offset, 1);
}

void Recompiler386::written(C::CodePage &page, uint32_t offset, uint32_t size)
{
    bool hit = false;
    for (uint32_t at = offset; at < offset + size; ++at)
        hit |= page.bytes[at / 64] >> at % 64 & 1;
    if (!hit)
        return;
    if (!page.changes || now_ - page.changesSince > kChangeWindow) {
        page.changes = std::make_unique<uint8_t[]>(0x1000);
        page.changesSince = now_;
    }
    for (uint32_t at = offset; at < offset + size; ++at)
        if (page.changes[at] < 255)
            ++page.changes[at];

    const std::vector<Block *> blocks = page.blocks;
    for (Block *b : blocks)
        if (overlaps(*b, uint32_t(b->host - page.host), offset, size))
            invalidate(*b);
    std::fill(std::begin(page.bytes), std::end(page.bytes), 0);
    for (const Block *b : page.blocks)
        mark(*b);
    cpu_.gen_.leave = true;
}

bool Recompiler386::changesOften(const C::CodePage &page, uint32_t offset, uint32_t size) const
{
    if (!page.changes || now_ - page.changesSince > kChangeWindow)
        return false;
    return std::any_of(&page.changes[offset], &page.changes[offset] + size, [](uint8_t n) { return n >= kManyChanges; });
}

} // namespace fb

#else  // another kind of host

namespace fb {

bool Recompiler386::supported() { return false; }
std::unique_ptr<Recompiler386> Recompiler386::create(Cpu386 &) { return nullptr; }
Recompiler386::~Recompiler386() = default;
int Recompiler386::run(int) { return 1; }
void Recompiler386::flush() {}
void Recompiler386::unmapped() {}
void Recompiler386::unmapped(const Cpu386::TlbEntry &) {}
void Recompiler386::mapped(Cpu386::TlbEntry &) {}
void Recompiler386::written(Cpu386::CodePage &, uint32_t, uint32_t) {}
void Recompiler386::written(const uint8_t *, uint32_t) {}

} // namespace fb

#endif

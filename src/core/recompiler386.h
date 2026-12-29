// Dynamic recompiler for the 80386 and 80486: translates the program into x86-64 code.
//
// It has the results and the clock counts of the interpreter in cpu386.cpp, which
// stays in charge of everything out of the ordinary. Common instructions become host
// instructions; the rest, and every memory access that does not hit plain memory
// through the translation cache, calls the interpreter for one instruction. Blocks
// of code are found by where they are in the host's memory, jump directly to each
// other within a page, and are thrown away when the program writes to them.
#pragma once

#include "cpu386.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <unordered_map>
#include <vector>

namespace fb {

// A run of instructions with one entry, translated or not.
struct Recompiled386 {
    struct Gap {
        uint16_t at, size;
    };
    const uint8_t *host = nullptr;  // the program's bytes
    uint32_t eip = 0, mode = 0;
    uint32_t last = 0;              // address of the last byte
    uint32_t size = 0;
    const uint8_t *code = nullptr;  // null: the interpreter executes the instruction
    bool sync = false;              // and the devices have to be up to date for it
    int64_t retry = INT64_MAX;      // when to try again to translate
    Cpu386::CodePage *page = nullptr;
    std::vector<Gap> gaps;          // operands the code reads from memory, by offset
    std::vector<int> incoming;      // links that jump here
    std::vector<uint16_t> entries;  // in the jump table, now or earlier
};

// The recompiler's notes about a 4 KB page of the machine's memory.
struct Cpu386::CodePage {
    uint64_t bytes[64] = {};  // a bit for each byte that code was translated from
    const uint8_t *host = nullptr;
    std::vector<Recompiled386 *> blocks;
    // How often each byte of code was overwritten lately. Programs that keep changing
    // an operand get code that reads it from memory.
    std::unique_ptr<uint8_t[]> changes;
    int64_t changesSince = 0;
};

class Recompiler386 {
public:
    static bool supported();
    static std::unique_ptr<Recompiler386> create(Cpu386 &cpu);  // null if the host refuses
    ~Recompiler386();
    Recompiler386(const Recompiler386 &) = delete;
    Recompiler386 &operator=(const Recompiler386 &) = delete;

    int run(int budget);
    void idled(int64_t clocks) { now_ += clocks; }  // that run() was not called for

    void flush();     // forgets all translations
    void unmapped();  // the translation cache was emptied
    void unmapped(const Cpu386::TlbEntry &e);  // a page has gone whose place this is, or was
    void mapped(Cpu386::TlbEntry &e);
    void written(Cpu386::CodePage &page, uint32_t offset, uint32_t size);
    void written(const uint8_t *page, uint32_t offset);

    size_t storedBlocks() const { return storage_.size(); }  // for tests

private:
    friend class Compiler386;
    using Block = Recompiled386;

    // Where code goes that a jump cannot reach directly.
    struct JumpEntry {
        uint32_t eip = 0, base = 0, mode = ~0u, unused = 0;
        const uint8_t *code = nullptr;
        Block *block = nullptr;
    };
    static constexpr size_t kJumpEntries = 1024;

    // A jump from one block to another in the same page.
    struct Link {
        Block *from;
        uint32_t target;
        uint8_t *site;        // of the 32-bit displacement
        const uint8_t *stub;  // leaves the generated code
    };

    struct Key {
        const uint8_t *host;
        uint32_t eip, mode;
        bool operator==(const Key &) const = default;
    };
    struct KeyHash {
        size_t operator()(const Key &k) const
        {
            return size_t((uint64_t(reinterpret_cast<uintptr_t>(k.host)) * 31 + k.eip * 7u + k.mode) * 0x9E3779B97F4A7C15u >> 20);
        }
    };

    Recompiler386(Cpu386 &cpu, uint8_t *memory);

    Block *find();
    void updateMode();
    void nextGeneration();
    Block &translate(const Key &key, const uint8_t *host, uint32_t limit);
    static void mark(const Block &b);
    void invalidate(Block &b);
    void link(int index, Block &to);
    bool changesOften(const Cpu386::CodePage &page, uint32_t offset, uint32_t size) const;
    void importFlags();
    void exportFlags();
    void tickFpu(int used);
    void single();
    bool interpret();
    static bool interpretThunk(Cpu386 *cpu) noexcept;
    static bool flagsThunk(Cpu386 *cpu) noexcept;

    Cpu386 &cpu_;
    uint8_t *const memory_;
    uint8_t *start_ = nullptr;  // of the blocks, after the fixed routines
    uint8_t *next_ = nullptr;
    // The fixed routines.
    void (*enter_)(Cpu386 *, const uint8_t *) = nullptr;
    const uint8_t *leave_ = nullptr, *lookup_ = nullptr, *interpret_ = nullptr, *flags_ = nullptr;
    bool logicClearsAf_ = false;

    std::unordered_map<Key, Block *, KeyHash> blocks_;
    std::unordered_map<const uint8_t *, std::unique_ptr<Cpu386::CodePage>> pages_;
    std::deque<Block> storage_;
    std::vector<Block *> spare_;  // those of them that can be used again
    std::vector<Link> links_;
    std::vector<JumpEntry> jumps_ = std::vector<JumpEntry>(kJumpEntries);

    Cpu386::Segment lastSegments_[6] = {};  // what gen_.seg was made from
    uint32_t segmentMode_ = 0, generation_ = 0;
    int lastLink_ = -1;   // the jump that the generated code was left through
    int budget_ = 0;
    int fpuTicked_ = 0;   // clocks of this run that the coprocessor knows about
    int64_t now_ = 0;     // clocks before this run
    bool repeating_ = false;  // the instruction being repeated has not been overwritten
};

} // namespace fb

// Writes x86-64 machine code. Just the instructions the recompiler needs.
#pragma once

#include <cstdint>
#include <cstring>

namespace fb::x64 {

enum Reg { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum Condition { O, NO, B, AE, E, NE, BE, A, S, NS, P, NP, L, GE, LE, G };
enum Alu { ADD, OR, ADC, SBB, AND, SUB, XOR, CMP };
enum Shift { ROL, ROR, RCL, RCR, SHL, SHR, SHL2, SAR };

// A register or [base + index << scale + disp]; -1 stands for no base or index.
struct Operand {
    int reg = -1;
    int base = -1, index = -1, scale = 0;
    int32_t disp = 0;

    Operand(Reg r) : reg(r) {}
    Operand(int r) : reg(r) {}
    Operand(int b, int i, int s, int32_t d) : base(b), index(i), scale(s), disp(d) {}
    bool isReg() const { return reg >= 0; }
};
inline Operand at(int base, int32_t disp = 0) { return {base, -1, 0, disp}; }
inline Operand at(int base, int index, int scale, int32_t disp) { return {base, index, scale, disp}; }

// Sizes are in bytes. Registers of size 1 are always the low ones, never AH and so on.
class Assembler {
public:
    uint8_t *p = nullptr;

    void byte(uint8_t v) { *p++ = v; }
    void dword(uint32_t v) { std::memcpy(p, &v, 4); p += 4; }
    void qword(uint64_t v) { std::memcpy(p, &v, 8); p += 8; }
    void immediate(int size, uint32_t v)
    {
        if (size == 1) byte(uint8_t(v));
        else if (size == 2) { byte(uint8_t(v)); byte(uint8_t(v >> 8)); }
        else dword(v);
    }

    // An instruction with a ModR/M byte. `op` above 0xFF has a 0F prefix. `rmSize` is the
    // size of the operand if it differs, as in MOVZX.
    void encode(int size, unsigned op, int reg, const Operand &rm, int rmSize = 0)
    {
        if (!rmSize)
            rmSize = size;
        if (size == 2)
            byte(0x66);
        const bool plainReg = size == 1 && reg >= 4 && reg < 8;
        const bool plainRm = rmSize == 1 && rm.isReg() && rm.reg >= 4 && rm.reg < 8;
        const int base = rm.isReg() ? rm.reg : rm.base;
        const int rex = (size == 8 ? 8 : 0) | (reg >= 8 ? 4 : 0) | (rm.index >= 8 ? 2 : 0) | (base >= 8 ? 1 : 0);
        if (rex || plainReg || plainRm)
            byte(uint8_t(0x40 | rex));
        if (op > 0xFF)
            byte(0x0F);
        byte(uint8_t(op));
        const int r = (reg & 7) << 3;
        if (rm.isReg()) {
            byte(uint8_t(0xC0 | r | (rm.reg & 7)));
            return;
        }
        if (rm.base < 0) {  // [index << scale + disp]
            byte(uint8_t(0x04 | r));
            byte(uint8_t(rm.scale << 6 | (rm.index < 0 ? 4 : rm.index & 7) << 3 | 5));
            dword(uint32_t(rm.disp));
            return;
        }
        const bool none = rm.disp == 0 && (rm.base & 7) != 5, small = rm.disp >= -128 && rm.disp < 128;
        const int mod = none ? 0 : small ? 0x40 : 0x80;
        if (rm.index >= 0 || (rm.base & 7) == 4) {
            byte(uint8_t(mod | r | 4));
            byte(uint8_t(rm.scale << 6 | (rm.index < 0 ? 4 : rm.index & 7) << 3 | (rm.base & 7)));
        } else {
            byte(uint8_t(mod | r | (rm.base & 7)));
        }
        if (mod == 0x40) byte(uint8_t(rm.disp));
        else if (mod == 0x80) dword(uint32_t(rm.disp));
    }

    void mov(int size, int to, const Operand &from) { encode(size, size == 1 ? 0x8A : 0x8B, to, from); }
    void store(int size, const Operand &to, int from) { encode(size, size == 1 ? 0x88 : 0x89, from, to); }
    void storeImm(int size, const Operand &to, uint32_t v)
    {
        encode(size, size == 1 ? 0xC6 : 0xC7, 0, to);
        immediate(size, v);
    }
    void movImm(int to, uint32_t v)  // clears the upper half, leaves the flags alone
    {
        if (to >= 8) byte(0x41);
        byte(uint8_t(0xB8 | (to & 7)));
        dword(v);
    }
    void movImm64(int to, uint64_t v)
    {
        byte(uint8_t(0x48 | (to >= 8 ? 1 : 0)));
        byte(uint8_t(0xB8 | (to & 7)));
        qword(v);
    }
    void movzx(int size, int to, const Operand &from, int fromSize) { encode(size, fromSize == 1 ? 0x1B6 : 0x1B7, to, from, fromSize); }
    void movsx(int size, int to, const Operand &from, int fromSize)
    {
        if (fromSize == 4) encode(8, 0x63, to, from, 4);
        else encode(size, fromSize == 1 ? 0x1BE : 0x1BF, to, from, fromSize);
    }
    void lea(int size, int to, const Operand &from) { encode(size, 0x8D, to, from, 8); }

    void alu(Alu op, int size, int to, const Operand &from) { encode(size, unsigned(op << 3 | (size == 1 ? 2 : 3)), to, from); }
    void aluStore(Alu op, int size, const Operand &to, int from) { encode(size, unsigned(op << 3 | (size == 1 ? 0 : 1)), from, to); }
    void aluImm(Alu op, int size, const Operand &to, uint32_t v)
    {
        const int32_t s = size == 2 ? int16_t(v) : int32_t(v);
        const bool small = size == 1 || (s >= -128 && s < 128);
        encode(size, size == 1 ? 0x80 : small ? 0x83 : 0x81, op, to);
        immediate(small ? 1 : size, v);
    }
    void test(int size, const Operand &a, int b) { encode(size, size == 1 ? 0x84 : 0x85, b, a); }
    void testImm(int size, const Operand &a, uint32_t v)
    {
        encode(size, size == 1 ? 0xF6 : 0xF7, 0, a);
        immediate(size, v);
    }
    void shift(Shift op, int size, const Operand &to, int count)
    {
        encode(size, (size == 1 ? 0xC0 : 0xC1) + (count == 1 ? 0x10 : 0), op, to);
        if (count != 1) byte(uint8_t(count));
    }
    void shiftCl(Shift op, int size, const Operand &to) { encode(size, size == 1 ? 0xD2 : 0xD3, op, to); }
    // op: 0 TEST, 2 NOT, 3 NEG, 4 MUL, 5 IMUL, 6 DIV, 7 IDIV
    void group3(int op, int size, const Operand &to) { encode(size, size == 1 ? 0xF6 : 0xF7, op, to); }
    void incDec(bool down, int size, const Operand &to) { encode(size, size == 1 ? 0xFE : 0xFF, down, to); }
    void imul(int size, int to, const Operand &from) { encode(size, 0x1AF, to, from); }
    void bswap(int reg)
    {
        if (reg & 8) byte(0x41);
        byte(0x0F), byte(uint8_t(0xC8 | (reg & 7)));
    }
    // op: 4 BT, 5 BTS, 6 BTR, 7 BTC
    void bitImm(int op, int size, const Operand &to, int bit) { encode(size, 0x1BA, op, to); byte(uint8_t(bit)); }
    void bit(int op, int size, const Operand &to, int bitReg) { encode(size, 0x183u | unsigned(op) << 3, bitReg, to); }
    void setcc(Condition cc, const Operand &to) { encode(1, 0x190u | cc, 0, to); }
    void cmov(Condition cc, int to, const Operand &from) { encode(4, 0x140u | cc, to, from); }

    void pushReg(int r) { if (r >= 8) byte(0x41); byte(uint8_t(0x50 | (r & 7))); }
    void popReg(int r) { if (r >= 8) byte(0x41); byte(uint8_t(0x58 | (r & 7))); }
    void lahf() { byte(0x9F); }
    void sahf() { byte(0x9E); }
    void cdq(bool wide = false) { if (wide) byte(0x48); byte(0x99); }
    void ret() { byte(0xC3); }
    void jumpTo(const Operand &to) { encode(4, 0xFF, 4, to, 8); }
    void callReg(int r) { encode(4, 0xFF, 2, r, 8); }

    // Jumps return where their displacement is, for bind().
    uint8_t *jcc(Condition cc) { byte(0x0F); byte(uint8_t(0x80 | cc)); dword(0); return p - 4; }
    uint8_t *jmp() { byte(0xE9); dword(0); return p - 4; }
    void jmp(const uint8_t *to) { patch(jmp(), to); }
    void jcc(Condition cc, const uint8_t *to) { patch(jcc(cc), to); }
    void call(const uint8_t *to) { byte(0xE8); dword(0); patch(p - 4, to); }
    void bind(uint8_t *site) const { patch(site, p); }
    static void patch(uint8_t *site, const uint8_t *to)
    {
        const int32_t rel = int32_t(to - (site + 4));
        std::memcpy(site, &rel, 4);
    }
    // Short ones, for a few instructions.
    uint8_t *jccShort(Condition cc) { byte(uint8_t(0x70 | cc)); byte(0); return p - 1; }
    void bindShort(uint8_t *site) const { *site = uint8_t(p - (site + 1)); }
};

} // namespace fb::x64

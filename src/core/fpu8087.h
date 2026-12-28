// Intel 8087, 80287 and 80387 math coprocessors, and the 80486's own unit, which is a
// faster 80387.
//
// All arithmetic is done in software on the 80-bit format, so results do not
// depend on the host. The first two models have projective infinity after FINIT,
// one kind of NaN that always signals an invalid operation, FPREM without FPREM1
// and no FSIN or FCOS. Two simplifications: unnormal operands are taken by value,
// and FPTAN always returns 1 as the denominator of its result.
#pragma once

#include <array>
#include <cstdint>

namespace fb {

class Fpu {
public:
    enum class Model { I8087, I80287, I80387, I80486 };
    enum Exception : uint8_t { I = 0x01, D = 0x02, Z = 0x04, O = 0x08, U = 0x10, P = 0x20 };

    // An 80-bit register: sign and exponent, then the significand with its explicit top bit.
    struct Reg {
        uint64_t sig = 0;
        uint16_t se = 0;
    };

    // The operand of a memory form. The processor moves the bytes.
    struct Operand {
        int size = 0;
        bool write = false;
    };
    static constexpr int kMaxOperand = 108;

    // Where the instruction and its operand are, for exception handlers. The last two
    // choose the 387's layout of the saved environment.
    struct Pointers {
        uint16_t cs = 0;
        uint32_t ip = 0;
        uint16_t segment = 0;
        uint32_t offset = 0;
        bool protectedMode = false, wide = false;
    };

    // The coprocessor runs `numerator / denominator` processor clocks per clock of its own.
    explicit Fpu(Model model, int numerator = 1, int denominator = 1)
        : model_(model), numerator_(numerator), denominator_(denominator) { reset(); }

    void reset();  // the RESET pin

    // `opcode` is the low three bits of the ESC byte followed by the ModR/M byte.
    // `wide` is the 386's 32-bit operand size, which changes saved environments.
    static Operand operand(unsigned opcode, bool wide = false);
    // Whether the processor must wait for the previous instruction; the FNxxx forms do not.
    static bool synchronizes(unsigned opcode);
    // Executes an instruction. `data` holds the memory operand or receives it; false
    // means that an unmasked exception kept a result from being stored.
    bool execute(unsigned opcode, uint8_t *data, const Pointers &at);

    // Busy with the last instruction, counted in processor clocks.
    int busyClocks() const { return busy_; }
    void tick(int processorClocks) { busy_ = busy_ > processorClocks ? busy_ - processorClocks : 0; }

    bool exceptionPending() const { return sw_ & ~cw_ & 0x3F; }
    // The 8087's INT pin or the other models' ERROR pin.
    bool interrupt() const
    {
        return exceptionPending() && !(model_ == Model::I8087 && (cw_ & 0x80));
    }

    Model model() const { return model_; }
    uint16_t controlWord() const { return cw_; }
    uint16_t statusWord() const;
    uint16_t tagWord() const;
    const Reg &st(int i) const { return reg_[size_t(top_ + i) & 7]; }

private:
    struct Num;
    struct Wide;

    static Num unpack(const Reg &r);
    bool is387() const { return model_ >= Model::I80387; }
    int busyTime() const;
    bool masked(uint8_t exception);  // records it; true if the program masked it
    bool stackFault(bool overflow);
    bool propagate(Reg &nan);
    int rounding() const { return cw_ >> 10 & 3; }
    int precision() const;
    bool affine() const { return is387() || (cw_ & 0x1000); }

    // Results. All of them raise the exceptions that rounding causes.
    Reg pack(bool negative, int exponent, uint64_t hi, uint64_t lo, int bits = 64);
    Reg pack(const Wide &w);
    bool roundUp(bool negative, bool odd, uint64_t rest) const;
    uint64_t toInteger(const Num &n, bool &inexact, bool &tooLarge) const;

    // Register stack.
    bool fetch(int i, Reg &out);
    void set(int i, const Reg &r);
    bool push(const Reg &r);
    bool roomForSecond();
    void pop();
    void setCodes(int c3, int c2, int c0);

    // Operand conversion; false when an unmasked exception ends the instruction.
    bool loadReal(const uint8_t *data, int size, Reg &out);
    bool storeReal(uint8_t *data, int size, const Reg &r);
    static Reg fromInteger(int64_t v);
    bool storeInteger(uint8_t *data, int size, const Reg &r);
    static Reg fromBcd(const uint8_t *data);
    bool storeBcd(uint8_t *data, const Reg &r);

    bool invalid(Reg &out);
    bool operandsValid(const Num &a, const Num &b, const Reg &ra, const Reg &rb, Reg &out, bool &done);
    bool arithmetic(int op, const Reg &a, const Reg &b, Reg &out);
    bool add(const Num &a, const Num &b, bool subtract, Reg &out);
    bool multiply(const Num &a, const Num &b, Reg &out);
    bool divide(const Num &a, const Num &b, Reg &out);
    bool compare(const Reg &a, const Reg &b, bool quiet = false);

    void squareRoot();
    void remainder(bool nearest);
    void roundToInteger();
    void scale();
    void extract();
    void examine();
    bool outOfRange(const Num &n);
    void sineCosine(bool wantSine, bool wantCosine);
    void tangent();
    void arcTangent();
    void power();
    void logarithm(bool plusOne);

    void initialize();
    void storeEnvironment(uint8_t *data) const;
    void loadEnvironment(const uint8_t *data);
    bool executeMemory(unsigned opcode, uint8_t *data);
    void executeRegister(unsigned opcode);

    const Model model_;
    const int numerator_, denominator_;
    std::array<Reg, 8> reg_{};
    std::array<bool, 8> empty_{};
    int top_ = 0;
    uint16_t cw_ = 0, sw_ = 0;  // sw_ holds the exception flags and condition codes only
    bool protectedMode_ = false, wide_ = false;
    Pointers at_;
    uint16_t opcode_ = 0;
    int busy_ = 0;
    int clocks_ = 0;            // of the current instruction, in its own clocks
};

} // namespace fb

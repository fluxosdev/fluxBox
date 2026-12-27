// Intel 8237A DMA controller with the PC's 4-bit page registers.
#pragma once

#include <cstdint>
#include <functional>

namespace fb {

class Dma8237 {
public:
    using ReadMem = std::function<uint8_t(uint32_t)>;
    using WriteMem = std::function<void(uint32_t, uint8_t)>;

    void connect(ReadMem r, WriteMem w) { readMem_ = std::move(r); writeMem_ = std::move(w); }
    void reset();

    // Device side. Each call moves one byte if the channel is ready to service
    // the request, returning false when it is masked or disabled.
    // `terminal` is set when this byte reached terminal count.
    bool deviceToMemory(int channel, uint8_t value, bool &terminal);
    bool memoryToDevice(int channel, uint8_t &value, bool &terminal);
    bool refresh();  // channel 0 dummy read cycle

    // CPU clocks stolen from the processor since the last call.
    int takeStolenClocks() { const int c = stolen_; stolen_ = 0; return c; }

    uint8_t read(int reg);
    void write(int reg, uint8_t v);
    uint8_t readPage(int reg) const { return page_[reg & 3]; }
    void writePage(int reg, uint8_t v) { page_[reg & 3] = v & 0x0F; }

private:
    struct Channel {
        uint16_t baseAddr = 0, baseCount = 0;
        uint16_t addr = 0, count = 0;
        uint8_t mode = 0;
    };
    bool ready(int channel) const { return !(command_ & 0x04) && !(mask_ & (1 << channel)); }
    uint32_t address(int channel) const;
    bool advance(int channel);

    Channel ch_[4];
    uint8_t page_[4] = {};
    uint8_t command_ = 0, status_ = 0, mask_ = 0x0F, temp_ = 0;
    bool highByte_ = false;
    int stolen_ = 0;
    ReadMem readMem_;
    WriteMem writeMem_;
};

} // namespace fb

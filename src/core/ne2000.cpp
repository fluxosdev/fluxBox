#include "ne2000.h"

#include "quiet.h"

#include <algorithm>
#include <utility>

namespace fb {

namespace {
constexpr int kPollClocks = 4773;  // a millisecond
constexpr size_t kShortestFrame = 60, kLongestFrame = 1514;
constexpr int kPage = 256;

// The command register.
constexpr uint8_t kStop = 0x01, kStart = 0x02, kTransmit = 0x04;
// The interrupt status register.
constexpr uint8_t kReceived = 0x01, kSent = 0x02, kRemoteDone = 0x40, kResetDone = 0x80;

// The time of a frame at 10 Mbit/s, with its preamble, its checksum and the gap after it. A byte
// takes 0.8 us, and a clock 22/105 us.
int wireClocks(size_t bytes) { return int((std::max(bytes, kShortestFrame) + 24) * 42 / 11); }

// Which of the 64 bits of the multicast filter an address belongs to: the top of its CRC.
int multicastBit(const uint8_t *address)
{
    uint32_t crc = 0xFFFFFFFF;
    for (int i = 0; i < 6; ++i)
        for (int bit = 0; bit < 8; ++bit) {
            const bool feedback = (crc >> 31) ^ (address[i] >> bit & 1);
            crc = crc << 1 ^ (feedback ? 0x04C11DB7 : 0);
        }
    return int(crc >> 26);
}
} // namespace

Ne2000::Ne2000(bool wide, std::unique_ptr<NetworkLink> link)
    : wide_(wide), link_(std::move(link)), ramBase_(wide ? 0x4000 : 0x2000), ram_(wide ? 0x4000 : 0x2000)
{
    std::copy(kAddress.begin(), kAddress.end(), prom_.begin());
    prom_[14] = prom_[15] = 0x57;  // tells drivers that this is Novell's card
    reset();
}

void Ne2000::reset()
{
    std::fill(ram_.begin(), ram_.end(), uint8_t(0));
    ringStart_ = ringStop_ = boundary_ = current_ = 0;
    sendPage_ = sendStatus_ = receiveStatus_ = 0;
    sendCount_ = remoteAddress_ = remoteCount_ = 0;
    receiveConfig_ = sendConfig_ = dataConfig_ = 0;
    address_ = {};
    multicast_ = {};
    resetController();
    nextPoll_ = kPollClocks;
    if (link_)
        link_->reset();
}

// What the reset line changes; the other registers keep their contents.
void Ne2000::resetController()
{
    command_ = 0x20 | kStop;
    running_ = false;
    status_ = kResetDone;
    mask_ = 0;
    sendConfig_ &= uint8_t(~0x06);
    dataConfig_ &= uint8_t(~0x04);
    remote_ = Remote::None;
    sending_ = arriving_ = 0;
    waiting_ = false;
}

// ---------------------------------------------------------------------------
// The card's memory and the data port
// ---------------------------------------------------------------------------

uint8_t Ne2000::memory(uint16_t at) const
{
    if (at < 0x20)  // on the 16-bit card, each byte of the PROM takes up a word
        return prom_[size_t(wide_ ? at >> 1 : at & 0x0F)];
    return at >= ramBase_ && size_t(at - ramBase_) < ram_.size() ? ram_[size_t(at - ramBase_)] : 0xFF;
}

void Ne2000::store(uint16_t at, uint8_t v)
{
    if (at >= ramBase_ && size_t(at - ramBase_) < ram_.size())
        ram_[size_t(at - ramBase_)] = v;
}

void Ne2000::advanceRemote(int bytes)
{
    remoteAddress_ = uint16_t(remoteAddress_ + bytes);
    if (remoteAddress_ == ringStop_ * kPage)
        remoteAddress_ = uint16_t(ringStart_ * kPage);
    remoteCount_ = uint16_t(std::max(0, remoteCount_ - bytes));
    if (remoteCount_)
        return;
    if (remote_ == Remote::Send) {  // has read a whole frame, and frees its memory
        boundary_ = nextFrame_;
        retryDelivery();
    }
    remote_ = Remote::None;
    status_ |= kRemoteDone;
}

uint16_t Ne2000::readWord()
{
    if (remote_ != Remote::Read && remote_ != Remote::Send)
        return 0xFFFF;
    const uint16_t at = remoteAddress_ & 0xFFFE;
    const uint16_t v = uint16_t(memory(at) | memory(at + 1) << 8);
    advanceRemote(2);
    return v;
}

void Ne2000::writeWord(uint16_t v)
{
    if (remote_ != Remote::Write)
        return;
    const uint16_t at = remoteAddress_ & 0xFFFE;
    store(at, uint8_t(v));
    store(at + 1, uint8_t(v >> 8));
    advanceRemote(2);
}

uint8_t Ne2000::read(int reg)
{
    if (reg < 0x10)
        return readRegister(reg);
    if (reg >= 0x18) {
        resetController();
        return 0xFF;
    }
    if (wide_ && (dataConfig_ & 0x01))
        return uint8_t(readWord());  // the controller moves a word all the same
    if (remote_ != Remote::Read && remote_ != Remote::Send)
        return 0xFF;
    const uint8_t v = memory(remoteAddress_);
    advanceRemote(1);
    return v;
}

void Ne2000::write(int reg, uint8_t v)
{
    if (reg < 0x10) {
        writeRegister(reg, v);
    } else if (reg >= 0x18) {
        // The end of the reset, which reading the port has started.
    } else if (wide_ && (dataConfig_ & 0x01)) {
        writeWord(uint16_t(v | v << 8));
    } else if (remote_ == Remote::Write) {
        store(remoteAddress_, v);
        advanceRemote(1);
    }
}

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------

void Ne2000::command(uint8_t v)
{
    // Clearing the transmit bit does not stop a frame.
    command_ = uint8_t((v & ~kTransmit) | (command_ & kTransmit));
    if (v & kStop) {
        running_ = false;
        status_ |= kResetDone;
        waiting_ = false;
    } else if (v & kStart) {
        running_ = true;
        status_ &= uint8_t(~kResetDone);
    }

    switch (v >> 3 & 7) {
    case 0: break;
    case 1: remote_ = Remote::Read; break;
    case 2: remote_ = Remote::Write; break;
    case 3:  // the oldest frame in the ring, whose length is in its header
        remote_ = Remote::Send;
        remoteAddress_ = uint16_t(boundary_ * kPage);
        nextFrame_ = memory(remoteAddress_ + 1);
        remoteCount_ = uint16_t(memory(remoteAddress_ + 2) | memory(remoteAddress_ + 3) << 8);
        break;
    default: remote_ = Remote::None; break;
    }
    if (remote_ != Remote::None && remoteCount_ == 0) {
        remote_ = Remote::None;
        status_ |= kRemoteDone;
    }

    if ((v & kTransmit) && running_ && !sending_)
        startSending();
}

uint8_t Ne2000::readRegister(int reg)
{
    if (reg == 0)
        return command_;
    switch (command_ >> 6) {
    case 0:
        switch (reg) {
        case 0x1: return 0;  // where the controller is in the frame that it is receiving
        case 0x2: return current_;
        case 0x3: return boundary_;
        case 0x4: return sendStatus_;
        case 0x7: return status_;
        case 0x8: return uint8_t(remoteAddress_);
        case 0x9: return uint8_t(remoteAddress_ >> 8);
        case 0xC: return receiveStatus_;
        case 0x5: case 0x6: case 0xD: case 0xE: case 0xF: return 0;  // collisions, FIFO and errors
        default: return 0xFF;
        }
    case 1:
        if (reg <= 6)
            return address_[size_t(reg - 1)];
        return reg == 7 ? current_ : multicast_[size_t(reg - 8)];
    case 2:
        switch (reg) {
        case 0x1: return ringStart_;
        case 0x2: return ringStop_;
        case 0x4: return sendPage_;
        case 0xC: return receiveConfig_ | 0xC0;
        case 0xD: return sendConfig_ | 0xE0;
        case 0xE: return dataConfig_ | 0x80;
        case 0xF: return mask_ | 0x80;
        default: return 0xFF;
        }
    default: return 0xFF;
    }
}

void Ne2000::writeRegister(int reg, uint8_t v)
{
    if (reg == 0) {
        command(v);
        return;
    }
    if (command_ >> 6 == 1) {
        if (reg <= 6)
            address_[size_t(reg - 1)] = v;
        else if (reg == 7)
            current_ = v;
        else
            multicast_[size_t(reg - 8)] = v;
        return;
    }
    if (command_ >> 6 != 0)
        return;
    switch (reg) {
    case 0x1: ringStart_ = v; break;
    case 0x2: ringStop_ = v; break;
    case 0x3:
        boundary_ = v;
        retryDelivery();
        break;
    case 0x4: sendPage_ = v; break;
    case 0x5: sendCount_ = uint16_t((sendCount_ & 0xFF00) | v); break;
    case 0x6: sendCount_ = uint16_t((sendCount_ & 0x00FF) | v << 8); break;
    case 0x7: status_ &= uint8_t(~v | kResetDone); break;
    case 0x8: remoteAddress_ = uint16_t((remoteAddress_ & 0xFF00) | v); break;
    case 0x9: remoteAddress_ = uint16_t((remoteAddress_ & 0x00FF) | v << 8); break;
    case 0xA: remoteCount_ = uint16_t((remoteCount_ & 0xFF00) | v); break;
    case 0xB: remoteCount_ = uint16_t((remoteCount_ & 0x00FF) | v << 8); break;
    case 0xC: receiveConfig_ = v & 0x3F; break;
    case 0xD: sendConfig_ = v & 0x1F; break;
    case 0xE: dataConfig_ = v & 0x7F; break;
    case 0xF: mask_ = v & 0x7F; break;
    }
}

// ---------------------------------------------------------------------------
// The wire
// ---------------------------------------------------------------------------

void Ne2000::startSending()
{
    command_ |= kTransmit;
    sendStatus_ = 0;
    outgoing_.resize(std::min<size_t>(sendCount_, kLongestFrame));
    for (size_t i = 0; i < outgoing_.size(); ++i)
        outgoing_[i] = memory(uint16_t(size_t(sendPage_ * kPage) + i));
    sending_ = wireClocks(sendCount_);
}

void Ne2000::finishSending()
{
    sending_ = 0;
    command_ &= uint8_t(~kTransmit);
    sendStatus_ = 0x01;
    status_ |= kSent;
    const bool loopback = sendConfig_ & 0x06;
    if (link_ && !loopback)
        link_->send(outgoing_);
}

void Ne2000::fetchFrame()
{
    if (!link_ || arriving_ || waiting_ || !link_->receive(incoming_))
        return;
    incoming_.resize(std::clamp(incoming_.size(), kShortestFrame, kLongestFrame));
    arriving_ = wireClocks(incoming_.size());
}

bool Ne2000::wanted() const
{
    const bool monitor = receiveConfig_ & 0x20, loopback = sendConfig_ & 0x06;
    if (!running_ || monitor || loopback)
        return false;
    if (receiveConfig_ & 0x10)
        return true;
    if (!(incoming_[0] & 1))
        return std::equal(address_.begin(), address_.end(), incoming_.begin());
    if (std::all_of(incoming_.begin(), incoming_.begin() + 6, [](uint8_t v) { return v == 0xFF; }))
        return receiveConfig_ & 0x04;
    const int bit = multicastBit(incoming_.data());
    return (receiveConfig_ & 0x08) && (multicast_[size_t(bit / 8)] >> bit % 8 & 1);
}

// Puts the frame into the ring of pages, after a header of four bytes. A real card loses frames that
// find no room, and tells the driver of an overflow. Here they wait at the other end of the cable.
void Ne2000::deliver()
{
    waiting_ = false;
    if (!wanted() || ringStart_ >= ringStop_ || current_ < ringStart_ || current_ >= ringStop_)
        return;
    const int ring = ringStop_ - ringStart_;
    const int length = int(incoming_.size()) + 4;
    const int pages = (length + 4 + kPage - 1) / kPage;  // the checksum is stored, but not counted
    const int room = boundary_ > current_ ? boundary_ - current_ : ring - (current_ - boundary_);
    if (pages >= room) {  // a full ring would look like an empty one
        waiting_ = pages < ring;
        return;
    }
    const int next = ringStart_ + (current_ - ringStart_ + pages) % ring;
    receiveStatus_ = uint8_t(0x01 | (incoming_[0] & 1 ? 0x20 : 0));
    uint16_t at = uint16_t(current_ * kPage);
    const auto put = [&](uint8_t v) {
        store(at++, v);
        if (at == ringStop_ * kPage)
            at = uint16_t(ringStart_ * kPage);
    };
    for (int v : {int(receiveStatus_), next, length & 0xFF, length >> 8})
        put(uint8_t(v));
    for (uint8_t v : incoming_)
        put(v);
    current_ = uint8_t(next);
    status_ |= kReceived;
}

void Ne2000::retryDelivery()
{
    if (!waiting_)
        return;
    deliver();
    fetchFrame();
}

void Ne2000::tick(int clocks)
{
    bool changed = false;
    if (sending_ && (sending_ -= clocks) <= 0) {
        finishSending();
        changed = true;
    }
    if (arriving_ && (arriving_ -= clocks) <= 0) {
        arriving_ = 0;
        deliver();
        changed = true;
    }
    for (nextPoll_ -= clocks; nextPoll_ <= 0; nextPoll_ += kPollClocks) {
        if (link_)
            link_->poll(kPollClocks);
        changed = true;
    }
    if (changed)  // the next frame starts now, and not when these clocks began
        fetchFrame();
}

int Ne2000::quietClocks() const
{
    int quiet = link_ ? quietFor(nextPoll_) : kQuiet;
    if (sending_)
        quiet = std::min(quiet, sending_);
    if (arriving_)
        quiet = std::min(quiet, arriving_);
    return quiet;
}

} // namespace fb

// The network card and libslirp behind it. The card's cable leads to a test; libslirp talks to real
// sockets, all of them on this computer.
//
//   network_test card|link|packets|tcp|closing
#include "core/ne2000.h"
#include "core/slirp_network.h"
#include "host_socket.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int failures = 0;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            ++failures;                                                         \
            std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #condition); \
        }                                                                       \
    } while (false)

using Bytes = std::vector<uint8_t>;

Bytes pattern(size_t size, unsigned seed = 1)
{
    Bytes b(size);
    for (uint8_t &v : b)
        v = uint8_t((seed = seed * 1103515245 + 12345) >> 16);
    return b;
}

// ---------------------------------------------------------------------------
// The card
// ---------------------------------------------------------------------------

struct FakeLink final : fb::NetworkLink {
    std::vector<Bytes> sent;
    std::deque<Bytes> coming;
    int polled = 0;
    void send(std::span<const uint8_t> f) override { sent.emplace_back(f.begin(), f.end()); }
    bool receive(Frame &f) override
    {
        if (coming.empty())
            return false;
        f = coming.front();
        coming.pop_front();
        return true;
    }
    void poll(int clocks) override { polled += clocks; }
};

struct Card {
    explicit Card(bool isWide)
        : wide(isWide), first(isWide ? 0x40 : 0x20), stop(isWide ? 0x80 : 0x40), ring(first + 6)
    {
        auto l = std::make_unique<FakeLink>();
        link = l.get();
        card = std::make_unique<fb::Ne2000>(wide, std::move(l));
    }
    void out(int reg, int v) { card->write(reg, uint8_t(v)); }
    int in(int reg) { return card->read(reg); }
    void remote(int command, int address, size_t size)
    {
        out(0x0, 0x22);
        out(0xA, int(size) & 0xFF);
        out(0xB, int(size) >> 8);
        out(0x8, address & 0xFF);
        out(0x9, address >> 8);
        out(0x0, command);
    }
    Bytes readMemory(int address, size_t size)
    {
        remote(0x0A, address, size);
        return take(size);
    }
    Bytes take(size_t size)
    {
        Bytes b;
        while (b.size() < size) {
            if (!card->takesWords(0x10)) {
                b.push_back(uint8_t(in(0x10)));
                continue;
            }
            const int v = card->readWord();
            b.push_back(uint8_t(v));
            b.push_back(uint8_t(v >> 8));
        }
        b.resize(size);
        return b;
    }
    void writeMemory(int address, const Bytes &b)
    {
        remote(0x12, address, b.size());
        for (size_t i = 0; i < b.size(); i += card->takesWords(0x10) ? 2 : 1) {
            if (card->takesWords(0x10))
                card->writeWord(uint16_t(b[i] | (i + 1 < b.size() ? b[i + 1] : 0) << 8));
            else
                out(0x10, b[i]);
        }
    }
    // As a driver does it: address 02 00 00 00 00 01, broadcasts wanted.
    void start(int receive = 0x04)
    {
        out(0x0, 0x21);
        out(0xE, wide ? 0x49 : 0x48);
        out(0xC, receive);
        out(0xD, 0);
        out(0x1, ring);
        out(0x2, stop);
        out(0x3, ring);
        out(0x7, 0xFF);
        out(0xF, 0x03);
        out(0x0, 0x61);
        for (int i = 0; i < 6; ++i)
            out(1 + i, own[size_t(i)]);
        for (int i = 8; i < 16; ++i)
            out(i, 0);
        out(0x7, ring + 1);
        out(0x0, 0x22);
        next = ring + 1;
    }
    int current()
    {
        out(0x0, 0x62);
        const int c = in(0x7);
        out(0x0, 0x22);
        return c;
    }
    bool hasFrame() { return current() != next; }
    // Takes the next frame out of the ring, and checks its header.
    Bytes frame()
    {
        const Bytes header = readMemory(next * 256, 4);
        const size_t size = size_t(header[2] | header[3] << 8) - 4;
        CHECK((header[0] & 0x01) && size >= 60 && size <= 1514);
        Bytes f = readMemory(next * 256 + 4, std::min<size_t>(size, 1514));
        next = header[1];
        CHECK(next >= ring && next < stop);
        out(0x3, next == ring ? stop - 1 : next - 1);
        return f;
    }
    void run(int clocks)
    {
        for (; clocks > 0; clocks -= 10)
            card->tick(10);
    }

    const std::array<uint8_t, 6> own{2, 0, 0, 0, 0, 1};
    const bool wide;
    const int first, stop, ring;
    int next = 0;
    FakeLink *link;
    std::unique_ptr<fb::Ne2000> card;
};

Bytes frameTo(std::initializer_list<int> address, size_t size, unsigned seed = 1)
{
    Bytes f = pattern(size, seed);
    std::transform(address.begin(), address.end(), f.begin(), [](int v) { return uint8_t(v); });
    return f;
}
const std::initializer_list<int> kOwn{2, 0, 0, 0, 0, 1}, kAll{255, 255, 255, 255, 255, 255}, kOther{2, 0, 0, 0, 0, 9};

void testCard(bool wide)
{
    Card c(wide);
    // How Linux looks for it.
    CHECK(c.in(0x0) == 0x21);
    c.out(0x0, 0x21 | 0x40);
    c.out(0xD, 0xFF);
    c.out(0x0, 0x20);
    CHECK(c.in(0xD) == 0 && c.in(0xD) == 0);
    c.out(0x7, 0xFF);
    CHECK(c.in(0x7) == 0x80);  // stays while it is stopped
    c.out(0x0, 0x22);
    CHECK(c.in(0x7) == 0);
    CHECK(c.in(0x1F) == 0xFF && c.in(0x7) == 0x80 && c.in(0x0) == 0x21);

    c.out(0xE, 0x48);  // bytes
    const Bytes prom = c.readMemory(0, 32);
    for (size_t i = 0; i < 16; ++i) {
        const int want = i < 6 ? fb::Ne2000::kAddress[i] : i >= 14 ? 0x57 : 0;
        CHECK(prom[wide ? 2 * i : i] == want && prom[wide ? 2 * i + 1 : i + 16] == want);
    }
    CHECK(c.in(0x7) & 0x40);
    c.out(0x7, 0x40);
    CHECK(!(c.in(0x7) & 0x40));
    CHECK(c.in(0x10) == 0xFF);  // nothing to read any more

    // The memory, in both widths. There is none below it.
    const Bytes data = pattern(1001);
    c.writeMemory(c.first * 256, data);
    CHECK(c.readMemory(c.first * 256, data.size()) == data);
    CHECK(c.in(0x8) == ((c.first * 256 + 1001) & 0xFF) && c.in(0x9) == c.first + 3);
    c.writeMemory(0x1000, data);
    CHECK(c.readMemory(0x1000, 4) == Bytes(4, 0xFF));
    CHECK(c.card->takesWords(0x10) == false);
    c.out(0xE, 0x49);
    CHECK(c.card->takesWords(0x10) == wide && !c.card->takesWords(0x11) && !c.card->takesWords(0x0));
    const Bytes even = pattern(1000, 5);
    c.writeMemory(c.first * 256 + 512, even);
    CHECK(c.readMemory(c.first * 256 + 512, even.size()) == even);
    c.out(0x0, 0x22);
    c.out(0xA, 0);
    c.out(0xB, 0);
    c.out(0x7, 0x40);
    c.out(0x0, 0x0A);
    CHECK(c.in(0x7) & 0x40);  // of nothing: done at once

    // The remote transfer goes around the ring.
    c.start();
    c.writeMemory(c.stop * 256 - 100, pattern(200, 7));
    const Bytes wrapped = pattern(200, 7);
    CHECK(c.readMemory(c.stop * 256 - 100, 200) == wrapped);
    CHECK(c.readMemory(c.ring * 256, 100) == Bytes(wrapped.begin() + 100, wrapped.end()));
    c.out(0x0, 0xA2);
    CHECK(c.in(0x1) == c.ring && c.in(0x2) == c.stop && (c.in(0xC) & 0x3F) == 0x04);
}

void testTraffic(bool wide)
{
    Card c(wide);
    c.start();
    // A frame of 1000 bytes is on the wire for 0.82 ms.
    const Bytes data = frameTo(kOther, 1000);
    c.writeMemory(c.first * 256, data);
    c.out(0x4, c.first);
    c.out(0x5, 1000 & 0xFF);
    c.out(0x6, 1000 >> 8);
    c.out(0x7, 0xFF);
    CHECK(!c.card->irq());
    c.out(0x0, 0x26);
    CHECK(c.in(0x0) & 0x04);
    int clocks = 0;
    for (; !c.card->irq() && clocks < 100000; ++clocks)
        c.card->tick(1);
    CHECK(std::abs(clocks - 3910) < 10);
    CHECK(c.in(0x7) == 0x02 && c.in(0x4) == 0x01 && !(c.in(0x0) & 0x04));
    CHECK(c.link->sent.size() == 1 && c.link->sent[0] == data);
    c.out(0x7, 0x02);
    CHECK(!c.card->irq());
    c.out(0xD, 0x02);  // loopback: nothing leaves the card
    c.out(0x0, 0x26);
    c.run(5000);
    CHECK(c.in(0x7) == 0x02 && c.link->sent.size() == 1);
    c.out(0xD, 0);
    c.out(0x7, 0x02);

    // Which frames it wants.
    const auto arrives = [&c](std::initializer_list<int> address) {
        c.link->coming.push_back(frameTo(address, 100));
        c.run(20000);
        const bool here = c.hasFrame();
        if (here)
            c.frame();
        c.out(0x7, 0xFF);
        return here;
    };
    const std::initializer_list<int> multicast{0x01, 0x00, 0x5E, 0x00, 0x00, 0x01};
    CHECK(arrives(kOwn) && arrives(kAll) && !arrives(kOther) && !arrives(multicast));
    c.out(0xC, 0x00);
    CHECK(arrives(kOwn) && !arrives(kAll));
    c.out(0xC, 0x08);
    CHECK(!arrives(multicast));
    c.out(0x0, 0x62);
    c.out(0x8 + 3, 0x80);  // bit 31 is that of all hosts, 224.0.0.1
    c.out(0x0, 0x22);
    CHECK(arrives(multicast));
    c.out(0x0, 0x62);
    c.out(0x8 + 3, 0x7F);
    c.out(0x0, 0x22);
    CHECK(!arrives(multicast));
    c.out(0xC, 0x10);
    CHECK(arrives(kOther));
    c.out(0xC, 0x20);
    CHECK(!arrives(kOwn));
    c.out(0xC, 0x04);
    c.out(0x0, 0x21);
    CHECK(!arrives(kOwn));
    c.start();

    // Many frames of all sizes, more than fit at once: all of them arrive, in order.
    std::vector<Bytes> all;
    for (unsigned i = 0; i < 300; ++i)
        all.push_back(frameTo(kOwn, 60 + i * 37 % 1455, i + 1));
    c.link->coming.assign(all.begin(), all.end());
    size_t got = 0, together = 0;
    for (int i = 0; i < 2000 && got < all.size(); ++i) {
        c.run(i % 50 == 0 ? 150000 : 3000);
        size_t now = 0;
        for (; c.hasFrame() && got < all.size(); ++got, ++now) {
            const bool same = c.frame() == all[got];
            CHECK(same);
        }
        together = std::max(together, now);
    }
    CHECK(got == all.size() && together > 3);

    // The "send packet" command takes a frame out by itself.
    c.link->coming.push_back(frameTo(kOwn, 300, 9));
    c.run(20000);
    c.out(0x3, c.next);
    const int after = c.current();
    c.out(0x0, 0x1A);
    const Bytes whole = c.take(304);
    CHECK(Bytes(whole.begin() + 4, whole.end()) == frameTo(kOwn, 300, 9) && c.in(0x3) == after);

    // Registers without sense must do no harm.
    for (auto [start, stop, current] : {std::array{0, 0, 0}, {0x80, 0x40, 0x60}, {0x46, 0x47, 0x46}, {0, 0xFF, 0xFE}}) {
        c.start();
        c.out(0x1, start);
        c.out(0x2, stop);
        c.out(0x0, 0x62);
        c.out(0x7, current);
        c.out(0x0, 0x22);
        for (int i = 0; i < 20; ++i)
            c.link->coming.push_back(frameTo(kOwn, 1514));
        c.run(200000);
        c.out(0x4, 0xFF);
        c.out(0x5, 0xFF);
        c.out(0x6, 0xFF);
        c.out(0x0, 0x26);
        c.run(300000);
        c.card->reset();
        c.link->coming.clear();
    }

    // With no cable, frames go nowhere.
    fb::Ne2000 alone(wide);
    for (auto [reg, v] : {std::pair{0x0, 0x22}, {0x5, 60}, {0xF, 0x02}, {0x0, 0x26}})
        alone.write(reg, uint8_t(v));
    for (int i = 0; i < 1000; ++i)
        alone.tick(1);
    CHECK(alone.irq());
}

// It makes no difference whether the card sees every clock or only when it asks; see quiet.h.
void testQuiet()
{
    Card a(true), b(true);
    int owed = 0, quiet = 0, different = 0, interrupts = 0;
    for (Card *c : {&a, &b}) {
        c->start();
        for (unsigned i = 0; i < 100; ++i)
            c->link->coming.push_back(frameTo(kOwn, 60 + i * 97 % 1400, i));
    }
    for (int i = 0; i < 1500000; ++i) {
        a.card->tick(1);
        if (++owed >= quiet) {
            b.card->tick(owed);
            owed = 0;
            quiet = b.card->quietClocks();
        }
        different += a.card->irq() != b.card->irq();
        if (i % 7001 == 0) {
            b.card->tick(owed);
            owed = 0;
            for (Card *c : {&a, &b}) {
                c->out(0x7, 0xFF);
                if (c->hasFrame())
                    c->frame();
                c->out(0x4, c->first);
                c->out(0x5, i & 0xFF);
                c->out(0x6, 2);
                c->out(0x0, 0x26);
            }
            quiet = b.card->quietClocks();
        }
        interrupts += a.card->irq();
    }
    CHECK(different == 0);
    CHECK(interrupts > 1000);
    CHECK(a.link->sent == b.link->sent && a.link->sent.size() > 100 && a.link->coming.empty() && b.link->coming.empty());
}

// ---------------------------------------------------------------------------
// The network, as a machine sees it
// ---------------------------------------------------------------------------

constexpr uint32_t kMe = 0x0A00020F, kRouter = 0x0A000202, kNames = 0x0A000203, kEverybody = 0xFFFFFFFF;

uint32_t get(const Bytes &b, size_t at, int size)
{
    uint32_t v = 0;
    for (int i = 0; i < size; ++i)
        v = v << 8 | b.at(at + size_t(i));
    return v;
}
void add(Bytes &b, uint32_t v, int size)
{
    b.resize(b.size() + size_t(size));
    for (size_t at = b.size(); size--; v >>= 8)
        b[--at] = uint8_t(v);
}
void put16(Bytes &b, size_t at, uint32_t v)
{
    b.at(at) = uint8_t(v >> 8);
    b.at(at + 1) = uint8_t(v);
}
uint32_t sum(const Bytes &b)  // 0xFFFF if a checksum in it is right
{
    uint32_t s = 0;
    for (size_t i = 0; i < b.size(); i += 2)
        s += uint32_t(b[i] << 8 | (i + 1 < b.size() ? b[i + 1] : 0));
    while (s >> 16)
        s = (s & 0xFFFF) + (s >> 16);
    return s;
}
Bytes withPseudoHeader(uint32_t from, uint32_t to, int protocol, const Bytes &payload)
{
    Bytes b;
    add(b, from, 4);
    add(b, to, 4);
    add(b, uint32_t(protocol), 2);
    add(b, uint32_t(payload.size()), 2);
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}

struct Packet {
    uint32_t from = 0, to = 0;
    int protocol = 0;
    Bytes payload;
};

struct Guest {
    fb::SlirpNetwork net;

    void sendFrame(const Bytes &to, int type, const Bytes &payload)
    {
        Bytes f = to;
        add(f, 0x0200, 2);
        add(f, 1, 4);
        add(f, uint32_t(type), 2);
        f.insert(f.end(), payload.begin(), payload.end());
        f.resize(std::max<size_t>(f.size(), 60));
        net.send(f);
    }
    void sendIp(uint32_t to, int protocol, const Bytes &payload, uint32_t from = kMe)
    {
        Bytes p;
        add(p, 0x4500, 2);
        add(p, uint32_t(20 + payload.size()), 2);
        add(p, 0, 4);
        add(p, uint32_t(64 << 8 | protocol), 2);
        add(p, 0, 2);
        add(p, from, 4);
        add(p, to, 4);
        put16(p, 10, ~sum(p));
        p.insert(p.end(), payload.begin(), payload.end());
        sendFrame({0x52, 0x55, 0x0A, 0x00, 0x02, 0x02}, 0x0800, p);
    }
    void sendUdp(uint32_t to, int fromPort, int toPort, const Bytes &data, uint32_t from = kMe)
    {
        Bytes p;
        add(p, uint32_t(fromPort), 2);
        add(p, uint32_t(toPort), 2);
        add(p, uint32_t(8 + data.size()), 2);
        add(p, 0, 2);
        p.insert(p.end(), data.begin(), data.end());
        put16(p, 6, ~sum(withPseudoHeader(from, to, 17, p)));
        sendIp(to, 17, p, from);
    }
    // The next frame, except for questions about our own address, which it answers.
    bool nextFrame(Bytes &f)
    {
        while (net.receive(f)) {
            CHECK(f.size() >= 14 && f.size() <= 1514);
            if (get(f, 12, 2) != 0x0806 || get(f, 20, 2) != 1)
                return true;
            CHECK(get(f, 38, 4) == kMe);
            sendArp(2, get(f, 28, 4));
        }
        return false;
    }
    void sendArp(int operation, uint32_t to)
    {
        Bytes arp{0, 1, 8, 0, 6, 4, 0, uint8_t(operation), 2, 0, 0, 0, 0, 1};
        add(arp, kMe, 4);
        add(arp, 0, 6);
        add(arp, to, 4);
        sendFrame(Bytes(6, 0xFF), 0x0806, arp);
    }
    // The next IP packet, with its checksums checked.
    bool next(Packet &p)
    {
        Bytes f;
        if (!nextFrame(f))
            return false;
        CHECK(get(f, 12, 2) == 0x0800);
        const size_t size = get(f, 16, 2);
        CHECK(sum(Bytes(f.begin() + 14, f.begin() + 34)) == 0xFFFF && size + 14 <= f.size());
        p = {get(f, 26, 4), get(f, 30, 4), f[23], Bytes(f.begin() + 34, f.begin() + 14 + std::ptrdiff_t(size))};
        CHECK(sum(p.protocol == 1 ? p.payload : withPseudoHeader(p.from, p.to, p.protocol, p.payload)) == 0xFFFF);
        return true;
    }
    // Lets a millisecond of the machine's time pass again and again.
    bool until(const std::function<bool()> &done, double seconds = 20)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!done()) {
            if (std::chrono::steady_clock::now() > end)
                return false;
            net.poll(4773);
            std::this_thread::yield();
        }
        return true;
    }
};

Bytes dhcp(int type, uint32_t wanted = 0)
{
    Bytes b{1, 1, 6, 0, 0x12, 0x34, 0x56, 0x78};
    b.resize(28);
    add(b, 0x0200, 2);
    add(b, 1, 4);
    b.resize(236);
    add(b, 0x63825363, 4);
    add(b, uint32_t(53 << 16 | 1 << 8 | type), 3);
    if (wanted) {
        add(b, 50 << 8 | 4, 2);
        add(b, wanted, 4);
    }
    b.push_back(255);
    b.resize(300);
    return b;
}

// The value of an option in an answer, or 0.
uint32_t option(const Bytes &b, int code)
{
    for (size_t at = 240; at + 1 < b.size() && b[at] != 255; at += b[at + 1] + size_t(2))
        if (b[at] == code)
            return get(b, at + 2, b[at + 1]);
    return 0;
}

void testPackets()
{
    Guest g;
    CHECK(g.net.ok());
    Bytes f;
    Packet p;
    // Who has 10.0.2.2? Nobody has 10.0.2.15 or 10.0.2.77.
    for (uint32_t address : {kRouter, kNames, kMe, kRouter + 75}) {
        g.sendArp(1, address);
        const bool known = address == kRouter || address == kNames;
        CHECK(g.nextFrame(f) == known);
        if (known)
            CHECK(get(f, 0, 4) == 0x02000000 && f[5] == 1 && get(f, 20, 2) == 2 && get(f, 28, 4) == address
                  && get(f, 22, 4) == get(f, 6, 4) && get(f, 38, 4) == kMe);
    }

    for (int type : {1, 3}) {  // an offer, and the address itself
        g.sendUdp(kEverybody, 68, 67, dhcp(type, type == 3 ? kMe : 0), 0);
        CHECK(g.until([&] { return g.next(p); }));
        CHECK(p.from == kRouter && get(p.payload, 0, 4) == (67u << 16 | 68));
        const Bytes a(p.payload.begin() + 8, p.payload.end());
        CHECK(a[0] == 2 && get(a, 4, 4) == 0x12345678 && get(a, 16, 4) == kMe && option(a, 53) == (type == 1 ? 2 : 5));
        CHECK(option(a, 1) == 0xFFFFFF00 && option(a, 3) == kRouter && option(a, 6) == kNames);
    }

    Bytes ping{8, 0, 0, 0, 0, 1, 0, 2, 'h', 'e', 'l', 'l', 'o'};
    put16(ping, 2, ~sum(ping));
    g.sendIp(kRouter, 1, ping);
    CHECK(g.until([&] { return g.next(p); }));
    CHECK(p.protocol == 1 && p.from == kRouter && p.to == kMe && p.payload[0] == 0
          && Bytes(p.payload.begin() + 4, p.payload.end()) == Bytes(ping.begin() + 4, ping.end()));

    // UDP to the host and back.
    HostSocket host(SOCK_DGRAM);
    const Bytes question = pattern(1400);
    g.sendUdp(kRouter, 1234, host.port(), question);
    Bytes got(2000);
    int n = -1, port = 0;
    CHECK(g.until([&] { return (n = host.receiveFrom(got.data(), got.size(), port)) >= 0; }));
    got.resize(size_t(std::max(n, 0)));
    CHECK(got == question);
    const Bytes answer = pattern(777, 3);
    host.sendTo(answer.data(), answer.size(), port);
    CHECK(g.until([&] { return g.next(p); }));
    CHECK(p.from == kRouter && p.to == kMe && get(p.payload, 0, 4) == (uint32_t(host.port()) << 16 | 1234)
          && Bytes(p.payload.begin() + 8, p.payload.end()) == answer);

    // Nobody takes the frames: they are not kept without end.
    for (int i = 0; i < 5000; ++i)
        g.sendArp(1, kRouter);
    int kept = 0;
    while (g.net.receive(f))
        ++kept;
    CHECK(kept > 50 && kept < 1000);
}

// ---------------------------------------------------------------------------
// TCP
// ---------------------------------------------------------------------------

enum : uint8_t { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };

// One connection from the machine.
struct Client {
    Guest &g;
    const int toPort, port;
    const uint32_t peer = kRouter;
    uint32_t sent, acknowledged = 0, expected = 0, peerWindow = 0;
    uint32_t window = 8192;
    int segment = 1460;
    bool open = false, reset = false, ended = false, reads = true;
    int loseEvery = 0, count = 0, lost = 0, largest = 0;
    Bytes got;

    Client(Guest &guest, int to, int from, uint32_t first = 0xFFFFFF00) : g(guest), toPort(to), port(from), sent(first) {}

    void transmit(int flags, uint32_t sequence, const Bytes &data = {}, const Bytes &options = {})
    {
        Bytes p;
        add(p, uint32_t(port), 2);
        add(p, uint32_t(toPort), 2);
        add(p, sequence, 4);
        add(p, flags & ACK ? expected : 0, 4);
        add(p, uint32_t((20 + options.size()) / 4 << 12) | uint32_t(flags), 2);
        add(p, window, 2);
        add(p, 0, 4);
        p.insert(p.end(), options.begin(), options.end());
        p.insert(p.end(), data.begin(), data.end());
        put16(p, 16, ~sum(withPseudoHeader(kMe, peer, 6, p)));
        g.sendIp(peer, 6, p);
    }
    void start()
    {
        acknowledged = sent;
        transmit(SYN, sent++, {}, {2, 4, uint8_t(segment >> 8), uint8_t(segment)});
    }
    void acknowledge() { transmit(ACK, sent); }
    void send(const Bytes &data, int flags = ACK | PSH)
    {
        transmit(flags, sent, data);
        sent += uint32_t(data.size()) + (flags & FIN);
    }
    void take()
    {
        Packet p;
        while (g.next(p)) {
            CHECK(p.protocol == 6 && p.from == peer && int(get(p.payload, 0, 2)) == toPort
                  && int(get(p.payload, 2, 2)) == port);
            const int flags = p.payload[13];
            const size_t header = p.payload[12] >> 4 << 2;
            const uint32_t sequence = get(p.payload, 4, 4);
            const Bytes data(p.payload.begin() + std::ptrdiff_t(header), p.payload.end());
            if (flags & RST) {
                reset = true;
                continue;
            }
            if (loseEvery && !data.empty() && ++count % loseEvery == 0) {
                ++lost;
                continue;
            }
            CHECK(flags & ACK);
            if (int32_t(get(p.payload, 8, 4) - acknowledged) >= 0) {
                acknowledged = get(p.payload, 8, 4);
                peerWindow = get(p.payload, 14, 2);
            }
            CHECK(int32_t(sent - acknowledged) >= 0);
            if (flags & SYN) {
                CHECK(acknowledged == sent && header >= 24);
                expected = sequence + 1;
                open = true;
                acknowledge();
                continue;
            }
            largest = std::max(largest, int(data.size()));
            if (sequence == expected && data.size() <= window) {
                got.insert(got.end(), data.begin(), data.end());
                expected += uint32_t(data.size());
                if (!reads)
                    window -= uint32_t(data.size());
                if (flags & FIN) {
                    ++expected;
                    ended = true;
                }
            }
            if (!data.empty() || (flags & FIN))
                acknowledge();
        }
    }
    bool until(const std::function<bool()> &done, double seconds = 20)
    {
        return g.until([&] { take(); return done(); }, seconds);
    }
};

struct Server {
    HostSocket listener{SOCK_STREAM}, socket;
    Bytes got;
    bool ended = false, failed = false;

    void work(const Bytes &data = {}, size_t *sent = nullptr)
    {
        if (!socket.isOpen())
            socket = listener.accept();
        if (!socket.isOpen())
            return;
        Bytes b(5000);
        const int n = ended ? -1 : socket.receive(b.data(), b.size());
        if (n > 0)
            got.insert(got.end(), b.begin(), b.begin() + n);
        ended |= n == 0;
        failed |= n == HostSocket::kError;
        if (sent && *sent < data.size())
            *sent += size_t(std::max(0, socket.send(&data[*sent], data.size() - *sent)));
    }
};

// A lot of data in both directions at once.
void transfer(int segment, uint32_t window, int loseEvery, size_t size)
{
    Guest g;
    Server s;
    Client c(g, s.listener.port(), 1025);
    c.segment = segment;
    c.window = window;
    c.loseEvery = loseEvery;
    c.start();
    CHECK(c.until([&] { return c.open; }));
    const Bytes up = pattern(size, 11), down = pattern(size, 12);
    const uint32_t first = c.sent;
    size_t sent = 0;
    const bool done = c.until([&] {
        s.work(down, &sent);
        while (c.sent - first < up.size()) {
            const size_t at = c.sent - first, room = c.peerWindow - (c.sent - c.acknowledged);
            const size_t n = std::min({size_t(segment), up.size() - at, room});
            if (!n || room > 0xFFFF)
                break;
            c.send(Bytes(up.begin() + std::ptrdiff_t(at), up.begin() + std::ptrdiff_t(at + n)));
        }
        return s.got.size() >= up.size() && c.got.size() >= down.size();
    });
    CHECK(done && s.got == up && c.got == down && !c.reset && !s.failed);
    // libslirp forgets the segment size the guest asked for when the host takes a moment to connect, so only the limit of
    // Ethernet is certain.
    CHECK(c.largest <= 1460);
    CHECK((loseEvery == 0) == (c.lost == 0));
    c.loseEvery = 0;
    c.send({}, ACK | FIN);
    CHECK(c.until([&] { s.work(); return s.ended; }));
    s.socket.close();
    CHECK(c.until([&] { return c.ended; }));
    CHECK(c.acknowledged == c.sent);
}

void testTcp()
{
    transfer(1460, 8192, 0, 300000);
    transfer(1460, 16000, 13, 300000);
    transfer(512, 2048, 7, 60000);
    transfer(1460, 1000, 0, 30000);  // a window smaller than a segment

    // The window closes when the machine does not read, and opens again.
    Guest g;
    Server s;
    Client c(g, s.listener.port(), 1030);
    c.window = 1460;
    c.reads = false;
    c.start();
    CHECK(c.until([&] { return c.open; }));
    const Bytes data = pattern(10000);
    size_t sent = 0;
    CHECK(c.until([&] { s.work(data, &sent); return sent == data.size() && c.window == 0; }));
    for (int i = 0; i < 100000; ++i) {  // 100 seconds
        g.net.poll(4773);
        c.take();
    }
    CHECK(c.got.size() == 1460 && !c.reset);
    c.reads = true;
    c.window = 4000;
    c.acknowledge();
    int polls = 0;
    CHECK(c.until([&] { ++polls; return c.got.size() == data.size(); }));
    CHECK(c.got == data && polls < 900);  // without waiting for a timer
}

void testClosing()
{
    {  // The host has finished first.
        Guest g;
        Server s;
        Client c(g, s.listener.port(), 1040);
        c.start();
        const Bytes data = pattern(5000);
        size_t sent = 0;
        CHECK(c.until([&] { s.work(data, &sent); return sent == data.size(); }));
        s.socket.finishSending();
        CHECK(c.until([&] { return c.ended; }) && c.got == data);
        c.send({1, 2, 3});  // the other direction still works
        c.send({}, ACK | FIN);
        CHECK(c.until([&] { s.work(); return s.ended && c.acknowledged == c.sent; }));
        CHECK(s.got == Bytes({1, 2, 3}) && !c.reset);
        c.acknowledge();
        g.net.poll(4773);
        c.send({4});  // it is gone now
        CHECK(c.until([&] { return c.reset; }));
    }
    {  // Errors go through in both directions.
        Guest g;
        Server s;
        Client c(g, s.listener.port(), 1041);
        c.start();
        CHECK(c.until([&] { s.work(); return c.open && s.socket.isOpen(); }));
        s.socket.abort();
        CHECK(c.until([&] { return c.reset; }));
        Client d(g, s.listener.port(), 1042);
        d.start();
        CHECK(d.until([&] { s.work(); return d.open && s.socket.isOpen(); }));
        d.transmit(RST, d.sent);
        CHECK(d.until([&] { s.work(); return s.ended || s.failed; }));
    }
    {  // The machine is switched off and on again.
        Guest g;
        Server s;
        Client c(g, s.listener.port(), 1047);
        c.start();
        CHECK(c.until([&] { s.work(); return c.open && s.socket.isOpen(); }));
        g.net.reset();
        CHECK(c.until([&] { s.work(); return s.ended || s.failed; }));
        Server t;
        Client d(g, t.listener.port(), 1047);
        d.start();
        CHECK(d.until([&] { return d.open; }));
    }
    {  // A port that nobody listens on. Windows takes two seconds to say so.
        Guest g;
        int port;
        {
            Server s;
            port = s.listener.port();
        }
        Client c(g, port, 1045);
        c.start();
        CHECK(c.until([&] { return c.reset; }));
        CHECK(!c.open);
        Client d(g, port, 1046);
        d.transmit(ACK, d.sent, {1});
        CHECK(d.until([&] { return d.reset; }));
    }
}

} // namespace

int main(int argc, char **argv)
{
    const std::string name = argc > 1 ? argv[1] : "";
    if (name == "card") {
        testCard(false);
        testCard(true);
    } else if (name == "link") {
        testTraffic(false);
        testTraffic(true);
        testQuiet();
    } else if (name == "packets") {
        testPackets();
    } else if (name == "tcp") {
        testTcp();
    } else if (name == "closing") {
        testClosing();
    } else {
        std::puts("which test?");
        return 2;
    }
    std::printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}

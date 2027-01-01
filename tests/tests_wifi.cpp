// The Wi-Fi chip that --wifi puts in: an SDIO card, the kernel's upload to it, and an access point with a network
// behind.
#include <memory>
#include <string>
#include <vector>

#include "hw/board/wifi_chip.h"
#include "hw/soc/sdif.h"
#include "test_util.h"

namespace vitaemu {

namespace {

constexpr Picoseconds kMs = 1'000'000'000;

struct Wire final : NetLink {
    bool in = false;
    std::vector<Bytes> sent;
    void attached(Scheduler& /*scheduler*/, Turn /*turn*/) override { in = true; }
    void detached() override { in = false; }
    void send(ByteSpan frame) override { sent.emplace_back(frame.begin(), frame.end()); }
};

struct Rig {
    Diagnostics diag;
    Scheduler scheduler;
    Wire wire;
    WifiChip::Mac mac{2, 1, 2, 3, 4, 5};
    std::unique_ptr<WifiChip> chip;
    bool asks = false;

    explicit Rig(bool with_network = true, const std::string& password = {}) {
        chip = std::make_unique<WifiChip>(diag, scheduler, mac, with_network ? &wire : nullptr,
                                          NetLink::Turn{[this] { return scheduler.now(); }, [] {}}, password);
        chip->on_interrupt = [this](bool level) { asks = level; };
        chip->set_power(true);
    }
    bool cmd(unsigned index, std::uint32_t argument) const {
        SdifCard::Reply reply;
        return chip->command(index, argument, reply);
    }
    unsigned r(unsigned function, unsigned at) const {
        SdifCard::Reply reply;
        CHECK(chip->command(52, function << 28 | at << 9, reply) && reply.kind == SdifCard::Kind::R1);
        return reply.word & 0xFF;
    }
    void w(unsigned function, unsigned at, unsigned value) const {
        SdifCard::Reply reply;
        CHECK(chip->command(52, 1u << 31 | function << 28 | at << 9 | value, reply));
    }
    // In blocks of 256, as the driver does
    void put(unsigned function, unsigned at, Bytes data) const {
        data.resize((data.size() + 255) / 256 * 256);
        SdifCard::Reply reply;
        const auto blocks = static_cast<std::uint32_t>(data.size() / 256);
        CHECK(chip->command(53, 1u << 31 | function << 28 | 1u << 27 | at << 9 | blocks, reply));
        CHECK(reply.wants == data.size());
        chip->take(data);
    }
    Bytes get(unsigned function, unsigned at, unsigned size, bool blocks = false) const {
        SdifCard::Reply reply;
        CHECK(chip->command(53, function << 28 | (blocks ? 1u << 27 : 0) | at << 9 | (blocks ? size / 256 : size),
                            reply));
        return reply.data;
    }
    void wake() const {
        CHECK(cmd(5, 0) && cmd(3, 0) && cmd(7, 0x10000));
        w(0, 0x111, 1);  // blocks of 256
        w(0, 0x211, 1);
        w(0, 0x02, 6);
    }
    void load() const {
        Bytes head(16);
        head[0] = 1;
        head[9] = 4;  // 1024 bytes
        put(1, 0x10000, head);
        CHECK(r(1, 0x40) == 0 && r(1, 0x41) == 4 && r(1, 0x30) == 9);
        put(1, 0x10000, Bytes(1024, 0x55));
        CHECK(r(1, 0x40) == 16 && r(1, 0x41) == 0 && r(1, 0x60) == 0);
        head[0] = 4;
        head[9] = 0;
        put(1, 0x10000, head);
        CHECK(r(1, 0x60) == 0xDC && r(1, 0x61) == 0xFE && r(2, 0x60) == 0xDC);
        w(0, 0x04, 7);
        w(1, 0x02, 0xFF);
    }
    // The answer's message, without the four bytes before it
    Bytes order(unsigned id, const Bytes& body, unsigned result = 0) {
        const std::size_t size = 8 + body.size();
        Bytes out{0,
                  0,
                  1,
                  0,
                  static_cast<std::uint8_t>(id),
                  0,
                  static_cast<std::uint8_t>(size),
                  static_cast<std::uint8_t>(size >> 8),
                  7,
                  0,
                  0,
                  0};
        out.insert(out.end(), body.begin(), body.end());
        out[0] = static_cast<std::uint8_t>(out.size());
        out[1] = static_cast<std::uint8_t>(out.size() >> 8);
        put(1, 0x10000, out);
        CHECK(asks && (get(1, 0, 40)[3] & 2) && !asks);  // it has taken it, and reading that ends the interrupt
        scheduler.advance(kMs);
        CHECK(asks);
        const Bytes regs = get(1, 0, 40);
        CHECK(regs[3] == 1 && regs[4] == 1 && regs[5] == 0);
        const Bytes in = get(1, 0x10000, 256, true);
        const std::size_t whole = in[0] | in[1] << 8;
        CHECK(whole == static_cast<std::size_t>(regs[8] | regs[9] << 8) && in[2] == 1);
        CHECK(in[4] == id && in[5] == 0x80 && in[8] == 7 && in[10] == result);
        CHECK(static_cast<std::size_t>(in[6] | in[7] << 8) == whole - 4);
        return {in.begin() + 12, in.begin() + static_cast<std::ptrdiff_t>(whole)};
    }
    // What the Bluetooth half has to say next
    Bytes said() {
        scheduler.advance(kMs);
        CHECK(r(2, 3) & 1);
        Bytes all = get(2, 0x10000, r(2, 0x62) << r(2, 0x63));
        const std::size_t size = all[0] | all[1] << 8;
        CHECK(size > all.size() - 16 && size <= all.size());
        all.resize(size);
        return all;
    }
    Bytes join() {
        const Bytes found = order(0x06, Bytes(110));
        Bytes body(found.begin() + 5, found.begin() + 11);
        body.resize(72);
        return order(0x12, body);
    }
};

Bytes frame(std::uint8_t mark, std::size_t size = 60) {
    Bytes out(size, mark);
    return out;
}

// As the driver sends one: its size, no kind, 16 bytes, the frame
Bytes packed(const Bytes& frame) {
    Bytes out(20);
    out[0] = static_cast<std::uint8_t>(20 + frame.size());
    out[1] = static_cast<std::uint8_t>((20 + frame.size()) >> 8);
    out[6] = static_cast<std::uint8_t>(frame.size());
    out[7] = static_cast<std::uint8_t>(frame.size() >> 8);
    out[8] = 16;
    out.insert(out.end(), frame.begin(), frame.end());
    return out;
}

TEST(wifi_is_silent_until_woken) {
    Rig t;
    // An answer would mean to the kernel that it need not read what the card is
    CHECK(!t.cmd(3, 0) && !t.cmd(8, 0xAA) && !t.cmd(55, 0));
    CHECK(t.cmd(5, 0) && t.cmd(3, 0) && !t.cmd(7, 0) && t.cmd(7, 0x10000));
    t.w(0, 0x06, 8);
    CHECK(!t.cmd(3, 0));
}

TEST(wifi_says_what_it_is) {
    Rig t;
    t.wake();
    for (const unsigned f : {0u, 1u, 2u}) {
        const unsigned at = t.r(0, f * 0x100 + 9) | t.r(0, f * 0x100 + 10) << 8 | t.r(0, f * 0x100 + 11) << 16;
        CHECK(t.r(0, at) == 0x20 && t.r(0, at + 1) == 4);
        CHECK(t.r(0, at + 2) == 0xDF && t.r(0, at + 3) == 0x02 && t.r(0, at + 5) == 0x91);
        if (f)
            CHECK(t.r(0, at + 4) == 0x18 + f);
    }
    CHECK(t.r(0, 3) == 6 && t.r(1, 0x78) == 0 && t.r(1, 0x7A) == 1);
}

TEST(wifi_takes_its_program_and_answers) {
    Rig t;
    t.wake();
    t.load();
    const Bytes address = t.order(0x4D, Bytes(8));
    CHECK(address == Bytes({0, 0, 2, 1, 2, 3, 4, 5}));
    const Bytes is = t.order(0x03, Bytes(47));
    CHECK(is.size() == 47 && is[8] == 2 && is[13] == 5 && is[43] == 15);
    // The kernel refuses it in any other size: 30, though the question has 32
    CHECK(t.order(0xA4, Bytes(32)).size() == 30);
    CHECK(t.order(0xDF, {1, 0, 0, 0, 0, 0}) == Bytes({1, 0, 0, 0, 0, 0}));
}

TEST(wifi_finds_and_joins_its_access_point) {
    Rig t;
    t.wake();
    t.load();
    const Bytes found = t.order(0x06, Bytes(110));
    CHECK(found[2] == 1);
    const std::string text(found.begin(), found.end());
    CHECK(text.find("VitaEMU") != std::string::npos);
    CHECK(!t.wire.in);
    Bytes other(72, 9);
    CHECK(t.order(0x12, other)[2] != 0 && !t.wire.in);
    CHECK(t.join()[2] == 0 && t.wire.in);
    CHECK(!t.order(0x24, Bytes(8)).empty() && !t.wire.in);
    // It leaves as well when it is begun anew, and when the console goes
    t.join();
    t.w(0, 0x06, 8);
    CHECK(!t.wire.in);
    t.wake();
    t.load();
    t.join();
    CHECK(t.wire.in);
    t.chip.reset();
    CHECK(!t.wire.in && !t.wire.on_frame);
    Rig alone(false);
    alone.wake();
    alone.load();
    CHECK(alone.order(0x06, Bytes(110)) == Bytes({0, 0, 0}));
}

TEST(wifi_carries_frames) {
    Rig t;
    t.wake();
    t.load();
    t.put(1, 0x10001, packed(frame(1)));
    CHECK(t.wire.sent.empty());  // there is nobody to send it to yet
    t.join();
    t.put(1, 0x10001, packed(frame(2)));
    CHECK(t.wire.sent.size() == 1 && t.wire.sent[0] == frame(2));
    // Two at once, each from a block's beginning; without the address's bit the second is not meant
    Bytes two = packed(frame(3, 300));
    two.resize(512);
    const Bytes last = packed(frame(4));
    two.insert(two.end(), last.begin(), last.end());
    t.put(1, 0x10002, two);
    CHECK(t.wire.sent.size() == 2);
    t.put(1, 0x11032, two);
    CHECK(t.wire.sent.size() == 4 && t.wire.sent[2] == frame(3, 300) && t.wire.sent[3] == frame(4));
    // One too short for what it says is thrown away
    Bytes wrong = packed(frame(5));
    wrong[7] = 9;
    t.put(1, 0x10003, wrong);
    CHECK(t.wire.sent.size() == 4);
    // And in: one after the other, through the ports 1 to 15 in turn
    t.get(1, 0, 40);
    for (unsigned n = 0; n < 17; n++)
        t.wire.on_frame(frame(static_cast<std::uint8_t>(n)));
    for (unsigned n = 0; n < 17; n++) {
        t.scheduler.advance(kMs);
        const unsigned port = n % 15 + 1;
        const Bytes regs = t.get(1, 0, 40);
        CHECK(regs[3] == 1 && (regs[4] | regs[5] << 8) == 1 << port);
        const Bytes in = t.get(1, 0x10000 + port, 256, true);
        CHECK(in[0] == regs[8 + 2 * port] && in[2] == 0 && in[6] == 60 && in[8] == 24 && in[10] == 2);
        CHECK(Bytes(in.begin() + 28, in.begin() + 88) == frame(static_cast<std::uint8_t>(n)));
    }
    t.scheduler.advance(kMs);
    CHECK(t.get(1, 0, 40)[3] == 0);
}

// The kernel sends its next command only after the standard answer, goes on to it with the maker's, and learns how long
// either is from a register that the Wi-Fi half does not have.
TEST(wifi_bluetooth_answers) {
    Rig t;
    t.wake();
    t.load();
    t.w(2, 0x02, 3);
    t.put(2, 0x10000, {8, 0, 0, 0xFE, 0x5B, 0xFC, 1, 0xF1});
    CHECK(t.said() == Bytes({10, 0, 0, 4, 0x0E, 4, 1, 0x5B, 0xFC, 0}));
    CHECK(t.said() == Bytes({9, 0, 0, 0xFE, 0xFF, 3, 0x5B, 0xF1, 0}));
    t.put(2, 0x10000, {7, 0, 0, 1, 0x09, 0x10, 0});
    CHECK(t.said() == Bytes({16, 0, 0, 4, 0x0E, 10, 1, 0x09, 0x10, 0, 5, 4, 3, 2, 1, 2}));
    t.put(2, 0x10000, {10, 0, 0, 0xFE, 0x23, 0xFC, 3, 2, 0, 0});  // airplane mode waits for this
    CHECK(t.said().size() == 10 && t.said() == Bytes({9, 0, 0, 0xFE, 0xFF, 3, 0x23, 2, 0}));
}

TEST(wifi_bluetooth_finds_nobody) {
    Rig t;
    t.wake();
    t.load();
    t.w(2, 0x02, 3);
    const Bytes look{12, 0, 0, 1, 0x01, 0x04, 5, 0x33, 0x8B, 0x9E, 2, 0};  // for 2.56 s
    t.put(2, 0x10000, look);
    CHECK(t.said() == Bytes({10, 0, 0, 4, 0x0F, 4, 0, 1, 0x01, 0x04}));
    t.scheduler.advance(2500 * kMs);
    CHECK(!(t.r(2, 3) & 1));
    t.scheduler.advance(100 * kMs);
    CHECK(t.said() == Bytes({7, 0, 0, 4, 0x01, 1, 0}));
    t.put(2, 0x10000, look);
    CHECK(t.said().size() == 10);
    t.put(2, 0x10000, {7, 0, 0, 1, 0x02, 0x04, 0});  // enough
    CHECK(t.said().size() == 10);
    t.scheduler.advance(3000 * kMs);
    CHECK(!(t.r(2, 3) & 1));
}

// The kernel makes the key of the password, and the chip agrees on the rest with the access point by itself
TEST(wifi_password) {
    // PBKDF2-HMAC-SHA1("emulador", "VitaEMU", 4096, 32), by Python's hashlib
    const Bytes key = hex("41899d4d3f75c3af8dc369529060c7c7f772b7bc1dd34f5d64bcfe4eec95b9ad");
    for (const bool right : {true, false}) {
        Rig t(true, "emulador");
        t.wake();
        t.load();
        const Bytes found = t.order(0x06, Bytes(110));
        CHECK(found[22] == 0x31);  // it wants a password
        const Bytes rsn{0x30, 20, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 2, 0, 0};
        CHECK(!std::ranges::search(found, rsn).empty());
        CHECK(t.join()[2] == 1 && !t.wire.in);  // without a cipher it does not let anybody in
        Bytes give{1, 0, 0, 0, 0, 0, 7, 0, 'V', 'i', 't', 'a', 'E', 'M', 'U', 0x44, 0x01, 32, 0};
        give.insert(give.end(), key.begin(), key.end());
        give.back() ^= right ? 0 : 1;
        CHECK(t.order(0xC4, give) == give);
        Bytes wish(found.begin() + 5, found.begin() + 11);
        wish.resize(13);
        wish.insert(wish.end(), {0, 0, 7, 0, 'V', 'i', 't', 'a', 'E', 'M', 'U', 0x30, 0, 20, 0});
        wish.insert(wish.end(), rsn.begin() + 2, rsn.end());
        CHECK(t.order(0x12, wish)[2] == 0 && t.wire.in == right);
        t.scheduler.advance(kMs);
        CHECK(t.asks && t.get(1, 0, 40)[3] == 1);
        const Bytes news = t.get(1, 0x10000, 256, true);
        CHECK(news[2] == 3 && news[4] == (right ? 0x2B : 0x08) && (right || news[8] == 15));
    }
}

// Found, linked, paired, described; then its keys. The console's side is as 3.74's SceBt does it.
TEST(wifi_bluetooth_keyboard) {
    Rig t;
    t.chip->bluetooth.add_keyboard();
    t.wake();
    t.load();
    t.w(2, 0x02, 3);
    const Bytes who{0x4B, 0, 0, 0x45, 0x56, 2};  // from the last byte
    const auto ask = [&](unsigned id, const Bytes& body) {
        Bytes out{0,
                  0,
                  0,
                  1,
                  static_cast<std::uint8_t>(id),
                  static_cast<std::uint8_t>(id >> 8),
                  static_cast<std::uint8_t>(body.size())};
        out.insert(out.end(), body.begin(), body.end());
        out[0] = static_cast<std::uint8_t>(out.size());
        t.put(2, 0x10000, out);
        return t.said();
    };
    const auto about = [&](Bytes rest) {
        rest.insert(rest.begin(), who.begin(), who.end());
        return rest;
    };
    const auto has = [](const Bytes& all, const Bytes& part) { return !std::ranges::search(all, part).empty(); };
    CHECK(ask(0x0401, {0x33, 0x8B, 0x9E, 0x30, 0})[4] == 0x0F);
    t.scheduler.advance(300 * kMs);
    const Bytes found = t.said();
    CHECK(found[4] == 0x02 && has(found, who) && has(found, {0x40, 0x25, 0}));
    CHECK(ask(0x0402, {})[4] == 0x0E);
    CHECK(ask(0x0419, about({1, 0, 0, 0}))[4] == 0x0F);
    const Bytes name = t.said();  // more than one byte says how long
    CHECK(name.size() == 261 && name[4] == 0x07 && has(name, {'V', 'i', 't', 'a', 'E', 'M', 'U', ' ', 'K'}));
    CHECK(ask(0x0405, {1, 2, 3, 4, 5, 6, 0x18, 0x33, 1, 0, 0, 0, 0})[4] == 0x0F);
    CHECK(t.said()[6] == 0x04);  // nobody of that name
    CHECK(ask(0x0405, about({0x18, 0x33, 1, 0, 0, 0, 0}))[4] == 0x0F);
    CHECK(t.said() == Bytes({17, 0, 0, 4, 3, 11, 0, 1, 0, 0x4B, 0, 0, 0x45, 0x56, 2, 1, 0}));
    CHECK(ask(0xFC2B, {1, 0, 0}) == Bytes({12, 0, 0, 4, 0x0E, 6, 1, 0x2B, 0xFC, 0, 1, 0}));
    CHECK(ask(0x0411, {1, 0})[4] == 0x0F);
    CHECK(t.said()[4] == 0x17);
    CHECK(ask(0x040C, who)[4] == 0x0E);
    CHECK(t.said()[4] == 0x16);
    CHECK(ask(0x040D, about(Bytes(17)))[4] == 0x0E);
    CHECK(t.said()[4] == 0x18 && t.said() == Bytes({9, 0, 0, 4, 6, 3, 0, 1, 0}));
    // Data: a channel's packet, and what comes back after the word that there is room for another
    const auto say = [&](unsigned channel, const Bytes& body) {
        const auto size = static_cast<std::uint8_t>(body.size());
        Bytes out{
            static_cast<std::uint8_t>(12 + size), 0, 0, 2, 1, 0x20, static_cast<std::uint8_t>(4 + size), 0, size, 0,
            static_cast<std::uint8_t>(channel),   0};
        out.insert(out.end(), body.begin(), body.end());
        t.put(2, 0x10000, out);
        CHECK(t.said() == Bytes({11, 0, 0, 4, 0x13, 5, 1, 1, 0, 1, 0}));
    };
    const auto heard = [&] {
        const Bytes all = t.said();
        CHECK(all[3] == 2 && all[4] == 1);
        return Bytes(all.begin() + 10, all.end());  // from the channel on
    };
    const auto open = [&](std::uint8_t service, std::uint8_t mine) {
        say(1, {2, 1, 4, 0, service, 0, mine, 0});
        const Bytes yes = heard();
        CHECK(yes[2] == 3 && yes[8] == mine && yes[10] == 0);
        const std::uint8_t theirs = yes[6];
        CHECK(heard()[2] == 4);
        say(1, {5, 1, 6, 0, theirs, 0, 0, 0, 0, 0});
        say(1, {4, 2, 4, 0, theirs, 0, 0, 0});
        CHECK(heard()[2] == 5);
        return theirs;
    };
    const unsigned sdp = open(1, 0x50);
    say(sdp, {6, 0, 1, 0, 15, 0x35, 3, 0x19, 0x11, 0x24, 0, 40, 0x35, 5, 0x0A, 0, 0, 0xFF, 0xFF, 0});
    const Bytes part = heard();  // in parts of 40 bytes
    CHECK(part[0] == 0x50 && part[2] == 7 && part[8] == 40 && Bytes(part.end() - 3, part.end()) == Bytes({2, 0, 40}));
    open(0x11, 0x51);
    t.chip->bluetooth.set_keys({2, {4}});
    t.scheduler.advance(kMs);
    CHECK(!(t.r(2, 3) & 1));  // there is no channel for it yet
    open(0x13, 0x52);
    CHECK(heard() == Bytes({0x52, 0, 0xA1, 1, 2, 0, 4, 0, 0, 0, 0, 0}));
    t.chip->bluetooth.set_keys({});
    CHECK(heard() == Bytes({0x52, 0, 0xA1, 1, 0, 0, 0, 0, 0, 0, 0, 0}));
    CHECK(ask(0x0406, {1, 0, 0x13})[4] == 0x0F);
    CHECK(t.said()[4] == 0x05);
    // Later a key calls the console, if that listens
    t.chip->bluetooth.set_keys({0, {5}});
    t.scheduler.advance(kMs);
    CHECK(!(t.r(2, 3) & 1));
    CHECK(ask(0x0C1A, {2})[4] == 0x0E);
    t.chip->bluetooth.set_keys({0, {6}});
    const Bytes calls = t.said();
    CHECK(calls[4] == 0x04 && has(calls, who));
    CHECK(ask(0x0409, about({0}))[4] == 0x0F);
    CHECK(t.said()[4] == 0x12 && t.said()[4] == 0x03);
    const Bytes wish = heard();
    CHECK(wish[0] == 1 && wish[2] == 2 && wish[6] == 0x11 && !t.diag.stopped());
}

// The syscon takes its supply away before the console sleeps and whenever the kernel begins anew. If it answered as
// before, the kernel would not send the program again, and every application that asks for the network would wait.
TEST(wifi_forgets_its_program_without_power) {
    Rig t;
    t.wake();
    t.load();
    t.join();
    CHECK(t.wire.in);
    t.chip->set_power(false);
    CHECK(!t.wire.in && !t.cmd(5, 0) && !t.cmd(3, 0));
    t.chip->set_power(true);
    CHECK(!t.cmd(3, 0) && t.cmd(5, 0) && t.cmd(3, 0) && t.cmd(7, 0x10000));
    CHECK(t.r(1, 0x60) == 0 && t.r(1, 0x61) == 0);
}

// After the order that says that the console sleeps, the chip tells that it does too. The kernel waits for that.
TEST(wifi_sleeps_with_the_console) {
    Rig t;
    t.wake();
    t.load();
    CHECK(t.order(0xE5, {1, 0, 0, 0, 0, 0, 0x10, 0}).size() == 8);
    t.scheduler.advance(kMs);
    CHECK(t.asks && t.get(1, 0, 40)[3] == 1);
    const Bytes in = t.get(1, 0x10000, 256, true);
    CHECK(in[0] == 8 && in[2] == 3 && in[4] == 0x0B && in[5] == 0);
    CHECK(t.order(0xE4, {5, 0, 1, 0}).size() == 4);
}

// What it cannot do it refuses, and what nobody has looked at yet ends the run instead of passing for done.
TEST(wifi_does_not_pretend_to_know) {
    Rig t;
    t.wake();
    t.load();
    for (const unsigned id : {0x2Bu, 0x2Cu, 0x5Eu})
        CHECK(t.order(id, Bytes(20), 2).empty());
    CHECK(!t.diag.stopped());
    t.join();
    CHECK(t.order(0xAA, {}).empty() && !t.wire.in);
    t.put(1, 0x10000, {12, 0, 1, 0, 0x99, 0, 8, 0, 1, 0, 0, 0});
    CHECK(t.diag.stopped() && t.diag.report().kind == "wifi chip");
    CHECK(t.diag.report().detail.find("99") != std::string::npos);
    Rig other;
    other.wake();
    other.load();
    other.put(2, 0x10000, {7, 0, 0, 1, 0x28, 4, 0});  // for sound
    CHECK(other.diag.stopped() && other.diag.report().detail.find("Bluetooth") != std::string::npos);
}

// The card's interrupt is not like the others: it lasts while the card asks, and writing a one does not end it.
TEST(wifi_interrupt_of_the_controller) {
    Bus bus;
    Diagnostics diag;
    Sdif host(bus, diag);
    bool line = false;
    host.on_interrupt = [&](bool level) { line = level; };
    host.card_interrupt(true);
    CHECK(!line && !(host.read(0x30, 2) & 0x100));
    host.write(0x34, 2, 0x100);
    host.card_interrupt(true);
    CHECK((host.read(0x30, 2) & 0x100) && !line);
    host.write(0x38, 2, 0x100);
    CHECK(line);
    host.write(0x30, 2, 0x100);
    CHECK(line);
    host.write(0x34, 2, 0);
    CHECK(!line);
    host.write(0x34, 2, 0x100);
    CHECK(line);
    host.card_interrupt(false);
    CHECK(!line && !(host.read(0x30, 2) & 0x100));
}

}  // namespace

}  // namespace vitaemu

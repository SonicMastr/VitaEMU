// Wi-Fi frame by frame: what the radio chip's MAC makes of frames, and the access point that it meets in the air.
#include <algorithm>
#include <optional>
#include <string_view>
#include <vector>

#include "hw/board/wifi_network.h"
#include "hw/radio/access_point.h"
#include "hw/radio/air_frame.h"
#include "hw/radio/ccmp.h"
#include "hw/radio/frame_cipher.h"
#include "hw/radio/radio_mac.h"
#include "hw/radio/radio_wires.h"
#include "hw/radio/wifi_radio.h"
#include "hw/radio/wpa2.h"
#include "test_util.h"

namespace vitaemu {

namespace {

constexpr Picoseconds kUs = 1'000'000, kMs = 1000 * kUs;
constexpr unsigned kMegahertz = 2437;
constexpr AirAddress kConsole{2, 1, 2, 3, 4, 5}, kEverybody{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
constexpr AirAddress kServer{2, 9, 9, 9, 9, 9};

// What the blocks have around them, without a processor.
struct Around {
    Diagnostics diag;
    Scheduler scheduler;
    std::uint32_t lines = 0;
    RadioWires wires{diag, scheduler, [this] { return scheduler.now(); },
                     [this](unsigned line, bool level) { lines = (lines & ~(1u << line)) | (level ? 1u << line : 0); },
                     [] {}};
};

AirFrame frame(unsigned kind, unsigned flags, const AirAddress& to, const AirAddress& from, const AirAddress& third,
               const Bytes& body) {
    AirFrame out{.megahertz = kMegahertz,
                 .data = {static_cast<std::uint8_t>(kind), static_cast<std::uint8_t>(flags), 0, 0}};
    for (const AirAddress& address : {to, from, third})
        out.data.insert(out.data.end(), address.begin(), address.end());
    out.data.insert(out.data.end(), {0x50, 0});
    out.data.insert(out.data.end(), body.begin(), body.end());
    return out;
}

// ---------------------------------------------------------------- the MAC

constexpr Addr kPackets = 0xC000'0000, kDescriptors = kPackets + 0x8000, kBuffers = kPackets + 0x9000;
constexpr Addr kRequest = kPackets + 0x4000, kFrame = kPackets + 0x4100, kRates = kPackets + 0x4400;
constexpr std::uint32_t kLine = 1u << 10;
constexpr std::uint32_t kData = 1u << 7, kManagement = 1u << 11, kSent = 1u << 15, kHeard = 1u << 25,
                        kOfEverybody = 1u << 26;

// The offsets of a ring's registers
struct Ring {
    Addr filled = 0;
    Addr descriptors = 0;
    Addr free = 0;
};
constexpr Ring kDataRing{0x3F0, 0x3F4, 0x390}, kManagementRing{0x410, 0x414, 0x3A0},
    kEverybodysRing{0x418, 0x41C, 0x3A4};

struct MacRig : Around {
    Bus bus;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x4'0000);
    unsigned tuned = kMegahertz;
    bool arrives = true;
    std::vector<AirFrame> sent;
    std::optional<RadioMac> mac;

    MacRig() {
        bus.map_ram(kPackets, ram, 0, 0x4'0000, "packets");
        mac.emplace(wires, bus,
                    RadioMac::Air{[this] { return tuned; },
                                  [this](const AirFrame& each) {
                                      sent.push_back(each);
                                      return arrives;
                                  }});
        mac->write(0x000, 4, kPackets);
        mac->write(0x528, 4, 0x03020102);
        mac->write(0x52C, 4, 0x0504);
        mac->write(0x514, 4, ~0u);
    }
    std::uint32_t at(Addr address) {
        std::uint32_t value = 0;
        CHECK(bus.read(address, 4, value));
        return value;
    }
    void set(Addr address, std::uint32_t value) { CHECK(bus.write(address, 4, value)); }
    Bytes bytes(Addr address, std::size_t size) const {
        Bytes out(size);
        CHECK(bus.read_block(address, out));
        return out;
    }
    void make(const Ring& ring, unsigned count, std::uint32_t room, std::uint32_t last) {
        for (unsigned n = 0; n < count; n++) {
            set(kDescriptors + 8 * n, 1u << 31 | (n + 1 == count ? last : room) << 4);
            set(kDescriptors + 8 * n + 4, kBuffers + n * room);
        }
        mac->write(ring.descriptors, 4, kDescriptors);
        mac->write(ring.filled, 4, count);
        mac->write(ring.free, 4, 0x1000);
    }
    unsigned filled(const Ring& ring) { return mac->read(ring.filled, 4) >> 16; }
    // A request for a frame with a body of 8 bytes, as the n-th of a ring that waits
    void ask(unsigned ring, const AirAddress& to, std::uint32_t flags = 0) {
        Bytes data(40);
        wr16(data, 0, 8);
        data[2] = 0x40;
        std::ranges::copy(to, data.begin() + 6);
        std::ranges::copy(kConsole, data.begin() + 12);
        data[32] = 0xAB;
        CHECK(bus.write_block(kFrame, data));
        for (Addr n = 0; n < 76; n += 4)
            set(kRequest + n, 0);
        set(kRequest + 4, kFrame);
        set(kRequest + 28, flags);
        set(kRequest + 44, kRates);
        set(kRates, 12 << 3);
        set(kPackets + 0x100 * ring, kRequest);
    }
};

TEST(radio_mac_hears_a_frame) {
    MacRig rig;
    rig.make(kManagementRing, 2, 0x300, 0x300);
    const AirFrame response = frame(0x50, 0, kConsole, WifiNetwork::kAddress, WifiNetwork::kAddress, {1, 2, 3, 4, 5});
    CHECK(rig.mac->hear(response));
    CHECK((rig.lines & kLine) && rig.mac->read(0x510, 4) == (kManagement | kHeard));
    CHECK(!(rig.lines & kLine));  // the program knows
    CHECK(rig.filled(kManagementRing) == 8);
    CHECK(rig.at(kDescriptors) == (1u << 21 | 1u << 20 | 0x300 << 4 | 1));
    const Bytes record = rig.bytes(kBuffers, 105);
    CHECK(rd16(record, 2) == 0xBEEF && rd16(record, 64) == 101);
    CHECK(static_cast<std::int8_t>(-15 - record[11]) == -45 && static_cast<std::int8_t>(-15 - record[7]) == -95);
    CHECK(record[27] == 10 && record[52] == 1u << 3);
    CHECK(std::ranges::equal(ByteSpan(record).subspan(66, 24), ByteSpan(response.data).first(24)));
    CHECK(rd32(record, 90) == 0 && rd32(record, 100) == 0x04030201 && record[104] == 5);

    rig.mac->write(0x510, 4, ~kManagement);  // a 0 clears
    CHECK(rig.mac->read(0x510, 4) == kHeard);
    CHECK(rig.mac->hear(response) && rig.filled(kManagementRing) == 0x1000);  // the next round
    CHECK(rig.lines & kLine);
    rig.mac->write(0x514, 4, 0);
    CHECK(!(rig.lines & kLine) && rig.mac->read(0x510, 4) == (kManagement | kHeard));
    rig.mac->write(0x514, 4, kHeard);
    CHECK(rig.lines & kLine);         // it was not asked for when the program read it
    CHECK(!rig.mac->hear(response));  // there is no room left
    rig.mac->write(0x3A0, 4, 0x1008);
    CHECK(rig.mac->hear(response) && rig.filled(kManagementRing) == 0x1008);
}

TEST(radio_mac_hears_only_what_is_for_it) {
    MacRig rig;
    rig.make(kEverybodysRing, 2, 0x400, 0x400);
    AirFrame beacon = frame(0x80, 0, kEverybody, WifiNetwork::kAddress, WifiNetwork::kAddress, Bytes(12));
    CHECK(!rig.mac->hear(beacon));  // nobody says that it has arrived
    CHECK(rig.mac->read(0x510, 4) == (kOfEverybody | kHeard) && rig.filled(kEverybodysRing) == 8);
    rig.mac->write(0x510, 4, 0);
    beacon.megahertz = 2412;
    rig.mac->hear(beacon);
    rig.tuned = 2412;
    rig.mac->write(0x650, 4, 3);  // it shall stand still
    rig.mac->hear(beacon);
    CHECK(rig.filled(kEverybodysRing) == 8 && rig.mac->read(0x510, 4) == 0);
    rig.mac->write(0x650, 4, 0);
    rig.mac->hear(beacon);
    CHECK(rig.filled(kEverybodysRing) == 0x1000);

    rig.make(kManagementRing, 2, 0x300, 0x300);
    CHECK(!rig.mac->hear(frame(0x50, 0, kServer, WifiNetwork::kAddress, WifiNetwork::kAddress, {1})));
}

TEST(radio_mac_hears_data_in_several_buffers) {
    MacRig rig;
    rig.make(kDataRing, 5, 0x100, 0x1000);
    Bytes body(600);
    for (std::size_t n = 0; n < body.size(); n++)
        body[n] = static_cast<std::uint8_t>(n * 7);
    AirFrame data = frame(0x08, 2, kConsole, WifiNetwork::kAddress, kServer, body);
    data.rate = 540;
    CHECK(rig.mac->hear(data) && (rig.mac->read(0x510, 4) & kData));
    CHECK(rig.filled(kDataRing) == 24);
    CHECK(rig.at(kDescriptors) == (1u << 21 | 0x100 << 4 | 1) && rig.at(kDescriptors + 8) == 0x100 << 4);
    CHECK(rig.at(kDescriptors + 16) == (1u << 20 | 0x100 << 4));
    const Bytes record = rig.bytes(kBuffers, 700);
    CHECK(record[27] == 0x0C && record[52] == 0 && std::ranges::equal(ByteSpan(record).subspan(100), body));

    // The last buffer has room for all that is left.
    CHECK(rig.mac->hear(data) && rig.filled(kDataRing) == 0x1000);
    CHECK(rig.at(kDescriptors + 32) == (1u << 20 | 0x1000 << 4));
    CHECK(std::ranges::equal(rig.bytes(kBuffers + 0x364, 600), body));
}

TEST(radio_mac_sends_a_frame) {
    MacRig rig;
    rig.mac->write(0x254, 4, 1u << 4);
    rig.ask(4, kEverybody);
    rig.mac->write(0x060, 4, 4);
    rig.scheduler.advance(kMs);
    CHECK(rig.sent.empty());  // held
    rig.mac->write(0x254, 4, 0);
    CHECK(rig.sent.empty());  // it takes its time
    rig.mac->write(0x650, 4, 3);
    CHECK(rig.mac->read(0x658, 4) == 0);  // and comes to its end
    rig.scheduler.advance(kMs);
    CHECK(rig.mac->read(0x658, 4) == 0x30);
    CHECK(rig.sent.size() == 1 && rig.sent[0].megahertz == kMegahertz && rig.sent[0].rate == 540);
    const Bytes& data = rig.sent[0].data;
    CHECK(data.size() == 32 && data[0] == 0x40 && rig.sent[0].address(AirFrame::kTo) == kEverybody);
    CHECK(rig.sent[0].address(AirFrame::kFrom) == kConsole && data[24] == 0xAB);
    CHECK(rig.mac->read(0x064, 4) == 4 && rig.mac->read(0x010, 4) == 4);
    CHECK(rig.at(kPackets + 0xD00) == kRequest && rig.at(kRequest) == 0);
    CHECK((rig.lines & kLine) && rig.mac->read(0x510, 4) == kSent);
}

TEST(radio_mac_tries_again) {
    MacRig rig;
    rig.arrives = false;
    rig.ask(1, kServer);
    rig.mac->write(0x048, 4, 4);
    rig.scheduler.advance(10 * kMs);
    CHECK(rig.sent.size() == 8 && rig.at(kRequest) == 1u << 16 && rig.at(kRequest + 8) == 7u << 16);

    rig.ask(2, kServer, 1u << 8);  // no answer is wanted
    rig.mac->write(0x050, 4, 4);
    rig.scheduler.advance(10 * kMs);
    CHECK(rig.sent.size() == 9 && rig.at(kRequest) == 0 && rig.mac->read(0x010, 4) == 8);
}

// ---------------------------------------------------------------- the radio

TEST(radio_wifi_is_tuned) {
    Around around;
    WifiRadio radio(around.wires);
    const auto tune = [&](unsigned whole, int fraction) {
        radio.write(0x29, static_cast<std::uint8_t>(whole));
        radio.write(0x2A, static_cast<std::uint8_t>((whole >> 1 & 0x80) | 2 << 4));
        radio.write(0x2B, static_cast<std::uint8_t>(fraction >> 16 & 0x3F));
        radio.write(0x2C, static_cast<std::uint8_t>(fraction >> 8));
        radio.write(0x2D, static_cast<std::uint8_t>(fraction));
        return radio.megahertz();
    };
    CHECK(tune(125, -53'773) == 2437);
    CHECK(tune(124, -645'278) == 2412);
    CHECK(tune(127, 806'596) == 2484);
}

// ---------------------------------------------------------------- the ciphers of WPA2

Bytes counting(std::size_t size, unsigned from = 0) {
    Bytes out(size);
    for (std::size_t n = 0; n < size; n++)
        out[n] = static_cast<std::uint8_t>(from + n);
    return out;
}

// The example of 802.11, annex J.6.4: a frame as it is, and what goes through the air.
const Bytes kExampleKey{0xC9, 0x7C, 0x1F, 0x67, 0xCE, 0x37, 0x11, 0x85, 0x51, 0x4A, 0x8A, 0x19, 0xF2, 0xBD, 0xD5, 0x2F};
const Bytes kExampleHeader{0x08, 0x48, 0xC3, 0x2C, 0x0F, 0xD2, 0xE1, 0x28, 0xA5, 0x7C, 0x50, 0x30,
                           0xF1, 0x84, 0x44, 0x08, 0xAB, 0xAE, 0xA5, 0xB8, 0xFC, 0xBA, 0x80, 0x33};
const Bytes kExampleNumber{0x0C, 0xE7, 0x00, 0x20, 0x76, 0x97, 0x03, 0xB5};
const Bytes kExample{0xF8, 0xBA, 0x1A, 0x55, 0xD0, 0x2F, 0x85, 0xAE, 0x96, 0x7B,
                     0xB6, 0x2F, 0xB6, 0xCD, 0xA8, 0xEB, 0x7E, 0x78, 0xA0, 0x50};
const Bytes kExampleSecret{0xF3, 0xD0, 0xA2, 0xFE, 0x9A, 0x3D, 0xBF, 0x23, 0x42, 0xA6, 0x43, 0xE4, 0x32, 0x46,
                           0xE8, 0x0C, 0x3C, 0x04, 0xD0, 0x19, 0x78, 0x45, 0xCE, 0x0B, 0x16, 0xF9, 0x76, 0x23};

AirFrame example() {
    AirFrame out{.megahertz = kMegahertz, .data = kExampleHeader};
    for (const Bytes& more : {kExampleNumber, kExampleSecret})
        out.data.insert(out.data.end(), more.begin(), more.end());
    return out;
}

TEST(radio_air_ccmp) {
    CcmpKey key(kExampleKey, 0);
    AirFrame frame = example();
    CHECK(key.open(frame) && std::ranges::equal(frame.body(), kExample));
    frame = example();
    CHECK(!key.open(frame));  // heard before
    CcmpKey fresh(kExampleKey, 0);
    frame = example();
    frame.data.back() ^= 1;
    CHECK(!fresh.open(frame));
    frame = example();
    frame.data[1] |= AirFrame::kSleeps | AirFrame::kMore;  // may change on the way
    CHECK(fresh.open(frame));

    CcmpKey sender(counting(16), 1);
    CcmpKey receiver(counting(16), 1);
    for (unsigned n = 1; n <= 2; n++) {
        frame = example();
        frame.data.resize(AirFrame::kBody + 5);
        const Bytes before(frame.body().begin(), frame.body().end());
        sender.protect(frame);
        CHECK(sender.sent() == n && frame.body().size() == 5 + 16 && frame.body()[0] == n && frame.body()[3] == 0x60);
        CHECK(receiver.open(frame) && std::ranges::equal(frame.body(), before));
    }
}

TEST(radio_air_wpa2_keys) {
    // 802.11, annex J.3, the first example, and RFC 3394, 4.1
    const Bytes expanded = wpa2_expand(Bytes(20, 0x0B), "prefix", bytes_in("Hi There"), 24);
    CHECK(expanded == Bytes({0xBC, 0xD4, 0xC6, 0x50, 0xB3, 0x0B, 0x96, 0x84, 0x95, 0x18, 0x29, 0xE0,
                             0xD7, 0x5F, 0x9D, 0x54, 0xB8, 0x62, 0x17, 0x5E, 0xD9, 0xF0, 0x06, 0x06}));
    Bytes data;
    for (unsigned n = 0; n < 16; n++)
        data.push_back(static_cast<std::uint8_t>(n * 0x11));
    CHECK(wrap_key(counting(16), data) ==
          Bytes({0x1F, 0xA6, 0x8B, 0x0A, 0x81, 0x12, 0xB4, 0x47, 0xAE, 0xF3, 0x4B, 0xD8,
                 0xFB, 0x5A, 0x7B, 0x82, 0x9D, 0x3E, 0x86, 0x23, 0x71, 0xD2, 0xCF, 0xE5}));
}

struct CipherRig : Around {
    Bus bus;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x1000);
    FrameCipher cipher{wires, bus};

    // The example's key and the blocks before its data, as the program writes them
    CipherRig() {
        bus.map_ram(kPackets, ram, 0, 0x1000, "packets");
        const Bytes blocks{0x59, 0x00, 0x50, 0x30, 0xF1, 0x84, 0x44, 0x08, 0xB5, 0x03, 0x97, 0x76,
                           0xE7, 0x0C, 0x00, 0x14, 0x00, 0x16, 0x08, 0x40, 0x0F, 0xD2, 0xE1, 0x28,
                           0xA5, 0x7C, 0x50, 0x30, 0xF1, 0x84, 0x44, 0x08, 0xAB, 0xAE, 0xA5, 0xB8,
                           0xFC, 0xBA, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        for (Addr at = 0; at < 16; at += 4)
            cipher.write(0x08 + at, 4, rd32(kExampleKey, at));
        for (Addr at = 0; at < 48; at += 4)
            cipher.write(0x40 + at, 4, rd32(blocks, at));
    }
    void start(std::uint32_t way, Addr from, Addr to) {
        cipher.write(0x04, 4, static_cast<std::uint32_t>(kExample.size()) << 16 | way);
        cipher.write(0x38, 4, from);
        cipher.write(0x3C, 4, to);
        cipher.write(0x1100, 4, 0x8000);
        cipher.write(0x00, 4, cipher.read(0x00, 4) | 1);
    }
    Bytes bytes(Addr at, std::size_t size) const {
        Bytes out(size);
        CHECK(bus.read_block(at, out));
        return out;
    }
};

TEST(radio_cipher) {
    constexpr std::uint32_t kCipherLine = 1u << 17;
    CipherRig rig;
    CHECK(rig.bus.write_block(kPackets, kExample));
    rig.start(0x410, kPackets, kPackets);
    CHECK(!(rig.lines & kCipherLine));
    rig.scheduler.advance(kUs);
    CHECK((rig.lines & kCipherLine) && rig.cipher.read(0x00, 4) == 0x300);
    CHECK(rig.bytes(kPackets, kExampleSecret.size()) == kExampleSecret);
    rig.cipher.write(0x00, 4, 0);
    CHECK(!(rig.lines & kCipherLine));

    rig.start(0x418, kPackets, kPackets + 0x100);
    rig.scheduler.advance(kUs);
    CHECK(rig.cipher.read(0x00, 4) == 0x300 && rig.bytes(kPackets + 0x100, kExample.size()) == kExample);
    CHECK(rig.bus.write(kPackets, 1, 0));
    rig.start(0x418, kPackets, kPackets + 0x200);
    rig.scheduler.advance(kUs);
    CHECK(rig.cipher.read(0x00, 4) == 0x308 && rig.bytes(kPackets + 0x200, 4) == Bytes(4));

    rig.start(0x410, kPackets, kPackets);
    rig.cipher.reset();
    rig.scheduler.advance(kUs);
    CHECK(!(rig.lines & kCipherLine) && rig.cipher.read(0x00, 4) == 0);
}

// ---------------------------------------------------------------- the access point

struct Wire final : NetLink {
    bool in = false;
    std::vector<Bytes> sent;
    void attached(Scheduler& /*scheduler*/, Turn /*turn*/) override { in = true; }
    void detached() override { in = false; }
    void send(ByteSpan data) override { sent.emplace_back(data.begin(), data.end()); }
};

struct PointRig : Around {
    Wire network;
    bool listens = true;
    std::vector<AirFrame> heard;
    std::optional<AccessPoint> point;

    explicit PointRig(const std::string& password = {}) {
        point.emplace(wires, network, password, [this](const AirFrame& each) {
            if (listens)
                heard.push_back(each);
            return listens;
        });
    }
    bool say(unsigned kind, unsigned flags, const Bytes& body, const AirAddress& third = WifiNetwork::kAddress) {
        return point->take(frame(kind, flags, WifiNetwork::kAddress, kConsole, third, body));
    }
    // What the access point has said since, but for its beacons
    std::vector<AirFrame> next(Picoseconds time = 5 * kMs) {
        heard.clear();
        scheduler.advance(time);
        std::vector<AirFrame> out;
        std::ranges::copy_if(heard, std::back_inserter(out),
                             [](const AirFrame& each) { return each.kind() != AirKind::Beacon; });
        return out;
    }
    void join() {
        CHECK(say(0xB0, 0, {0, 0, 1, 0, 0, 0}));
        next();
        CHECK(say(0x00, 0, {0x21, 0, 10, 0, 0, 7, 'V', 'i', 't', 'a', 'E', 'M', 'U'}));
        next();
        CHECK(network.in);
    }
};

const Bytes kHello{0xAA, 0xAA, 3, 0, 0, 0, 8, 0, 0x45, 0x11};

TEST(access_point_calls) {
    PointRig rig;
    rig.scheduler.advance(210 * kMs);
    CHECK(rig.heard.size() == 2 && rig.heard[0].kind() == AirKind::Beacon && rig.heard[0].megahertz == kMegahertz);
    const ByteSpan body = rig.heard[1].body();
    CHECK(rig.heard[1].address(AirFrame::kTo) == kEverybody);
    CHECK(rig.heard[1].address(AirFrame::kThird) == WifiNetwork::kAddress);
    CHECK(rd64(body, 0) / 1000 == 204 && rd16(body, 8) == 100 && rd16(body, 10) == 0x0421);
    CHECK(body[12] == 0 && text_in(body.subspan(14, body[13])) == "VitaEMU");
    CHECK(std::ranges::equal(body.subspan(37, 3), Bytes{3, 1, 6}));
    CHECK(std::ranges::equal(body.subspan(40), Bytes{5, 4, 0, 1, 0, 0}));
}

TEST(access_point_answers_a_search) {
    PointRig rig;
    const auto search = [&](const Bytes& body, const AirAddress& to = kEverybody) {
        return rig.point->take(frame(0x40, 0, to, kConsole, to, body));
    };
    CHECK(!search({0, 0}));  // for everybody: nobody says that it has arrived
    const std::vector<AirFrame> answers = rig.next();
    CHECK(answers.size() == 1 && answers[0].kind() == AirKind::ProbeResponse);
    CHECK(answers[0].address(AirFrame::kTo) == kConsole && answers[0].body().size() == 40);
    search({0, 7, 'V', 'i', 't', 'a', 'E', 'M', 'U'});
    CHECK(rig.next().size() == 1);
    search({0, 2, 'V', 'i'});
    CHECK(rig.next().empty());
    AirFrame elsewhere = frame(0x40, 0, kEverybody, kConsole, kEverybody, {0, 0});
    elsewhere.megahertz = 2412;
    rig.point->take(elsewhere);
    CHECK(rig.next().empty());
}

TEST(access_point_lets_the_console_in) {
    PointRig rig;
    CHECK(rig.say(0x08, 1, kHello, kServer));  // it is no member
    std::vector<AirFrame> answers = rig.next();
    CHECK(answers.size() == 1 && answers[0].kind() == AirKind::Deauthentication && rd16(answers[0].body(), 0) == 7);

    CHECK(rig.say(0xB0, 0, {1, 0, 1, 0, 0, 0}));  // with a key that both have: not here
    answers = rig.next();
    CHECK(answers.size() == 1 && std::ranges::equal(answers[0].body(), Bytes{1, 0, 2, 0, 13, 0}));
    CHECK(rig.say(0xB0, 0, {0, 0, 1, 0, 0, 0}));
    answers = rig.next();
    CHECK(answers.size() == 1 && std::ranges::equal(answers[0].body(), Bytes{0, 0, 2, 0, 0, 0}) && !rig.network.in);
    CHECK(rig.say(0x00, 0, {0x21, 0, 10, 0, 0, 7, 'V', 'i', 't', 'a', 'E', 'M', 'U'}));
    answers = rig.next();
    CHECK(answers.size() == 1 && answers[0].kind() == AirKind::AssociationResponse && rig.network.in);
    CHECK(std::ranges::equal(answers[0].body().first(6), Bytes{0x21, 4, 0, 0, 1, 0xC0}));

    CHECK(rig.say(0xC0, 0, {3, 0}) && !rig.network.in);
}

TEST(access_point_passes_frames_on) {
    PointRig rig;
    rig.join();
    CHECK(rig.say(0x08, 1, kHello, kServer));
    const Bytes ethernet{2, 9, 9, 9, 9, 9, 2, 1, 2, 3, 4, 5, 8, 0, 0x45, 0x11};
    CHECK(rig.network.sent.size() == 1 && rig.network.sent[0] == ethernet);

    rig.network.on_frame(Bytes{2, 1, 2, 3, 4, 5, 2, 9, 9, 9, 9, 9, 8, 0, 0x45, 0x11});
    const std::vector<AirFrame> answers = rig.next();
    CHECK(answers.size() == 1 && answers[0].kind() == AirKind::Data && answers[0].data[1] == 2);
    CHECK(answers[0].address(AirFrame::kTo) == kConsole && answers[0].address(AirFrame::kThird) == kServer);
    CHECK(std::ranges::equal(answers[0].body(), kHello));
}

TEST(access_point_keeps_frames_for_who_sleeps) {
    PointRig rig;
    rig.join();
    CHECK(rig.say(0x48, 0x11, {}));
    const Bytes own{2, 1, 2, 3, 4, 5, 2, 9, 9, 9, 9, 9, 8, 0, 0x45, 0x11};
    Bytes group = own;
    std::ranges::fill_n(group.begin(), 6, std::uint8_t{0xFF});
    for (const Bytes& each : {own, own, own, group})
        rig.network.on_frame(each);
    const std::vector<AirFrame> with_beacon = rig.next(110 * kMs);
    CHECK(with_beacon.size() == 1 && with_beacon[0].is_for_group());
    const auto beacon = std::ranges::find(rig.heard, AirKind::Beacon, &AirFrame::kind);
    CHECK(beacon != rig.heard.end() && std::ranges::equal(beacon->body().last(6), Bytes{5, 4, 0, 1, 1, 2}));

    CHECK(rig.say(0xA4, 0, {}));
    const std::vector<AirFrame> one = rig.next();
    CHECK(one.size() == 1 && one[0].has(AirFrame::kMore));
    CHECK(rig.say(0x48, 1, {}));  // it is awake
    const std::vector<AirFrame> rest = rig.next();
    CHECK(rest.size() == 2 && !rest[1].has(AirFrame::kMore));
}

// What the console does for a password
struct Joining : PointRig {
    static constexpr std::size_t kPrefix = 8;  // what says that a message follows
    Bytes nonce = counting(32, 0x80);
    Wpa2Keys keys;

    Joining() : PointRig("a password") {
        CHECK(say(0xB0, 0, {0, 0, 1, 0, 0, 0}));
        next();
        Bytes ask{0x31, 0, 10, 0, 0, 7, 'V', 'i', 't', 'a', 'E', 'M', 'U'};
        ask.insert(ask.end(), WifiNetwork::kCiphers.begin(), WifiNetwork::kCiphers.end());
        CHECK(say(0x00, 0, ask));
    }
    static Bytes message(const AirFrame& frame) {
        CHECK(frame.kind() == AirKind::Data && !frame.has(AirFrame::kProtected));
        CHECK(std::ranges::equal(frame.body().first(kPrefix), Bytes{0xAA, 0xAA, 3, 0, 0, 0, 0x88, 0x8E}));
        return {frame.body().begin() + kPrefix, frame.body().end()};
    }
    void answer(const Bytes& question, std::uint16_t info, const Bytes& from, const Bytes& key) {
        Bytes out(99);
        out[0] = 1;
        out[1] = 3;
        out[3] = 95;
        out[4] = 2;
        out[5] = static_cast<std::uint8_t>(info >> 8);
        out[6] = static_cast<std::uint8_t>(info);
        std::copy_n(question.begin() + 9, 8, out.begin() + 9);
        std::ranges::copy(from, out.begin() + 17);
        std::ranges::copy(wpa2_check(key, out), out.begin() + 81);
        out.insert(out.begin(), {0xAA, 0xAA, 3, 0, 0, 0, 0x88, 0x8E});
        CHECK(say(0x08, 1, out));
    }
};

TEST(access_point_asks_for_the_password) {
    Joining rig;
    std::vector<AirFrame> heard = rig.next();
    CHECK(heard.size() == 2 && std::ranges::equal(heard[0].body().first(4), Bytes{0x31, 4, 0, 0}));
    const Bytes first = Joining::message(heard[1]);
    CHECK(first.size() == 99 && first[5] == 0 && first[6] == 0x8A && first[16] == 1);
    const Bytes point_nonce(first.begin() + 17, first.begin() + 49);
    rig.keys = Wpa2Keys(WifiNetwork::master_key("a password"), kConsole, WifiNetwork::kAddress, rig.nonce, point_nonce);

    rig.answer(first, 0x010A, rig.nonce, counting(16));  // of another password
    CHECK(rig.next().empty());
    heard = rig.next(1000 * kMs);
    CHECK(heard.size() == 1 && Joining::message(heard[0])[16] == 2);  // asked again
    rig.answer(Joining::message(heard[0]), 0x010A, rig.nonce, rig.keys.check);
    heard = rig.next();
    CHECK(heard.size() == 1);
    const Bytes third = Joining::message(heard[0]);
    CHECK(third[5] == 0x13 && third[6] == 0xCA && third.size() == 99u + 56 && !rig.network.in);
    CHECK(std::ranges::equal(wpa2_check(rig.keys.check, third), ByteSpan(third).subspan(81, 16)));
    rig.answer(third, 0x030A, Bytes(32), rig.keys.check);
    CHECK(rig.network.in && rig.next(3000 * kMs).empty());

    CcmpKey mine(rig.keys.frames, 0);
    AirFrame data = frame(0x08, 1, WifiNetwork::kAddress, kConsole, kServer, kHello);
    rig.point->take(data);
    CHECK(rig.network.sent.empty());  // anybody could say that
    mine.protect(data);
    rig.point->take(data);
    CHECK(rig.network.sent.size() == 1 && rig.network.sent[0].size() == 16);
    rig.network.on_frame(Bytes{2, 1, 2, 3, 4, 5, 2, 9, 9, 9, 9, 9, 8, 0, 0x45, 0x11});
    heard = rig.next();
    CcmpKey theirs(rig.keys.frames, 0);
    CHECK(heard.size() == 1 && theirs.open(heard[0]) && std::ranges::equal(heard[0].body(), kHello));
}

TEST(access_point_gives_up_without_the_password) {
    Joining rig;
    const std::vector<AirFrame> heard = rig.next(4100 * kMs);
    CHECK(heard.size() == 6 && heard[5].kind() == AirKind::Deauthentication && heard[5].body()[0] == 15);
}

TEST(access_point_notices_who_is_gone) {
    PointRig rig;
    rig.join();
    rig.listens = false;
    for (unsigned n = 0; n < 4; n++)
        rig.network.on_frame(Bytes{2, 1, 2, 3, 4, 5, 2, 9, 9, 9, 9, 9, 8, 0, 0x45, 0x11});
    rig.next(20 * kMs);
    CHECK(!rig.network.in);
}

}  // namespace

}  // namespace vitaemu

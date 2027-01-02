// UDP to the outside, names, the filter and the sockets. The router's part is tried with a made-up world
// outside; the sockets are tried over loopback, and nothing here sends anywhere else.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>

#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#endif

#include "host/net/name_filter.h"
#include "host/net/outside_parts.h"
#include "host/net/router.h"
#include "host/net/router_udp.h"
#include "test_util.h"

namespace vitaemu {

namespace {

constexpr Picoseconds kMs = 1'000'000'000, kSecond = 1000 * kMs;
constexpr std::uint32_t kGw = 0x0A560001, kMe = 0x0A560002, kFar = 0x5DB8D822, kOther = 0x08080404,
                        kServer = 0xC0A80101;
constexpr std::uint32_t kHere = 0x7F000001;

TEST(name_filter) {
    for (const char* name :
         {"playstation.net", "a0.ww.np.dl.playstation.net", "PlayStation.NET", "AUTH.API.SONYENTERTAINMENTNETWORK.COM",
          "www.playstation.com", "x.playstation.org", "playstation.net.", "fus01.psp2.update.playstation.net",
          "account.sonyentertainmentnetwork.com", "us.scea.com", "ps3.scee.net"})
        CHECK(net::name_refused(name));
    for (const char* name : {"notplaystation.net", "playstation.net.example", "playstation", "net", "", ".",
                             "example.com", "playstation-net.com", "playstationxnet", "laystation.net", "sony.com",
                             "scea.com.example", "playstation.net.."})
        CHECK(!net::name_refused(name));
    std::mt19937 random(5);
    for (int i = 0; i < 20000; i++) {
        std::string name(random() % 40, 0);
        for (char& c : name)
            c = random() % 4 ? static_cast<char>(random()) : '.';
        CHECK(!net::name_refused(name));
        CHECK(net::name_refused(name + ".playstation.net"));
    }
}

// The world outside, made up: what was sent is kept, and what is to come is put here by the test.
struct Datagram {
    std::uint32_t address = 0;
    std::uint16_t port = 0;
    Bytes data;
};

struct FakeSocket {
    std::vector<Datagram> sent;
    std::deque<Datagram> coming;
    bool closed = false;
};

struct FakeOutside : Outside {
    std::vector<std::shared_ptr<FakeSocket>> sockets;
    std::map<std::uint32_t, std::string> refused;
    std::uint32_t server = kServer;
    bool no_socket = false, send_fails = false;

    struct Socket : Datagrams {
        FakeOutside& world;
        std::shared_ptr<FakeSocket> s;
        Socket(FakeOutside& world, std::shared_ptr<FakeSocket> s) : world(world), s(std::move(s)) {}
        Socket(const Socket&) = delete;
        Socket& operator=(const Socket&) = delete;
        Socket(Socket&&) = delete;
        Socket& operator=(Socket&&) = delete;
        ~Socket() override { s->closed = true; }
        bool send(std::uint32_t to, std::uint16_t port, ByteSpan data) override {
            if (world.send_fails)
                return false;
            s->sent.push_back({to, port, Bytes(data.begin(), data.end())});
            return true;
        }
        bool receive(std::uint32_t& from, std::uint16_t& port, Bytes& data) override {
            if (s->coming.empty())
                return false;
            from = s->coming.front().address;
            port = s->coming.front().port;
            data = s->coming.front().data;
            s->coming.pop_front();
            return true;
        }
    };

    std::string refusal(std::uint32_t address) const override {
        const auto it = refused.find(address);
        return it == refused.end() ? std::string() : it->second;
    }
    std::unique_ptr<Stream> connect(std::uint32_t /*address*/, std::uint16_t /*port*/) override { return nullptr; }
    std::unique_ptr<Datagrams> datagrams() override {
        if (no_socket)
            return nullptr;
        sockets.push_back(std::make_shared<FakeSocket>());
        return std::make_unique<Socket>(*this, sockets.back());
    }
    std::uint32_t name_server() const override { return server; }
};

struct Sent {
    std::uint8_t protocol;
    std::uint32_t from, to;
    Bytes payload;
};

struct Rig {
    Picoseconds now = 0;
    FakeOutside world;
    std::vector<Sent> got;
    std::vector<std::string> drops, log;
    net::RouterUdp udp{{[this] { return now; },
                        [this](std::uint8_t protocol, std::uint32_t from, std::uint32_t to, ByteSpan payload) {
                            got.push_back({protocol, from, to, Bytes(payload.begin(), payload.end())});
                        },
                        [this](const std::string& kind) { drops.push_back(kind); },
                        [this](const std::string& line) { log.push_back(line); }},
                       world};

    std::size_t dropped(const std::string& part) const {
        return std::count_if(drops.begin(), drops.end(),
                             [&](const std::string& s) { return s.find(part) != std::string::npos; });
    }

    // A datagram of the console's to the outside, as the router hands it on.
    void send(std::uint16_t from_port, std::uint32_t to, std::uint16_t to_port, const Bytes& data,
              std::uint32_t from = kMe) {
        const Bytes segment = net::make_udp({from_port, to_port, data}, from, to);
        net::Ipv4 ip;
        ip.protocol = net::kUdp;
        ip.from = from;
        ip.to = to;
        const Bytes packet = net::make_ipv4(ip, segment);
        net::Ipv4 read;
        CHECK(net::read_ipv4(packet, read));
        net::Udp datagram;
        CHECK(net::read_udp(read.payload, from, to, datagram));
        udp.packet(read, datagram);
    }

    // A question put to the gateway.
    bool ask(const Bytes& message, std::uint16_t from_port = 5000, std::uint32_t from = kMe) {
        net::Dns dns;
        if (!net::read_dns(message, dns))
            return false;
        udp.question(from, {from_port, 53, message}, dns);
        return true;
    }

    void tick(Picoseconds after = kMs) {
        now += after;
        udp.tick();
    }

    // The datagram in got[i], checked.
    net::Udp answer(std::size_t i, std::uint32_t from, std::uint32_t to = kMe) const {
        CHECK(i < got.size());
        CHECK(got[i].protocol == net::kUdp && got[i].from == from && got[i].to == to);
        net::Udp out;
        CHECK(net::read_udp(got[i].payload, from, to, out));
        return out;
    }
};

Bytes bytes_of(ByteSpan s) { return {s.begin(), s.end()}; }

TEST(router_udp_refused) {
    Rig rig;
    rig.world.refused = {{kFar, "the home network"}};
    rig.send(4000, kFar, 9, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
    CHECK(rig.world.sockets.empty() && !rig.udp.busy());
    CHECK(rig.drops == std::vector<std::string>{"UDP to the home network"});
    CHECK(rig.got.size() == 1 && rig.got[0].protocol == net::kIcmp && rig.got[0].from == kGw && rig.got[0].to == kMe);
    net::Icmp icmp;
    CHECK(net::read_icmp(rig.got[0].payload, icmp));
    CHECK(icmp.type == 3 && icmp.code == 13 && icmp.rest == 0);
    // The IP header of what was refused and its first 8 bytes.
    CHECK(icmp.data.size() == 28);
    CHECK(net::be32(icmp.data, 12) == kMe && net::be32(icmp.data, 16) == kFar);
    CHECK(net::be16(icmp.data, 20) == 4000 && net::be16(icmp.data, 22) == 9 && net::be16(icmp.data, 24) == 18);
    // Asked before every send, also from a port that has its socket already.
    rig.send(4000, kOther, 9, {1});
    rig.world.refused[kOther] = "this PC";
    rig.send(4000, kOther, 9, {2});
    CHECK(rig.world.sockets.at(0)->sent.size() == 1);
    CHECK(rig.dropped("UDP to this PC") == 1);
}

TEST(router_udp_forward) {
    Rig rig;
    CHECK(!rig.udp.busy());
    rig.send(4000, kFar, 9, {1, 2, 3});
    CHECK(rig.udp.busy() && rig.world.sockets.size() == 1);
    const auto first = rig.world.sockets[0];
    CHECK(first->sent.size() == 1 && first->sent[0].address == kFar && first->sent[0].port == 9 &&
          first->sent[0].data == (Bytes{1, 2, 3}));
    // The same console port: the same socket. Another port or address of the console: another.
    rig.send(4000, kOther, 10, {4});
    CHECK(rig.world.sockets.size() == 1 && first->sent.size() == 2);
    rig.send(4001, kFar, 9, {5});
    rig.send(4000, kFar, 9, {6}, 0x0A560009);
    CHECK(rig.world.sockets.size() == 3);
    // Answers come back as from whom they came, to the port that asked.
    first->coming.push_back({kFar, 9, {7, 7}});
    first->coming.push_back({kOther, 999, {8}});    // another port of one it has sent to
    first->coming.push_back({0x01020304, 9, {9}});  // a stranger
    rig.world.sockets[2]->coming.push_back({kFar, 9, {}});
    CHECK(rig.got.empty());
    rig.tick();
    CHECK(rig.got.size() == 3);
    net::Udp a = rig.answer(0, kFar);
    CHECK(a.from == 9 && a.to == 4000 && bytes_of(a.payload) == (Bytes{7, 7}));
    a = rig.answer(1, kOther);
    CHECK(a.from == 999 && a.to == 4000 && bytes_of(a.payload) == Bytes{8});
    a = rig.answer(2, kFar, 0x0A560009);
    CHECK(a.from == 9 && a.to == 4000 && a.payload.empty());
    CHECK(rig.dropped("UDP from an address the console has not sent to") == 1);
    // A socket of one port knows nothing of whom another has sent to.
    rig.world.sockets[1]->coming.push_back({kOther, 10, {1}});
    rig.tick();
    CHECK(rig.got.size() == 3);
    // A long answer goes on whole: the router makes the fragments.
    first->coming.push_back({kFar, 9, Bytes(60000, 0x5A)});
    rig.tick();
    CHECK(rig.answer(3, kFar).payload.size() == 60000);
    // A few at each tick, strangers counted too.
    rig.got.clear();
    for (int i = 0; i < 20; i++)
        first->coming.push_back({i % 2 ? kFar : 0x01020304u, 9, {1}});
    rig.tick();
    CHECK(rig.got.size() == 4 && first->coming.size() == 12);
    rig.tick();
    rig.tick();
    CHECK(rig.got.size() == 10 && first->coming.empty());
}

TEST(router_udp_expiry) {
    Rig rig;
    rig.send(4000, kFar, 9, {1});
    const auto socket = rig.world.sockets[0];
    rig.tick(59 * kSecond);
    CHECK(rig.udp.busy() && !socket->closed);
    // The console sending is traffic, and so is an answer; a stranger's datagram is not.
    rig.send(4000, kFar, 9, {2});
    rig.tick(59 * kSecond);
    CHECK(rig.udp.busy());
    socket->coming.push_back({kFar, 9, {3}});
    rig.tick(0);
    CHECK(rig.got.size() == 1);
    rig.tick(59 * kSecond);
    socket->coming.push_back({0x01020304, 9, {3}});
    rig.tick(0);
    rig.tick(kSecond - 1);
    CHECK(rig.udp.busy() && !socket->closed);
    rig.tick(1);
    CHECK(!rig.udp.busy() && socket->closed);
    // Asked again, it is a new one.
    rig.send(4000, kFar, 9, {4});
    CHECK(rig.world.sockets.size() == 2);
    // The cable out: everything goes.
    CHECK(rig.ask(hex("12340100000100000000000001610000010001")));  // a question for "a"
    CHECK(rig.world.sockets.size() == 3);
    rig.udp.close_all();
    CHECK(!rig.udp.busy() && rig.world.sockets[1]->closed && rig.world.sockets[2]->closed);
}

TEST(router_udp_limits) {
    Rig rig;
    for (std::uint16_t port = 0; port < 128; port++)
        rig.send(static_cast<std::uint16_t>(1000 + port), kFar, 9, {1});
    CHECK(rig.world.sockets.size() == 128 && rig.drops.empty());
    rig.send(2000, kFar, 9, {1});
    CHECK(rig.world.sockets.size() == 128);
    CHECK(rig.dropped("table of UDP ports is full") == 1);
    rig.send(1000, kFar, 9, {2});  // one that is there still goes
    CHECK(rig.world.sockets[0]->sent.size() == 2);
    rig.tick(60 * kSecond);
    rig.send(2000, kFar, 9, {1});
    CHECK(rig.world.sockets.size() == 129);

    // Addresses remembered for one port.
    Rig many;
    for (std::uint32_t i = 0; i < 257; i++)
        many.send(4000, kFar + i, 9, {1});
    CHECK(many.world.sockets[0]->sent.size() == 256);
    CHECK(many.dropped("more addresses") == 1);
    many.send(4000, kFar, 10, {1});
    CHECK(many.world.sockets[0]->sent.size() == 257);

    Rig none;
    none.world.no_socket = true;
    none.send(4000, kFar, 9, {1});
    CHECK(none.dropped("no socket") == 1 && !none.udp.busy());
    none.world.no_socket = false;
    none.world.send_fails = true;
    none.send(4000, kFar, 9, {1});
    CHECK(none.dropped("did not send") == 1);
    // What was never sent gives nobody the right to answer.
    none.world.sockets[0]->coming.push_back({kFar, 9, {1}});
    none.tick();
    CHECK(none.got.empty() && none.dropped("has not sent to") == 1);
}

Bytes qname(const std::string& name) {
    Bytes out;
    for (std::size_t at = 0; at < name.size();) {
        const std::size_t dot = std::min(name.find('.', at), name.size());
        out.push_back(static_cast<std::uint8_t>(dot - at));
        const std::string_view label = std::string_view(name).substr(at, dot - at);
        out.insert(out.end(), label.begin(), label.end());
        at = dot + 1;
    }
    out.push_back(0);
    return out;
}

Bytes message(unsigned id, unsigned flags, const Bytes& name, const Bytes& tail = {}, unsigned type = 1) {
    Bytes out;
    for (const unsigned v : {id, flags, 1u, 0u, 0u, 0u})
        net::add16(out, static_cast<std::uint16_t>(v));
    net::add(out, name);
    net::add16(out, static_cast<std::uint16_t>(type));
    net::add16(out, 1);
    net::add(out, tail);
    return out;
}

Bytes query(unsigned id, const std::string& name) { return message(id, 0x0100, qname(name)); }

std::uint16_t id_of(const Bytes& m) { return net::be16(m, 0); }

Bytes with_id(Bytes m, unsigned id) {
    m.at(0) = static_cast<std::uint8_t>(id >> 8);
    m.at(1) = static_cast<std::uint8_t>(id);
    return m;
}

TEST(router_names_refused) {
    Rig rig;
    CHECK(rig.ask(query(0xBEEF, "Auth.API.PlayStation.net")));
    CHECK(rig.world.sockets.empty() && !rig.udp.busy());
    CHECK(rig.got.size() == 1);
    net::Udp a = rig.answer(0, kGw);
    CHECK(a.from == 53 && a.to == 5000);
    CHECK(bytes_of(a.payload) == message(0xBEEF, 0x8185, qname("Auth.API.PlayStation.net")));
    CHECK(rig.log.size() == 1 && rig.log[0].find("Auth.API.PlayStation.net") != std::string::npos);
    CHECK(rig.ask(query(1, "auth.api.playstation.NET")));
    CHECK(rig.ask(message(2, 0, qname("a.playstation.com"))));
    CHECK(rig.log.size() == 2 && rig.got.size() == 3);
    CHECK(net::be16(rig.answer(2, kGw).payload, 2) == 0x8085);  // recursion not asked for, so not echoed
    CHECK(rig.drops.empty());
    // What is in a name does not reach the log as it is.
    CHECK(rig.ask(query(3, "a\n\x1b[2J.playstation.net")));
    CHECK(rig.log.size() == 3);
    for (const char c : rig.log[2])
        CHECK(c >= 32 && c < 127);
    // Not for ever: a console that makes up names does not fill the log.
    for (int i = 0; i < 200; i++)
        CHECK(rig.ask(query(4, "n" + std::to_string(i) + ".playstation.net")));
    CHECK(rig.log.size() <= 65 && rig.got.size() == 204);

    // Past the gateway, to a server set by hand: not sent either.
    Rig past;
    past.send(4000, kOther, 53, query(5, "a.playstation.net"));
    CHECK(past.world.sockets.empty() && past.got.empty() && past.log.size() == 1);
    CHECK(past.dropped("past the gateway") == 1);
    past.send(4000, kOther, 53, query(5, "example.com"));
    past.send(4000, kOther, 54, query(5, "a.playstation.net"));  // not a name server's port
    CHECK(past.world.sockets.at(0)->sent.size() == 2);
}

TEST(router_names_forwarded) {
    Rig rig;
    // What follows the question goes on too, as it came.
    const Bytes asked = message(0xBEEF, 0x0100, qname("Example.com"), {9, 9, 9});
    CHECK(rig.ask(asked));
    CHECK(rig.udp.busy() && rig.got.empty() && rig.world.sockets.size() == 1);
    const auto socket = rig.world.sockets[0];
    CHECK(socket->sent.size() == 1 && socket->sent[0].address == kServer && socket->sent[0].port == 53);
    const std::uint16_t ours = id_of(socket->sent[0].data);
    CHECK(socket->sent[0].data == with_id(asked, ours));
    // Another console port with the same number of its own: ours tell them apart.
    CHECK(rig.ask(asked, 5001));
    CHECK(socket->sent.size() == 2);
    const std::uint16_t other = id_of(socket->sent[1].data);
    CHECK(other != ours);
    const Bytes reply = message(other, 0x8180, qname("Example.com"), {1, 2, 3, 4});
    socket->coming.push_back({kServer, 53, reply});
    rig.tick();
    CHECK(rig.got.size() == 1);
    net::Udp a = rig.answer(0, kGw);
    CHECK(a.from == 53 && a.to == 5001 && bytes_of(a.payload) == with_id(reply, 0xBEEF));
    CHECK(rig.udp.busy());
    // Longer than 512 bytes, and a record that cannot be read: passed on as they are.
    const Bytes big = message(ours, 0x8380, qname("Example.com"), Bytes(3000, 0xC0));
    socket->coming.push_back({kServer, 53, big});
    rig.tick();
    a = rig.answer(1, kGw);
    CHECK(a.to == 5000 && bytes_of(a.payload) == with_id(big, 0xBEEF));
    // Nothing waits: the socket goes.
    CHECK(!rig.udp.busy() && socket->closed);
    CHECK(rig.drops.empty() && rig.log.empty());
    CHECK(rig.ask(asked));
    CHECK(rig.world.sockets.size() == 2);

    // No name server: "server failure", at once.
    Rig none;
    none.world.server = 0;
    CHECK(none.ask(asked));
    CHECK(none.world.sockets.empty() && !none.udp.busy());
    CHECK(bytes_of(none.answer(0, kGw).payload) == message(0xBEEF, 0x8182, qname("Example.com")));
    CHECK(none.dropped("no name server") == 1);
    none.world.server = kServer;
    none.world.no_socket = true;
    CHECK(none.ask(asked));
    CHECK(none.dropped("no socket") == 1 && !none.udp.busy());
    none.world.no_socket = false;
    none.world.send_fails = true;
    CHECK(none.ask(asked));
    CHECK(none.dropped("could not be sent") == 1 && !none.udp.busy());
    // A name that points somewhere else in the message would not be the same with our number in it.
    Rig odd;
    CHECK(odd.ask(message(0x0161, 0, {0xC0, 0x00})));
    CHECK(odd.world.sockets.empty() && !odd.udp.busy() && odd.dropped("written as no question is") == 1);
}

TEST(router_names_strangers) {
    Rig rig;
    CHECK(rig.ask(query(7, "example.com")));
    const auto socket = rig.world.sockets[0];
    const std::uint16_t ours = id_of(socket->sent[0].data);
    const Bytes good = message(ours, 0x8180, qname("example.com"));
    Bytes two = good;
    two[5] = 2;
    Bytes other_type = message(ours, 0x8180, qname("example.com"), {}, 28);
    const std::vector<Datagram> wrong = {
        {kOther, 53, good},                                          // not the server
        {kServer, 54, good},                                         // not its port
        {kServer, 53, with_id(good, ours + 1)},                      // not our number
        {kServer, 53, message(ours, 0x0100, qname("example.com"))},  // not an answer
        {kServer, 53, message(ours, 0x8180, qname("example.org"))},  // not the question
        {kServer, 53, other_type},
        {kServer, 53, two},
        {kServer, 53, Bytes(good.begin(), good.end() - 1)},
        {kServer, 53, Bytes(good.begin(), good.begin() + 5)},
        {kServer, 53, {}},
    };
    for (const Datagram& d : wrong) {
        socket->coming.push_back(d);
        rig.tick();
        CHECK(rig.got.empty() && rig.udp.busy());
    }
    CHECK(rig.dropped("that no question fits") == wrong.size());
    // The server has changed since: the answer comes from the one that was asked.
    rig.world.server = kOther;
    socket->coming.push_back({kServer, 53, good});
    socket->coming.push_back({kServer, 53, good});  // and only once
    rig.tick();
    CHECK(rig.got.size() == 1);
}

TEST(router_names_timeouts) {
    Rig rig;
    CHECK(rig.ask(query(7, "example.com")));
    const auto socket = rig.world.sockets[0];
    const std::uint16_t ours = id_of(socket->sent[0].data);
    rig.tick(10 * kSecond - 1);
    CHECK(rig.udp.busy() && rig.drops.empty());
    rig.tick(1);
    CHECK(!rig.udp.busy() && socket->closed && rig.got.empty() && rig.dropped("got no answer") == 1);
    socket->coming.push_back({kServer, 53, message(ours, 0x8180, qname("example.com"))});
    rig.tick();
    CHECK(rig.got.empty());

    Rig full;
    for (unsigned i = 0; i < 64; i++)
        CHECK(full.ask(query(i, "example.com")));
    CHECK(full.drops.empty() && full.world.sockets[0]->sent.size() == 64);
    CHECK(full.ask(query(64, "example.com")));
    CHECK(full.world.sockets[0]->sent.size() == 64 && full.dropped("too many") == 1);
    // Numbers of ours are all different.
    std::vector<std::uint16_t> ids;
    for (const Datagram& d : full.world.sockets[0]->sent)
        ids.push_back(id_of(d.data));
    std::ranges::sort(ids);
    CHECK(std::ranges::adjacent_find(ids) == ids.end());
    // A few answers at each tick.
    for (const Datagram& d : full.world.sockets[0]->sent) {
        Bytes reply = d.data;
        reply[2] |= 0x80;
        full.world.sockets[0]->coming.push_back({kServer, 53, reply});
    }
    full.tick();
    CHECK(full.got.size() == 8);
}

Bytes noise(std::mt19937& random, std::size_t most) {
    Bytes out(random() % (most + 1));
    for (auto& b : out)
        b = static_cast<std::uint8_t>(random());
    return out;
}

TEST(router_udp_garbage) {
    std::mt19937 random(1);
    Rig rig;
    for (int i = 0; i < 20000; i++) {
        // Questions: noise, and a good one with bytes changed.
        Bytes m = i % 2 ? noise(random, 80) : query(random() & 0xFFFF, i % 4 ? "example.com" : "a.playstation.net");
        for (unsigned n = random() % 4; n && !m.empty(); n--)
            m[random() % m.size()] = static_cast<std::uint8_t>(random());
        rig.ask(m, static_cast<std::uint16_t>(random() % 4));
        rig.send(static_cast<std::uint16_t>(random() % 4), kFar + random() % 4, i % 8 ? 9 : 53, m);
        // Answers: noise, and one of ours sent back with bytes changed.
        for (const auto& socket : rig.world.sockets) {
            if (socket->closed)
                continue;
            Bytes back = socket->sent.empty() || random() % 4 == 0 ? noise(random, 80) : socket->sent.back().data;
            if (back.size() > 2)
                back[2] |= 0x80;
            if (random() % 2 && !back.empty())
                back[random() % back.size()] = static_cast<std::uint8_t>(random());
            socket->coming.push_back({random() % 2 ? kServer : kFar + random() % 4,
                                      static_cast<std::uint16_t>(random() % 2 ? 53 : 9), back});
        }
        rig.tick(random() % 100 * kMs);
        rig.got.clear();
        rig.drops.clear();
        rig.log.clear();
        if (i % 1000 == 999) {
            rig.udp.close_all();
            rig.world.sockets.clear();
        }
    }
    rig.tick(100 * kSecond);
    CHECK(!rig.udp.busy());
}

// The whole router with the made-up world: the parts are ticked by the machine's clock while they have something.
TEST(router_udp_through) {
    Scheduler scheduler;
    std::vector<Bytes> got;
    auto owned = std::make_unique<FakeOutside>();
    FakeOutside& world = *owned;
    Router router([](const std::string&) {}, {}, std::move(owned));
    router.on_frame = [&](ByteSpan f) { got.emplace_back(f.begin(), f.end()); };
    router.attached(scheduler, {[&] { return scheduler.now(); }, [] {}});
    const net::Mac me = {2, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    const auto send = [&](std::uint32_t to, std::uint16_t port, const Bytes& data) {
        net::Ipv4 ip;
        ip.protocol = net::kUdp;
        ip.from = kMe;
        ip.to = to;
        router.send(net::make_ethernet(Router::kGatewayMac, me, net::kTypeIpv4,
                                       net::make_ipv4(ip, net::make_udp({5000, port, data}, kMe, to))));
    };
    const auto payload = [&](std::uint32_t from) {
        CHECK(!got.empty());
        net::Ethernet eth;
        net::Ipv4 ip;
        net::Udp datagram;
        CHECK(net::read_ethernet(got.back(), eth) && net::read_ipv4(eth.payload, ip) && ip.from == from);
        CHECK(net::read_udp(ip.payload, ip.from, ip.to, datagram));
        return bytes_of(datagram.payload);
    };
    send(kFar, 9, {1, 2});
    CHECK(world.sockets.size() == 1);
    world.sockets[0]->coming.push_back({kFar, 9, {3}});
    scheduler.advance(2 * kMs);
    CHECK(payload(kFar) == Bytes{3});
    // Port 67 of somebody outside is a port like any other: only the router's own is for DHCP.
    send(kFar, 67, {4});
    CHECK(router.drops().empty() && world.sockets.size() == 1 && world.sockets[0]->sent.size() == 2);
    CHECK(world.sockets[0]->sent[1].address == kFar && world.sockets[0]->sent[1].port == 67 &&
          world.sockets[0]->sent[1].data == Bytes{4});
    send(kGw, 53, query(9, "example.com"));
    CHECK(world.sockets.size() == 2);
    Bytes reply = world.sockets[1]->sent.at(0).data;
    reply[2] |= 0x80;
    world.sockets[1]->coming.push_back({kServer, 53, reply});
    scheduler.advance(2 * kMs);
    CHECK(payload(kGw) == with_id(reply, 9));
    scheduler.advance(61 * kSecond);
    CHECK(world.sockets[0]->closed);
    // The ticks go on as long as the cable is in.
    CHECK(scheduler.until_next_event() <= kMs);
    router.detached();
    CHECK(scheduler.until_next_event() == UINT64_MAX);
}

// The sockets.

TEST(outside_refusal) {
    const std::vector<std::uint32_t> own = {0xC0A80132, 0x52000001, 0xA9FE0909};
    const auto is = [&](std::uint32_t address, const char* closed, const char* open) {
        CHECK(net::refusal_of(address, own, false) == closed);
        CHECK(net::refusal_of(address, own, true) == open);
    };
    const auto never = [&](std::uint32_t address, const char* why) { is(address, why, why); };
    const auto home = [&](std::uint32_t address) { is(address, "the home network", ""); };
    const auto may = [&](std::uint32_t address) { is(address, "", ""); };
    never(0x7F000001, "this PC");
    never(0x7F000000, "this PC");
    never(0x7FFFFFFF, "this PC");
    for (const std::uint32_t mine : own)
        never(mine, "this PC");
    never(0x00000000, "an address nothing is at");
    never(0x00FFFFFF, "an address nothing is at");
    never(0xA9FE0000, "a link-local address");
    never(0xA9FEFFFF, "a link-local address");
    never(0xE0000000, "multicast");
    never(0xEFFFFFFF, "multicast");
    never(0xF0000000, "a reserved or broadcast address");
    never(0xFFFFFFFF, "a reserved or broadcast address");
    never(0x0A560000, "the emulated network");
    never(0x0A560001, "the emulated network");
    never(0x0A5600FF, "the emulated network");
    home(0x0A000000);
    home(0x0AFFFFFF);
    home(0x0A560100);
    home(0x0A55FFFF);
    home(0xAC100000);
    home(0xAC1FFFFF);
    home(0xC0A80000);
    home(0xC0A8FFFF);
    home(0xC0A80131);
    home(0x64400000);
    home(0x647FFFFF);
    may(0x01000000);
    may(0x09FFFFFF);
    may(0x0B000000);
    may(0x7EFFFFFF);
    may(0x80000000);
    may(0xAC0FFFFF);
    may(0xAC200000);
    may(0xC0A7FFFF);
    may(0xC0A90000);
    may(0x643FFFFF);
    may(0x64800000);
    may(0xA9FDFFFF);
    may(0xA9FF0000);
    may(0xDFFFFFFF);
    may(kFar);
    may(0x08080808);
    may(0xC0000201);
    may(0xC6120001);
    CHECK(!net::may_send(kServer, 53, 0x01020304, true));
    CHECK(net::may_send(kServer, 53, kServer, true));
    CHECK(!net::may_send(kServer, 54, kServer, true));
    CHECK(!net::may_send(0, 53, 0, true));
    CHECK(net::may_send(kFar, 9, 0, false));
}

#ifdef _WIN32
using Fd = SOCKET;
constexpr Fd kNoFd = INVALID_SOCKET;
constexpr int kSendFlags = 0;
void close_fd(Fd s) { closesocket(s); }
bool was_reset() { return WSAGetLastError() == WSAECONNRESET; }
#else
using Fd = int;
constexpr Fd kNoFd = -1;
constexpr int kSendFlags = MSG_NOSIGNAL;  // a send after a reset is an error, and not the end of the program
void close_fd(Fd s) { ::close(s); }
bool was_reset() { return errno == ECONNRESET; }
#endif

void pause_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

template <typename F>
bool eventually(const F& f) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < end) {
        if (f())
            return true;
        pause_ms(1);
    }
    return false;
}

bool readable(Fd s, int ms) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval wait{ms / 1000, ms % 1000 * 1000};
    return select(static_cast<int>(s) + 1, &set, nullptr, nullptr, &wait) == 1;
}

sockaddr_in here(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(kHere);
    a.sin_port = htons(port);
    return a;
}

// A socket of this PC's own, at loopback. Winsock is started by whatever the test opens first.
struct Local {
    Fd s = kNoFd;
    std::uint16_t port = 0;
    Local() = default;
    Local(const Local&) = delete;
    Local& operator=(const Local&) = delete;
    Local(Local&& o) noexcept : s(o.s), port(o.port) { o.s = kNoFd; }
    Local& operator=(Local&& o) noexcept {
        std::swap(s, o.s);
        port = o.port;
        return *this;
    }
    ~Local() { close(); }
    void close() {
        if (s != kNoFd)
            close_fd(s);
        s = kNoFd;
    }
    // A Mac sends datagrams of 9216 bytes at most, unless told, and a signal for a send after a reset.
    void as_elsewhere([[maybe_unused]] int type) const {
#ifdef __APPLE__
        const int on = 1;
        const int whole = 65535;
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
        if (type == SOCK_DGRAM)
            setsockopt(s, SOL_SOCKET, SO_SNDBUF, &whole, sizeof whole);
#endif
    }
    static Local bound(int type) {
#ifdef _WIN32
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
#endif
        Local l;
        l.s = socket(AF_INET, type, 0);
        CHECK(l.s != kNoFd);
        l.as_elsewhere(type);
        sockaddr_in at = here(0);
        socklen_t size = sizeof at;
        CHECK(bind(l.s, reinterpret_cast<sockaddr*>(&at), size) == 0);
        CHECK(getsockname(l.s, reinterpret_cast<sockaddr*>(&at), &size) == 0);
        l.port = ntohs(at.sin_port);
        return l;
    }
    static Local listener() {
        Local l = bound(SOCK_STREAM);
        CHECK(listen(l.s, 4) == 0);
        return l;
    }
    Local accept_one() const {
        CHECK(readable(s, 10000));
        Local l;
        l.s = accept(s, nullptr, nullptr);
        CHECK(l.s != kNoFd);
        l.as_elsewhere(SOCK_STREAM);
        return l;
    }
    void write(const Bytes& data) const {
        CHECK(::send(s, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), kSendFlags) ==
              static_cast<int>(data.size()));
    }
    // -1: reset; -2: nothing came; else the number of bytes, 0 for an end in order.
    int read(Bytes& in, int ms = 10000) const {
        if (!readable(s, ms))
            return -2;
        char buffer[65536];
        const std::ptrdiff_t n = recv(s, buffer, sizeof buffer, 0);
        if (n < 0)
            return was_reset() ? -1 : -3;
        in.insert(in.end(), buffer, buffer + n);
        return static_cast<int>(n);
    }
    void end() const {
#ifdef _WIN32
        shutdown(s, SD_SEND);
#else
        shutdown(s, SHUT_WR);
#endif
    }
    void reset() {
        const linger now{1, 0};
        setsockopt(s, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&now), sizeof now);
        close();
    }
};

using Stream = Outside::Stream;
using State = Outside::Stream::State;

std::unique_ptr<Stream> connected(const Local& listener, Local& peer) {
    auto stream = net::open_stream(kHere, listener.port);
    CHECK(stream);
    CHECK(eventually([&] { return stream->state() != State::Connecting; }));
    CHECK(stream->state() == State::Open);
    peer = listener.accept_one();
    return stream;
}

TEST(outside_streams) {
    const auto outside = make_outside(false);  // starts the sockets
    const Local listener = Local::listener();
    Local peer;
    auto stream = connected(listener, peer);
    Bytes in = {42};
    CHECK(stream->receive(in, 100) == 0 && !stream->ended() && in == Bytes{42});  // does not wait
    CHECK(stream->send(Bytes{1, 2, 3}) == 3);
    Bytes there;
    CHECK(peer.read(there) == 3 && there == (Bytes{1, 2, 3}));
    peer.write({4, 5, 6, 7});
    CHECK(eventually([&] { return stream->receive(in, 2) == 2; }));
    CHECK(in == (Bytes{42, 4, 5}));
    CHECK(stream->receive(in, 0) == 0);
    CHECK(eventually([&] { return stream->receive(in, 100) == 2; }));
    CHECK(in == (Bytes{42, 4, 5, 6, 7}));
    // Our end of it: the other side sees it, and may still send.
    stream->finish_sending();
    stream->finish_sending();
    CHECK(stream->send(Bytes{9}) == 0);
    CHECK(peer.read(there) == 0);
    CHECK(stream->state() == State::Open);
    peer.write({8});
    peer.end();
    pause_ms(50);
    CHECK(!stream->ended());  // there is a byte to give out first
    CHECK(eventually([&] { return stream->receive(in, 100) == 1; }));
    CHECK(eventually([&] { return stream->ended(); }));
    CHECK(stream->state() == State::Open);
    CHECK(stream->receive(in, 100) == 0);
}

// Sends to a peer that does not read until the stream takes no more: some of it is then still on this side.
std::size_t fill(Stream& stream) {
    const Bytes block(1 << 20, 0x33);
    std::size_t taken = 0;
    for (int i = 0; i < 64; i++) {  // no call waits
        const std::size_t n = stream.send(block);
        taken += n;
        if (!n)
            break;
    }
    CHECK(taken > 0 && taken < 64 * block.size());
    return taken;
}

// What the peer then gets: the number of bytes, and whether an end in order came after them.
std::pair<std::size_t, bool> drain(const Local& peer) {
    Bytes all;
    int n;
    while ((n = peer.read(all)) > 0) {
    }
    return {all.size(), n == 0};
}

TEST(outside_closing) {
    const auto outside = make_outside(false);
    const Local listener = Local::listener();
    const int small = 4096;  // the peers take little before they read
    setsockopt(listener.s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&small), sizeof small);
    Local peer;
    // Both ways ended: destroyed, all that was taken still arrives, and the end after it.
    auto stream = connected(listener, peer);
    peer.end();
    CHECK(eventually([&] { return stream->ended(); }));
    std::size_t taken = fill(*stream);
    stream->finish_sending();
    stream.reset();
    CHECK(drain(peer) == std::pair(taken, true));
    // Only theirs ended: reset, and what was still here is gone. (With only ours ended Windows delivers it
    // all the same: docs/STANDINS.md.)
    stream = connected(listener, peer);
    peer.end();
    CHECK(eventually([&] { return stream->ended(); }));
    taken = fill(*stream);
    stream.reset();
    const auto got = drain(peer);
    CHECK(got.first < taken && !got.second);
}

TEST(outside_resets) {
    const auto outside = make_outside(false);
    const Local listener = Local::listener();
    Local peer;
    Bytes in;
    // Destroyed while open: reset.
    connected(listener, peer).reset();
    CHECK(peer.read(in) == -1);
    // Destroyed with one way ended: reset too.
    auto stream = connected(listener, peer);
    stream->finish_sending();
    CHECK(peer.read(in) == 0);
    stream.reset();
    // (The end has been read; a send finds the reset.)
    CHECK(eventually([&] { return ::send(peer.s, "x", 1, kSendFlags) < 0; }));
    stream = connected(listener, peer);
    peer.end();
    CHECK(eventually([&] { return stream->ended(); }));
    stream.reset();
    CHECK(peer.read(in) == -1);
    // Reset by the other side: lost.
    stream = connected(listener, peer);
    peer.reset();
    CHECK(eventually([&] { return stream->state() == State::Lost; }));
    CHECK(stream->receive(in, 10) == 0 && !stream->ended() && stream->send(Bytes{1}) == 0);
    stream->finish_sending();
    CHECK(stream->state() == State::Lost);
    // The same, found by receive and by send.
    stream = connected(listener, peer);
    peer.reset();
    pause_ms(50);
    CHECK(stream->receive(in, 10) == 0);
    CHECK(stream->state() == State::Lost);
    stream = connected(listener, peer);
    peer.reset();
    pause_ms(50);
    CHECK(stream->send(Bytes{1}) == 0);
    CHECK(stream->state() == State::Lost);
}

TEST(outside_connect) {
    const auto outside = make_outside(false);
    // Nobody listens: refused.
    Local closed = Local::bound(SOCK_STREAM);
#ifdef __APPLE__
    closed.close();  // a Mac answers nothing for a port that is taken and not listened to
#endif
    auto stream = net::open_stream(kHere, closed.port);
    Bytes in;
    CHECK(stream->send(Bytes{1}) == 0 && stream->receive(in, 10) == 0 && !stream->ended());
    CHECK(eventually([&] { return stream->state() != State::Connecting; }));
    CHECK(stream->state() == State::Refused);
    // What cannot be started is lost; Linux calls port 0 refused.
    stream = net::open_stream(kHere, 0);
    CHECK(stream && eventually([&] { return stream->state() != State::Connecting; }));
    CHECK(stream->state() == State::Lost || stream->state() == State::Refused);
    // An end asked for before it is open is said once it is.
    const Local listener = Local::listener();
    stream = net::open_stream(kHere, listener.port);
    stream->finish_sending();
    CHECK(eventually([&] { return stream->state() == State::Open; }));
    Local peer = listener.accept_one();
    CHECK(peer.read(in) == 0);
    // The one the program uses does not go to this PC, whatever it is asked.
    for (const bool lan : {false, true}) {
        const auto real = make_outside(lan);
        for (const std::uint32_t address : {kHere, 0u}) {
            auto refused = real->connect(address, listener.port);
            CHECK(refused && refused->state() == State::Lost);
        }
        CHECK(!readable(listener.s, 50));
        const Local server = Local::bound(SOCK_DGRAM);
        auto socket = real->datagrams();
        CHECK(socket && !socket->send(kHere, server.port, Bytes{1}));
        CHECK(!readable(server.s, 50));
        CHECK(real->refusal(kHere) == "this PC");
        CHECK(real->refusal(kFar).empty());
        // A home address is refused without `lan`; with it only if it is this PC's own.
        CHECK(lan || !real->refusal(0xC0A80101).empty());
        real->name_server();  // whatever this PC has; nothing is sent to it
    }
}

TEST(outside_datagrams) {
    const auto outside = make_outside(false);
    const Local server = Local::bound(SOCK_DGRAM);
    auto socket = net::open_datagrams();
    CHECK(socket);
    std::uint32_t from = 0;
    std::uint16_t port = 0;
    Bytes data;
    CHECK(!socket->receive(from, port, data));  // nothing sent yet, and no waiting
    CHECK(socket->send(kHere, server.port, Bytes{1, 2, 3}));
    CHECK(readable(server.s, 10000));
    char buffer[70000];
    sockaddr_in back{};
    socklen_t size = sizeof back;
    CHECK(recvfrom(server.s, buffer, sizeof buffer, 0, reinterpret_cast<sockaddr*>(&back), &size) == 3);
    CHECK(!socket->receive(from, port, data));
    const auto answer = [&](const Bytes& reply) {
        CHECK(sendto(server.s, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0,
                     reinterpret_cast<const sockaddr*>(&back), sizeof back) == static_cast<int>(reply.size()));
    };
    answer({4, 5});
    CHECK(eventually([&] { return socket->receive(from, port, data); }));
    CHECK(from == kHere && port == server.port && data == (Bytes{4, 5}));
    answer({});
    CHECK(eventually([&] { return socket->receive(from, port, data); }) && data.empty());
    const Bytes big(60000, 0x77);
    answer(big);
    CHECK(eventually([&] { return socket->receive(from, port, data); }) && data == big);
    CHECK(socket->send(kHere, server.port, {}));
    CHECK(socket->send(kHere, server.port, big));
    CHECK(!socket->send(kHere, server.port, Bytes(70000)));
    // A port where nobody is answers with ICMP. That must not get in the way of what comes after.
    std::uint16_t nobody;
    {
        const Local gone = Local::bound(SOCK_DGRAM);
        nobody = gone.port;
    }
    CHECK(socket->send(kHere, nobody, Bytes{1}));
    pause_ms(100);
    answer({6});
    pause_ms(100);
    CHECK(socket->receive(from, port, data) && data == Bytes{6});
}

}  // namespace

}  // namespace vitaemu

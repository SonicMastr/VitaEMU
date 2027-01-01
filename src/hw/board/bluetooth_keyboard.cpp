#include "hw/board/bluetooth_keyboard.h"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

namespace vitaemu {

namespace {

constexpr unsigned kSdp = 1, kControl = 0x11, kInterrupt = 0x13;  // services
constexpr std::size_t kMostAtOnce = 600;                          // of an answer of SDP's

unsigned le(ByteSpan data, std::size_t at) { return data[at] | data[at + 1] << 8; }
unsigned be(ByteSpan data, std::size_t at) { return data[at] << 8 | data[at + 1]; }
std::uint8_t low(std::size_t value) { return static_cast<std::uint8_t>(value); }
std::uint8_t high(std::size_t value) { return static_cast<std::uint8_t>(value >> 8); }

// Keys as report 1: which of shift and the like, a byte of nothing, six keys; and the lamps the other way
const Bytes kReports = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29,
                        0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01,
                        0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29,
                        0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06, 0x75, 0x08,
                        0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0};

// SDP's elements
Bytes u8(unsigned value) { return {0x08, low(value)}; }
Bytes u16(unsigned value) { return {0x09, high(value), low(value)}; }
Bytes u32(unsigned value) { return {0x0A, low(value >> 24), low(value >> 16), high(value), low(value)}; }
Bytes uuid(unsigned value) { return {0x19, high(value), low(value)}; }
Bytes yes(bool value) { return {0x28, low(value)}; }
Bytes text(ByteSpan value) {
    Bytes out{0x25, low(value.size())};
    out.insert(out.end(), value.begin(), value.end());
    return out;
}
Bytes list(std::initializer_list<Bytes> parts) {
    Bytes body;
    for (const Bytes& part : parts)
        body.insert(body.end(), part.begin(), part.end());
    Bytes out = body.size() < 0x100 ? Bytes{0x35, low(body.size())} : Bytes{0x36, high(body.size()), low(body.size())};
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

struct Record {
    std::vector<unsigned> about;  // what it is found by
    std::vector<std::pair<unsigned, Bytes>> attributes;
};

const std::vector<Record>& records() {
    static const std::vector<Record> all = {
        {{0x0011, 0x0100, 0x1002, 0x1124},
         {{0x0000, u32(0x10000)},
          {0x0001, list({uuid(0x1124)})},
          {0x0004, list({list({uuid(0x0100), u16(kControl)}), list({uuid(0x0011)})})},
          {0x0005, list({uuid(0x1002)})},
          {0x0006, list({u16(0x656E), u16(0x006A), u16(0x0100)})},
          {0x0009, list({list({uuid(0x1124), u16(0x0100)})})},
          {0x000D, list({list({list({uuid(0x0100), u16(kInterrupt)}), list({uuid(0x0011)})})})},
          {0x0100, text(Bytes(BluetoothKeyboard::kName.begin(), BluetoothKeyboard::kName.end()))},
          {0x0200, u16(0x0100)},
          {0x0201, u16(0x0111)},
          {0x0202, u8(0x40)},  // a keyboard
          {0x0203, u8(0x21)},  // of the United States
          {0x0204, yes(true)},
          {0x0205, yes(true)},  // it calls by itself
          {0x0206, list({list({u8(0x22), text(kReports)})})},
          {0x0207, list({list({u16(0x0409), u16(0x0100)})})},
          {0x020B, u16(0x0100)},
          {0x020C, u16(0x0C80)},
          {0x020D, yes(false)},
          {0x020E, yes(true)}}},
        {{0x1002, 0x1200},
         {{0x0000, u32(0x10001)},
          {0x0001, list({uuid(0x1200)})},
          {0x0005, list({uuid(0x1002)})},
          {0x0009, list({list({uuid(0x1200), u16(0x0100)})})},
          {0x0200, u16(0x0103)},
          {0x0201, u16(0xFFFF)},  // nobody's
          {0x0202, u16(0x0001)},
          {0x0203, u16(0x0100)},
          {0x0204, yes(true)},
          {0x0205, u16(0x0001)}}}};
    return all;
}

// One element at the beginning of `data`, which goes on after it. The kind, and what it holds.
std::optional<std::pair<unsigned, ByteSpan>> element(ByteSpan& data) {
    if (data.empty())
        return std::nullopt;
    const unsigned kind = data[0] >> 3;
    const unsigned how = data[0] & 7;
    std::size_t head = 1;
    std::size_t size = std::size_t{1} << how;
    if (how >= 5) {
        head += std::size_t{1} << (how - 5);
        if (how == 7 || data.size() < head)
            return std::nullopt;
        size = how == 5 ? data[1] : be(data, 1);
    }
    if (data.size() < head + size)
        return std::nullopt;
    const ByteSpan body = data.subspan(head, size);
    data = data.subspan(head + size);
    return std::pair{kind, body};
}

}  // namespace

void BluetoothKeyboard::linked(bool up, bool calls) {
    channels_.clear();
    calls_ = calls;
    told_ = {};
    if (up && calls)
        call(kControl);
}

bool BluetoothKeyboard::ready() const {
    const Channel* c = of(kInterrupt);
    return c && c->open();
}

BluetoothKeyboard::Channel* BluetoothKeyboard::own(unsigned id) {
    const auto it = std::ranges::find(channels_, id, &Channel::own);
    return it == channels_.end() ? nullptr : &*it;
}
const BluetoothKeyboard::Channel* BluetoothKeyboard::of(unsigned service) const {
    const auto it = std::ranges::find(channels_, service, &Channel::service);
    return it == channels_.end() ? nullptr : &*it;
}

void BluetoothKeyboard::send(unsigned channel, const Bytes& data) {
    Bytes out{low(data.size()), high(data.size()), low(channel), high(channel)};
    out.insert(out.end(), data.begin(), data.end());
    if (on_send)
        on_send(std::move(out));
}

void BluetoothKeyboard::signal(std::uint8_t code, std::uint8_t number, const Bytes& body) {
    Bytes out{code, number, low(body.size()), high(body.size())};
    out.insert(out.end(), body.begin(), body.end());
    send(1, out);
}

void BluetoothKeyboard::call(unsigned service) {
    channels_.push_back({service, next_, 0, false, false});
    signal(2, number_++, {low(service), high(service), low(next_), high(next_)});
    next_++;
}

void BluetoothKeyboard::configure(const Channel& channel) {
    signal(4, number_++, {low(channel.theirs), high(channel.theirs), 0, 0});  // it wishes for nothing
}

void BluetoothKeyboard::take(ByteSpan packet) {
    if (packet.size() < 4 || le(packet, 0) + std::size_t{4} > packet.size())
        return;
    const ByteSpan data = packet.subspan(4, le(packet, 0));
    if (le(packet, 2) == 1) {
        signals(data);
    } else if (const Channel* c = own(le(packet, 2)); c && !data.empty()) {
        if (c->service == kSdp) {
            describe(*c, data);
        } else if (c->service == kControl) {
            control(*c, data);
        }
        // On the other there are only the lamps, which nobody sees.
    }
}

void BluetoothKeyboard::signals(ByteSpan data) {
    while (data.size() >= 4 && data.size() >= le(data, 2) + std::size_t{4}) {
        const std::uint8_t code = data[0];
        const std::uint8_t number = data[1];
        const ByteSpan body = data.subspan(4, le(data, 2));
        data = data.subspan(4 + body.size());
        if (code == 2 && body.size() >= 4) {  // a channel, please
            const unsigned service = le(body, 0);
            const bool known = service == kSdp || service == kControl || service == kInterrupt;
            const unsigned id = known ? next_++ : 0;
            signal(3, number, {low(id), high(id), body[2], body[3], low(known ? 0 : 2), 0, 0, 0});
            if (known) {
                channels_.push_back({service, id, le(body, 2), false, false});
                configure(channels_.back());
            }
        } else if (code == 3 && body.size() >= 8) {
            Channel* const c = own(le(body, 2));
            if (c && le(body, 4) == 0) {
                c->theirs = le(body, 0);
                configure(*c);
            } else if (c && le(body, 4) != 1) {  // 1: in a while
                std::erase_if(channels_, [&](const Channel& other) { return other.own == le(body, 2); });
            }
        } else if (code == 4 && body.size() >= 4) {
            if (Channel* const c = own(le(body, 0))) {
                signal(5, number, {low(c->theirs), high(c->theirs), 0, 0, 0, 0});
                c->heard = true;
            }
        } else if (code == 5 && body.size() >= 6) {
            if (Channel* const c = own(le(body, 0)))
                c->agreed = true;
        } else if (code == 6 && body.size() >= 4) {
            signal(7, number, Bytes(body.begin(), body.begin() + 4));
            std::erase_if(channels_, [&](const Channel& c) { return c.own == le(body, 0); });
        } else if (code == 8) {
            signal(9, number, Bytes(body.begin(), body.end()));
        } else if (code == 10 && body.size() >= 2) {
            signal(11, number, {body[0], body[1], 1, 0});  // it has none of that
        }
        if (const Channel* c = of(kControl); calls_ && c && c->open() && !of(kInterrupt))
            call(kInterrupt);
        report();
    }
}

void BluetoothKeyboard::describe(const Channel& channel, ByteSpan question) {
    if (question.size() < 5)
        return;
    const std::uint8_t kind = question[0];
    ByteSpan rest = question.subspan(5);
    const auto answer = [&](std::uint8_t what, const Bytes& body) {
        Bytes out{what, question[1], question[2], high(body.size()), low(body.size())};
        out.insert(out.end(), body.begin(), body.end());
        send(channel.theirs, out);
    };
    const auto wrong = [&] { answer(1, {0, 3}); };
    // Which records: those that have every one of the question's
    std::vector<const Record*> found;
    if (kind == 2 || kind == 6) {
        const auto pattern = element(rest);
        if (!pattern || pattern->first != 6) {
            wrong();
            return;
        }
        std::vector<unsigned> asked;
        for (ByteSpan each = pattern->second; const auto one = element(each);) {
            if (one->first == 3 && one->second.size() >= 2)  // a long one has the short one in its first four bytes
                asked.push_back(be(one->second, one->second.size() == 2 ? 0 : 2));
        }
        for (const Record& record : records()) {
            if (std::ranges::all_of(asked, [&](unsigned id) { return std::ranges::count(record.about, id) != 0; }))
                found.push_back(&record);
        }
    } else if (kind == 4 && rest.size() >= 4) {
        const unsigned handle = be(rest, 0) << 16 | be(rest, 2);
        rest = rest.subspan(4);
        if (handle - 0x10000 >= records().size()) {
            answer(1, {0, 2});
            return;
        }
        found.push_back(&records()[handle - 0x10000]);
    } else {
        wrong();
        return;
    }
    if (rest.size() < 2) {
        wrong();
        return;
    }
    const std::size_t most = std::min<std::size_t>(be(rest, 0), kMostAtOnce);
    rest = rest.subspan(2);
    if (kind == 2) {
        Bytes body{0, low(found.size()), 0, low(found.size())};
        for (const Record* record : found) {
            const ByteSpan handle = ByteSpan(record->attributes[0].second).subspan(1);
            body.insert(body.end(), handle.begin(), handle.end());
        }
        body.push_back(0);
        answer(3, body);
        return;
    }
    const auto wanted = element(rest);
    if (!wanted || wanted->first != 6 || !most) {
        wrong();
        return;
    }
    std::vector<std::pair<unsigned, unsigned>> ranges;
    for (ByteSpan each = wanted->second; const auto one = element(each);) {
        if (one->second.size() == 2) {
            ranges.emplace_back(be(one->second, 0), be(one->second, 0));
        } else if (one->second.size() == 4) {
            ranges.emplace_back(be(one->second, 0), be(one->second, 2));
        }
    }
    Bytes all;
    for (const Record* record : found) {
        Bytes body;
        for (const auto& [id, value] : record->attributes) {
            if (std::ranges::any_of(ranges, [&](const auto& r) { return id >= r.first && id <= r.second; })) {
                const Bytes name = u16(id);
                body.insert(body.end(), name.begin(), name.end());
                body.insert(body.end(), value.begin(), value.end());
            }
        }
        // As list() does; that of one record asked for by its number is the answer itself
        Bytes head{0x36, high(body.size()), low(body.size())};
        all.insert(all.end(), head.begin(), head.end());
        all.insert(all.end(), body.begin(), body.end());
    }
    if (kind == 6) {
        const Bytes head{0x36, high(all.size()), low(all.size())};
        all.insert(all.begin(), head.begin(), head.end());
    }
    // In parts: the question says where the last one ended
    const std::size_t from = rest.size() >= 3 && rest[0] == 2 ? be(rest, 1) : 0;
    if (from > all.size()) {
        answer(1, {0, 5});
        return;
    }
    const std::size_t size = std::min(most, all.size() - from);
    Bytes body{high(size), low(size)};
    body.insert(body.end(), all.begin() + static_cast<std::ptrdiff_t>(from),
                all.begin() + static_cast<std::ptrdiff_t>(from + size));
    if (from + size < all.size()) {
        body.insert(body.end(), {2, high(from + size), low(from + size)});
    } else {
        body.push_back(0);
    }
    answer(kind + 1, body);
}

void BluetoothKeyboard::control(const Channel& channel, ByteSpan data) {
    switch (data[0] >> 4) {
    case 1: break;  // the console lets go of it, and closes the channels itself
    case 4:
        send(channel.theirs, {0xA1, 1, told_.held, 0, told_.down[0], told_.down[1], told_.down[2], told_.down[3],
                              told_.down[4], told_.down[5]});
        break;
    case 6: send(channel.theirs, {0xA0, 1}); break;  // as in the description, not the simple way
    case 8: send(channel.theirs, {0xA0, 0}); break;  // it tells of changes only
    case 5:                                          // the lamps
    case 7:
    case 9: send(channel.theirs, {0}); break;
    default: send(channel.theirs, {3}); break;  // it cannot
    }
}

void BluetoothKeyboard::set_keys(const Controls::Keys& keys) {
    keys_ = keys;
    report();
}

void BluetoothKeyboard::report() {
    if (!ready() || keys_ == told_)
        return;
    told_ = keys_;
    send(of(kInterrupt)->theirs, {0xA1, 1, keys_.held, 0, keys_.down[0], keys_.down[1], keys_.down[2], keys_.down[3],
                                  keys_.down[4], keys_.down[5]});
}

}  // namespace vitaemu

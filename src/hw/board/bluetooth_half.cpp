#include "hw/board/bluetooth_half.h"

#include <algorithm>
#include <utility>

#include "common/numbers.h"

namespace vitaemu {

namespace {

constexpr std::uint8_t kCommand = 1, kData = 2, kEvent = 4, kMakers = 0xFE;  // what a packet is
constexpr Picoseconds kInquiryUnit = 1'280'000'000'000, kFound = 300'000'000'000;
constexpr unsigned kLink = 0x0001;           // the one link's number
constexpr unsigned kKeyboardClock = 0x1234;  // made up; nobody hops here
constexpr std::uint8_t kNobody = 0x04, kUnknownLink = 0x02, kKeptFrom = 0x13;

}  // namespace

BluetoothHalf::BluetoothHalf(Diagnostics& diag, Scheduler& scheduler, const Mac& mac)
    : diag_(diag), scheduler_(scheduler), mac_(mac) {}

void BluetoothHalf::reset() {
    inquiry_++;
    scans_ = 0;
    linked_ = calling_ = false;
    packet_.clear();
    if (keyboard_)
        keyboard_->linked(false);
}

void BluetoothHalf::add_keyboard() {
    keyboard_ = std::make_unique<BluetoothKeyboard>();
    keyboard_->on_send = [this](Bytes packet) {
        Bytes out{0,
                  0,
                  0,
                  kData,
                  kLink & 0xFF,
                  0x20 | kLink >> 8,
                  static_cast<std::uint8_t>(packet.size()),
                  static_cast<std::uint8_t>(packet.size() >> 8)};
        out.insert(out.end(), packet.begin(), packet.end());
        out[0] = static_cast<std::uint8_t>(out.size());
        out[1] = static_cast<std::uint8_t>(out.size() >> 8);
        on_say(std::move(out));
    };
}

void BluetoothHalf::set_keys(const Controls::Keys& keys) {
    if (!keyboard_)
        return;
    keyboard_->set_keys(keys);
    // One that is paired calls the console when a key is pressed
    if (keys != Controls::Keys{} && !linked_ && !calling_ && scans_ & 2) {
        calling_ = true;
        const auto& a = BluetoothKeyboard::kAddress;
        constexpr unsigned c = BluetoothKeyboard::kClass;
        event(0x04, {a[5], a[4], a[3], a[2], a[1], a[0], c & 0xFF, c >> 8 & 0xFF, c >> 16, 1});
    }
}

void BluetoothHalf::take(ByteSpan data) {
    if (data.size() >= 7 && (data[3] == kCommand || data[3] == kMakers)) {
        command(data);
    } else if (data.size() >= 8 && data[3] == kData) {
        this->data(data.subspan(4));
    }
}

void BluetoothHalf::event(std::uint8_t kind, std::initializer_list<unsigned> head, const Bytes& rest, bool makers) {
    Bytes out{0, 0, 0, makers ? kMakers : kEvent, kind, static_cast<std::uint8_t>(head.size() + rest.size())};
    for (const unsigned byte : head)
        out.push_back(static_cast<std::uint8_t>(byte));
    out.insert(out.end(), rest.begin(), rest.end());
    out[0] = static_cast<std::uint8_t>(out.size());
    out[1] = static_cast<std::uint8_t>(out.size() >> 8);
    on_say(std::move(out));
}

void BluetoothHalf::begun(ByteSpan command, std::uint8_t result) { event(0x0F, {result, 1, command[4], command[5]}); }

bool BluetoothHalf::of_keyboard(ByteSpan command) const {
    return keyboard_ && command.size() >= 13 &&
           std::equal(command.begin() + 7, command.begin() + 13, BluetoothKeyboard::kAddress.rbegin());
}

void BluetoothHalf::link(bool up, bool calls) {
    linked_ = up;
    calling_ = false;
    packet_.clear();
    keyboard_->linked(up, calls);
}

void BluetoothHalf::data(ByteSpan data) {
    const unsigned head = data[0] | data[1] << 8;
    const std::size_t size = data[2] | data[3] << 8;
    if (!linked_ || (head & 0xFFF) != kLink || size + 4 > data.size())
        return;
    if ((head >> 12 & 3) != 1)
        packet_.clear();  // a new one begins
    packet_.insert(packet_.end(), data.begin() + 4, data.begin() + 4 + static_cast<std::ptrdiff_t>(size));
    event(0x13, {1, kLink & 0xFF, kLink >> 8, 1, 0});  // there is room for another
    if (packet_.size() >= 4 && packet_.size() >= (packet_[0] | packet_[1] << 8) + std::size_t{4})
        keyboard_->take(std::exchange(packet_, {}));
}

void BluetoothHalf::command(ByteSpan data) {
    const unsigned id = data[4] | data[5] << 8;
    const auto done = [&](const Bytes& rest = {}) { event(0x0E, {1, data[4], data[5], 0}, rest); };
    // The kernel goes on with the maker's event, but sends its next command only after the standard one.
    const auto makers = [&](std::initializer_list<unsigned> body) {
        done();
        event(0xFF, body, {}, true);
    };
    const unsigned first = data.size() > 7 ? data[7] : 0;
    const Bytes address(BluetoothKeyboard::kAddress.rbegin(), BluetoothKeyboard::kAddress.rend());
    // About the one link: its number after the result
    const auto about_link = [&](std::uint8_t kind, const Bytes& rest = {}) {
        begun(data, linked_ ? 0 : kUnknownLink);
        if (linked_)
            event(kind, {0, kLink & 0xFF, kLink >> 8}, rest);
    };
    const auto done_link = [&](const Bytes& rest = {}) {
        event(0x0E, {1, data[4], data[5], linked_ ? 0u : kUnknownLink, kLink & 0xFF, kLink >> 8}, rest);
    };
    const auto named = [&](Bytes rest = {}) {  // an answer that names it again
        rest.insert(rest.begin(), address.begin(), address.end());
        done(rest);
    };
    switch (id) {
    case 0x0401: {  // who is there? For as many times 1.28 s
        begun(data);
        const unsigned length = data.size() > 10 ? data[10] : 0;
        const unsigned now = ++inquiry_;
        if (keyboard_ && !linked_) {
            scheduler_.schedule(std::min<Picoseconds>(kFound, length * kInquiryUnit),
                                [this, now, address = Bytes(address)] {
                                    constexpr unsigned c = BluetoothKeyboard::kClass;
                                    Bytes rest = address;
                                    rest.insert(rest.end(), {1, 0, 0, c & 0xFF, c >> 8 & 0xFF, c >> 16,
                                                             kKeyboardClock & 0xFF, kKeyboardClock >> 8});
                                    if (now == inquiry_)
                                        event(0x02, {1}, rest);
                                });
        }
        scheduler_.schedule(length * kInquiryUnit, [this, now] {
            if (now == inquiry_)
                event(0x01, {0});
        });
        if (on_alarm_set)
            on_alarm_set();
        break;
    }
    case 0x0402:  // enough
        inquiry_++;
        done();
        break;
    case 0x0405:  // a link
        begun(data);
        if (of_keyboard(data)) {
            link(true);
            Bytes rest = address;
            rest.insert(rest.end(), {1, 0});
            event(0x03, {0, kLink & 0xFF, kLink >> 8}, rest);
        } else {
            Bytes rest(data.begin() + 7, data.begin() + 13);
            rest.insert(rest.end(), {1, 0});
            event(0x03, {kNobody, 0, 0}, rest);
        }
        break;
    case 0x0406:  // no longer
        begun(data, linked_ ? 0 : kUnknownLink);
        if (std::exchange(linked_, false)) {
            link(false);
            event(0x05, {0, kLink & 0xFF, kLink >> 8, 0x16});  // the console's own wish
        }
        break;
    case 0x0409: {  // the keyboard may come in; and who leads
        begun(data);
        Bytes rest = address;
        rest.insert(rest.end(), {1, 0});
        if (data.size() > 13 && data[13] == 0) {
            Bytes leads = address;
            leads.push_back(0);
            event(0x12, {0}, leads);
        }
        linked_ = true;
        event(0x03, {0, kLink & 0xFF, kLink >> 8}, rest);
        link(true, true);
        break;
    }
    case 0x040A: {  // or not
        begun(data);
        Bytes rest = address;
        rest.insert(rest.end(), {1, 0});
        event(0x03, {data.size() > 13 ? data[13] : kKeptFrom, 0, 0}, rest);
        calling_ = false;
        break;
    }
    case 0x040B:  // the key of an earlier pairing: the keyboard takes any
        named();
        event(0x06, {0, kLink & 0xFF, kLink >> 8});
        break;
    case 0x040C:  // there is none
        named();
        event(0x16, {}, address);
        break;
    case 0x040D: {  // the number to be typed on the keyboard, which knows it
        named();
        Bytes rest = address;
        for (unsigned n = 0; n < 16; n++)
            rest.push_back(static_cast<std::uint8_t>(0x56 + 13 * n));  // the pairing's key: made up
        rest.push_back(0);
        event(0x18, {}, rest);
        event(0x06, {0, kLink & 0xFF, kLink >> 8});
        break;
    }
    case 0x040E:  // no number
        named();
        event(0x06, {0x06, kLink & 0xFF, kLink >> 8});
        break;
    case 0x040F: about_link(0x1D, {data[9], data[10]}); break;  // kinds of packets
    case 0x0411:                                                // who are you?
        begun(data, linked_ ? 0 : kUnknownLink);
        if (linked_)
            event(0x17, {}, address);
        break;
    case 0x0413: about_link(0x08, {data[9]}); break;  // nobody else may listen
    case 0x0419:                                      // a name
        begun(data);
        if (of_keyboard(data)) {
            Bytes rest = address;
            rest.insert(rest.end(), BluetoothKeyboard::kName.begin(), BluetoothKeyboard::kName.end());
            rest.resize(6 + 248);
            event(0x07, {0}, rest);
        } else {
            Bytes rest(data.begin() + 7, data.begin() + 13);
            rest.resize(6 + 248);
            event(0x07, {kNobody}, rest);
        }
        break;
    case 0x041A: named(); break;                                  // no longer
    case 0x041B: about_link(0x0B, Bytes(8)); break;               // what the keyboard's radio can do
    case 0x041D: about_link(0x0C, {4, 0xFF, 0xFF, 0, 0}); break;  // its version: 2.1, of nobody
    case 0x041F: about_link(0x1C, {kKeyboardClock & 0xFF, kKeyboardClock >> 8}); break;
    case 0xFC2B: done({data[7], data[8]}); break;  // something about a link, which the answer names again
    case 0x0C37:                                   // when to take it for gone
    case 0x080D: done_link(); break;               // whether it may rest
    case 0x0803: about_link(0x14, {2, data[9], data[10]}); break;  // it rests, and says at once what there is
    case 0x0804: about_link(0x14, {0, 0, 0}); break;
    case 0x1009: done(Bytes(mac_.rbegin(), mac_.rend())); break;  // its address, from the last byte
    case 0x1003: done(Bytes(8)); break;                           // what it can do: nothing beyond the least
    case 0x1004: done(Bytes(10)); break;
    case 0x1005: done({0xFD, 0x03, 0x40, 7, 0, 6, 0}); break;  // its buffers: 7 of 1021 bytes, 6 of 64
    case 0xFC5B:                                               // begin
    case 0xFC23: makers({id & 0xFF, first, 0}); break;         // sleep by itself
    case 0xFC5A:
        makers({0x5A, 0});
        break;  // the console sleeps
    // Settings
    case 0x0C1A:  // whether it can be found, and called
        scans_ = static_cast<std::uint8_t>(first);
        done();
        break;
    case 0x0C01:  // events to tell of
    case 0x0C05:  // whom to let in
    case 0x0C12:  // forget a key
    case 0x0C13:  // its name
    case 0x0C16:  // how long to wait for the other side
    case 0x0C18:
    case 0x0C1C:  // how often it listens
    case 0x0C1E:
    case 0x0C24:  // what kind of device it is
    case 0x0C43:
    case 0x0C45:
    case 0x0C47:
    case 0x080F:
    case 0xFC06:
    case 0xFC1E:  // of a link: how loud, it seems
    case 0xFC24:  // of a link too
    case 0xFC59:  // how to wake the console
    case 0xFC69: done(); break;
    default: diag_.stop("wifi chip", "Bluetooth command " + hex_number(id) + " is not modelled");
    }
}

}  // namespace vitaemu

#include "hw/board/wifi_chip.h"

#include <algorithm>
#include <format>
#include <string_view>
#include <utility>

#include "crypto/crypto.h"

#include "common/numbers.h"

// The text is only made when somebody reads it.
#define NOTE(text)                                                      \
    do {                                                                \
        if (diag_.wants(Channel::Emmc))                                 \
            diag_.event(Channel::Emmc, std::string("wifi: ") + (text)); \
    } while (false)

namespace vitaemu {

namespace {
// The card's own registers
constexpr unsigned kEnable = 0x02, kReady = 0x03, kInterrupts = 0x04, kPending = 0x05, kAbort = 0x06;
constexpr std::uint32_t kCis = 0x1000, kCisSize = 0x100;  // of each function
// Those of a function
constexpr unsigned kAskMask = 0x02, kAsks = 0x03, kLoadLength = 0x40, kCardStatus = 0x30, kScratch = 0x60,
                   kPortAt = 0x78;
constexpr std::uint32_t kSeveral = 0x1000;  // in a port's address
constexpr std::size_t kBlock = 256;
constexpr unsigned kCanRead = 0x04, kCanWrite = 0x06, kLength = 0x08;  // a bit and a length for each port
constexpr unsigned kBluetoothLength = 0x62;                            // of the other half: shifted by what 0x63 has, 0
constexpr std::uint8_t kSent = 0x01, kTaken = 0x02;                    // in kAsks
constexpr Picoseconds kThinks = 200'000'000;                           // before it answers: made up
constexpr Picoseconds kPasses = 50'000'000;                            // a frame: made up too
// The access point, which there is not
constexpr std::array<std::uint8_t, 6> kAccessPoint{0x02, 0x56, 0x49, 0x54, 0x41, 0x01};
constexpr std::string_view kName = "VitaEMU";
constexpr std::uint8_t kChannel = 6;
constexpr std::array<std::uint8_t, 16> kRates{1,    8,    0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12,
                                              0x18, 0x24, 50,   4,    0x30, 0x48, 0x60, 0x6C};
constexpr unsigned kCiphers = 0x30, kMasterKey = 0x0144;  // elements
constexpr std::uint8_t kCannot = 2;                       // an order's result
constexpr Picoseconds kInquiryUnit = 1'280'000'000'000;
constexpr std::uint8_t kSleeps = 0x0B, kSentAway = 0x08, kLetIn = 0x2B;  // events
constexpr std::uint8_t kLoadReady = 0x01, kIoReady = 0x08;
constexpr std::uint16_t kRuns = 0xFEDC;
constexpr std::uint32_t kHeader = 16, kMostAtOnce = 2048;

Bytes cis(unsigned function) {
    Bytes out;
    const auto put = [&](std::uint8_t kind, std::initializer_list<int> body) {
        out.push_back(kind);
        out.push_back(static_cast<std::uint8_t>(body.size()));
        for (const int b : body)
            out.push_back(static_cast<std::uint8_t>(b));
    };
    const int product = 0x18 + static_cast<int>(function);  // 0x9119 Wi-Fi, 0x911A Bluetooth
    put(0x20, {0xDF, 0x02, product, 0x91});
    put(0x21, {0x0C, 0x00});
    if (!function) {
        put(0x22, {0x00, 0x00, 0x02, 0x32});
    } else {
        Bytes body(42);
        body[0] = 1;
        body[1] = 1;
        body[13] = 2;  // blocks of up to 512 bytes
        out.push_back(0x22);
        out.push_back(42);
        out.insert(out.end(), body.begin(), body.end());
    }
    out.push_back(0xFF);
    out.resize(kCisSize, 0xFF);
    return out;
}

// What an element holds, of those that begin at `at`: two bytes of kind and two of length before each. None: nothing
ByteSpan element(ByteSpan all, std::size_t at, unsigned kind) {
    while (at + 4 <= all.size()) {
        const std::size_t size = all[at + 2] | all[at + 3] << 8;
        if (at + 4 + size > all.size())
            break;
        if ((all[at] | all[at + 1] << 8) == kind)
            return all.subspan(at + 4, size);
        at += 4 + size;
    }
    return {};
}

// WPA2's of a password for this network: PBKDF2 with HMAC-SHA1, 4096 rounds, 32 bytes
Bytes master_key(const std::string& password) {
    const Bytes key(password.begin(), password.end());
    const HashState begun = hmac_begin(HashKind::Sha1, key);
    Bytes out;
    for (std::uint8_t block = 1; block <= 2; block++) {
        Bytes last(kName.begin(), kName.end());
        last.insert(last.end(), {0, 0, 0, block});
        Bytes sum(20);
        for (unsigned round = 0; round < 4096; round++) {
            last = hmac_end(HashKind::Sha1, begun, key, last);
            for (std::size_t at = 0; at < sum.size(); at++)
                sum[at] ^= last[at];
        }
        out.insert(out.end(), sum.begin(), sum.end());
    }
    out.resize(32);
    return out;
}

std::string words(ByteSpan data, std::size_t most) {
    std::string text;
    for (std::size_t n = 0; n < std::min(data.size(), most); n++)
        text += std::format("{:02x}{}", data[n], n % 4 == 3 ? " " : "");
    return text;
}
}  // namespace

WifiChip::WifiChip(Diagnostics& diag, Scheduler& scheduler, const Mac& mac, NetLink* network, NetLink::Turn turn,
                   const std::string& password)
    : diag_(diag), scheduler_(scheduler), mac_(mac), network_(network), turn_(std::move(turn)) {
    if (!password.empty())
        master_ = master_key(password);
    reset();
}

void WifiChip::leave() {
    if (std::exchange(joined_, false)) {
        network_->on_frame = nullptr;
        network_->detached();
    }
}

void WifiChip::reset() {
    common_.fill(0);
    common_[0x00] = 0x32;  // SDIO 2.0
    common_[0x01] = 0x02;
    common_[0x08] = 0x13;  // reads while it writes, many blocks at once, and asks between them
    common_[0x13] = 0x01;  // high speed
    common_[0x0A] = kCis >> 8;
    for (auto& regs : regs_)
        regs.fill(0);
    auto& wifi = regs_[1];
    wifi[kCardStatus] = kIoReady | kLoadReady;
    wifi[kLoadLength] = kHeader;
    for (unsigned f = 1; f < kFunctions; f++) {
        for (unsigned n = 0; n < 3; n++)
            regs_[f][kPortAt + n] = static_cast<std::uint8_t>(kPort >> 8 * n);
    }
    selected_ = awake_ = runs_ = false;
    kind_ = left_ = 0;
    taken_ = 0;
    for (auto& queue : out_)
        queue.clear();
    shown_.fill(false);
    data_port_ = 1;
    given_.clear();
    inquiry_++;
    leave();
    line();
}

void WifiChip::line() {
    bool level = false;
    for (unsigned f = 1; f < kFunctions; f++) {
        if ((common_[kInterrupts] & 1) && (common_[kInterrupts] >> f & 1) && (regs_[f][kAsks] & regs_[f][kAskMask]))
            level = true;
    }
    if (level != level_) {
        level_ = level;
        if (on_interrupt)
            on_interrupt(level);
    }
}

std::uint8_t WifiChip::read(unsigned function, std::uint32_t at) {
    if (function) {
        if (at >= regs_[function].size())
            return 0;
        const std::uint8_t value = regs_[function][at];
        if (at == kAsks) {  // reading is what ends it
            regs_[function][at] = 0;
            line();
        }
        return value;
    }
    if (at >= kCis && at < kCis + kFunctions * kCisSize)
        return cis((at - kCis) / kCisSize)[(at - kCis) % kCisSize];
    if (at >= 0x100 && at < 0x100 * kFunctions) {  // what each function is
        const unsigned f = at / 0x100;
        const std::uint32_t there = kCis + f * kCisSize;
        switch (at % 0x100) {
        case 0x09: return static_cast<std::uint8_t>(there);
        case 0x0A: return static_cast<std::uint8_t>(there >> 8);
        case 0x0B: return static_cast<std::uint8_t>(there >> 16);
        case 0x10: return regs_[f][0xF0];
        case 0x11: return regs_[f][0xF1];
        default: return 0;
        }
    }
    if (at == kReady)
        return common_[kEnable];
    if (at == kPending) {
        std::uint8_t out = 0;
        for (unsigned f = 1; f < kFunctions; f++)
            out |= static_cast<std::uint8_t>((regs_[f][kAsks] & regs_[f][kAskMask] ? 1 : 0) << f);
        return out;
    }
    return at < 0x100 ? common_[at] : 0;
}

void WifiChip::write(unsigned function, std::uint32_t at, std::uint8_t value) {
    if (function) {
        if (at < regs_[function].size()) {
            regs_[function][at] = value;
        }
    } else if (at == kAbort && (value & 8)) {
        reset();
    } else if (at >= 0x100 && at < 0x100 * kFunctions && (at % 0x100 == 0x10 || at % 0x100 == 0x11)) {
        regs_[at / 0x100][0xF0 + at % 0x10] = value;
    } else if (at < 0x100) {
        common_[at] = value;
    }
    line();
}

std::size_t WifiChip::size_of(std::uint32_t argument) const {
    const unsigned count = argument & 0x1FF;
    if (!(argument >> 27 & 1))
        return count ? count : 512;
    const unsigned function = argument >> 28 & 7;
    const std::size_t block =
        function ? regs_[function][0xF0] | regs_[function][0xF1] << 8 : common_[0x10] | common_[0x11] << 8;
    return count * block;
}

void WifiChip::set_power(bool on) {
    NOTE(on ? "power on" : "power off");
    powered_ = on;
    reset();  // the program goes with it
}

bool WifiChip::command(unsigned index, std::uint32_t argument, Reply& reply) {
    reply = {};
    if (!powered_)
        return false;
    switch (index) {
    case 0:
        selected_ = false;
        NOTE("CMD0");
        return true;
    case 5:
        awake_ = true;
        reply.kind = Kind::R3;
        reply.word = 0x8000'0000 | (kFunctions - 1) << 28 | 0xFF'8000;
        NOTE("CMD5 " + hex_number(argument));
        return true;
    case 3:
        // Not before it has been asked for its voltage: the kernel takes an answer to mean that it need not begin anew.
        if (!awake_) {
            NOTE("CMD3: no answer");
            return false;
        }
        reply.kind = Kind::R1;
        reply.word = 0x0001'0000;
        NOTE("CMD3");
        return true;
    case 7:
        selected_ = argument >> 16 == 1;
        NOTE("CMD7 " + hex_number(argument));
        if (!selected_)
            return false;
        reply.kind = Kind::R1b;
        reply.word = 0x1E00;
        return true;
    case 52: {
        const unsigned function = argument >> 28 & 7;
        const std::uint32_t at = argument >> 9 & 0x1'FFFF;
        if (function >= kFunctions)
            return false;
        std::uint8_t value = static_cast<std::uint8_t>(argument);
        const bool writes = argument >> 31;
        if (writes)
            write(function, at, value);
        if (!writes || (argument >> 27 & 1))
            value = read(function, at);
        NOTE(std::format("{} {}:{:05x} {:02x}", writes ? "W" : "R", function, at, value));
        reply.kind = Kind::R1;
        reply.word = 0x1000u | value;
        return true;
    }
    case 53: {
        const unsigned function = argument >> 28 & 7;
        const std::uint32_t at = argument >> 9 & 0x1'FFFF;
        if (function >= kFunctions)
            return false;
        const std::size_t size = size_of(argument);
        NOTE(std::format("{} many {}:{:05x} {} bytes{}", argument >> 31 ? "W" : "R", function, at, size,
                         argument >> 27 & 1 ? " in blocks" : ""));
        reply.kind = Kind::R1;
        reply.word = 0x2000;
        if (argument >> 31) {
            reply.wants = size;
            writes_ = argument;
        } else {
            reply.data = read_many(argument, size);
        }
        return true;
    }
    default: NOTE("CMD" + std::to_string(index) + " " + hex_number(argument) + ": no answer"); return false;
    }
}

Bytes WifiChip::read_many(std::uint32_t argument, std::size_t size) {
    const unsigned function = argument >> 28 & 7;
    const std::uint32_t at = argument >> 9 & 0x1'FFFF;
    Bytes out(size);
    if (at < kPort) {
        for (std::size_t n = 0; n < size; n++)
            out[n] = read(function, at + static_cast<std::uint32_t>(n));  // also when told to stay at one address
    } else if (shown_[function]) {
        const Bytes& data = out_[function].front();
        std::copy_n(data.begin(), std::min(size, data.size()), out.begin());
        out_[function].pop_front();
        shown_[function] = false;
        regs_[function][kCanRead] = regs_[function][kCanRead + 1] = 0;
        show(function);
    }
    return out;
}

void WifiChip::take(ByteSpan data) {
    const unsigned function = writes_ >> 28 & 7;
    const std::uint32_t at = writes_ >> 9 & 0x1'FFFF;
    if (at >= kPort) {
        to_port(function, at, data);
        return;
    }
    for (std::size_t n = 0; n < data.size(); n++)
        write(function, at + static_cast<std::uint32_t>(n), data[n]);
}

void WifiChip::to_port(unsigned function, std::uint32_t at, ByteSpan data) {
    if (function == 1 && !runs_) {
        load(data);
        return;
    }
    if (function == 1) {
        // Several at once, each from a block's beginning, when the address says so. Else what follows the first is
        // not meant.
        do {
            if (data.size() < 4)
                break;
            const std::size_t size = data[0] | data[1] << 8;
            if (size < 4 || size > data.size())
                break;
            packet(data.first(size));
            data = data.subspan(std::min(data.size(), (size + kBlock - 1) / kBlock * kBlock));
        } while (at & kSeveral);
    } else if (function == 2 && data.size() >= 7 && (data[3] == 1 || data[3] == 0xFE)) {
        NOTE("bluetooth: " + words(data, 32));
        bluetooth(data);
    }
    regs_[function][kAsks] |= kTaken;
    line();
}

void WifiChip::packet(ByteSpan data) {
    const unsigned kind = data[2] | data[3] << 8;
    if (kind == 1 && data.size() >= 12) {
        order(data);
    } else if (kind == 0 && data.size() >= 12 && joined_) {
        const std::size_t size = data[6] | data[7] << 8, from = 4u + (data[8] | data[9] << 8);
        if (size >= 14 && from + size <= data.size())
            network_->send(data.subspan(from, size));
    }
}

void WifiChip::order(ByteSpan data) {
    const unsigned id = data[4] | data[5] << 8, size = data[6] | data[7] << 8;
    const ByteSpan body = data.subspan(12, std::min<std::size_t>(data.size() - 12, size < 8 ? 0 : size - 8));
    NOTE(std::format("ORDER {:04x} size {} number {:04x}: {}", id, size, data[8] | data[9] << 8,
                     id == 0xC4 || id == 0x5E ? "a key" : words(body, 128)));
    Bytes answer(data.begin(), data.begin() + 12);
    const std::optional<Bytes> done = answer_to(id, body);
    if (diag_.stopped())
        return;
    const Bytes rest = done.value_or(Bytes{});
    answer.insert(answer.end(), rest.begin(), rest.end());
    answer[6] = static_cast<std::uint8_t>(8 + rest.size());
    answer[7] = static_cast<std::uint8_t>((8 + rest.size()) >> 8);
    answer[0] = static_cast<std::uint8_t>(answer.size());
    answer[1] = static_cast<std::uint8_t>(answer.size() >> 8);
    answer[5] |= 0x80;
    answer[10] = done ? 0 : kCannot;
    answer[11] = 0;
    send(1, std::move(answer));
    if (id == 0xE5)
        send(1, {8, 0, 3, 0, kSleeps, 0, 0, 0});  // it agrees with order E4, and waits 20 s if this does not come
    // With a password: the chip and the access point have agreed on the keys by themselves, or not
    if (id == 0x12 && joined_ && !master_.empty()) {
        if (given_ == master_) {
            send(1, {8, 0, 3, 0, kLetIn, 0, 0, 0});
        } else {
            NOTE("another password");
            leave();
            send(1, {10, 0, 3, 0, kSentAway, 0, 0, 0, 15, 0});  // 15: the exchange of keys failed
        }
    }
}

std::optional<Bytes> WifiChip::answer_to(unsigned id, ByteSpan body) {
    Bytes out(body.begin(), body.end());
    const auto half = [&](std::size_t at, unsigned value) {
        out[at] = static_cast<std::uint8_t>(value);
        out[at + 1] = static_cast<std::uint8_t>(value >> 8);
    };
    switch (id) {
    case 0x03:  // what it is
        out.assign(std::max<std::size_t>(body.size(), 47), 0);
        half(6, 32);  // addresses of groups it can listen to
        std::ranges::copy(mac_, out.begin() + 8);
        half(14, 0x30);  // the region: Europe
        half(16, 1);     // antennas
        out[20] = 14;    // its program's version
        half(43, 15);    // the last port
        break;
    case 0x4D:
        if (out.size() >= 8 && !(out[0] | out[1]))
            std::ranges::copy(mac_, out.begin() + 2);
        break;
    case 0x06: {  // a search
        out = {0, 0, 0};
        if (!network_)
            break;
        out[2] = 1;
        out.insert(out.end(), {0, 0});
        out.insert(out.end(), kAccessPoint.begin(), kAccessPoint.end());
        out.push_back(45);                                // -45 dBm
        out.insert(out.end(), {0, 0, 0, 1, 0, 0, 0, 0});  // its clock
        out.insert(out.end(), {100, 0, static_cast<std::uint8_t>(master_.empty() ? 0x21 : 0x31),
                               0x04});  // between beacons; what it can do
        out.insert(out.end(), {0, static_cast<std::uint8_t>(kName.size())});
        out.insert(out.end(), kName.begin(), kName.end());
        out.insert(out.end(), kRates.begin(), kRates.end());
        out.insert(out.end(), {3, 1, kChannel});
        if (!master_.empty())  // WPA2 with a common key, and CCMP
            out.insert(out.end(),
                       {0x30, 20, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 2, 0, 0});
        half(3, static_cast<unsigned>(out.size() - 5));
        half(0, static_cast<unsigned>(out.size() - 3));
        out.insert(out.end(), {0x13, 0x01, 8, 0, 0, 0, 0, 1, 0, 0, 0, 0});  // when it was heard
        out.insert(out.end(), {0x2A, 0x01, 2, 0, 0, kChannel});             // and where
        break;
    }
    case 0x12:  // to join
        leave();
        out = {0x21, 0x04, 1, 0, 0, 0};
        if (network_ && (master_.empty() || !element(body, 13, kCiphers).empty()) &&
            std::ranges::equal(body.first(std::min<std::size_t>(body.size(), 6)), kAccessPoint)) {
            joined_ = true;
            network_->on_frame = [this](ByteSpan frame) { from_network(frame); };
            network_->attached(scheduler_, turn_);
            out = {0x21, 0x04, 0, 0, 0x01, 0xC0};
            out.insert(out.end(), kRates.begin(), kRates.end());
            NOTE("joined");
        }
        break;
    case 0xA4:                                        // how strong the signal is
        out.resize(30);                               // shorter than the question, and the kernel looks
        for (std::size_t at = 6; at < 22; at += 4) {  // the last and the average, of frames and of beacons
            half(at, static_cast<unsigned>(-45) & 0xFFFF);
            half(at + 2, static_cast<unsigned>(-95) & 0xFFFF);
        }
        break;
    case 0x24: leave(); break;
    case 0xC4: {  // for the network that it will join: what the kernel made of the password
        const ByteSpan key = element(body, 4, kMasterKey);
        given_.assign(key.begin(), key.end());
        break;
    }
    // Settings, and what begins and ends its work: they come back as they are
    case 0x10:  // groups to listen to
    case 0x28:  // what it lets through
    case 0x75:  // what to tell of
    case 0x83:
    case 0x8A:
    case 0xA9:  // begin
    case 0xAA:  // end
    case 0x93:  // before the console sleeps, and E5: that it does
    case 0xE5:
    case 0xD6:  // rates
    case 0xD9:  // the size of a frame
    case 0xDF:
    case 0xE0:                         // beside Bluetooth
    case 0xE4:                         // saving power
    case 0xF7:                         // no access point itself
        if (id == 0xA9 || id == 0xAA)  // the kernel begins anew before it sleeps, and says no more to the access point
            leave();
        break;
    case 0x2B:  // ad hoc: begin, join
    case 0x2C: return std::nullopt;
    case 0x5E:  // keys: for the older kind of password
        return std::nullopt;
    default: diag_.stop("wifi chip", "order " + hex_number(id) + " is not modelled"); return std::nullopt;
    }
    return out;
}

// As it is: the console's driver gives it to the network's code without a look, unlike Linux's.
void WifiChip::from_network(ByteSpan frame) {
    if (frame.size() < 14 || out_[1].size() > 64)
        return;
    const std::size_t size = frame.size();
    Bytes out(4 + 24);
    const auto half = [&](std::size_t at, std::size_t value) {
        out[at] = static_cast<std::uint8_t>(value);
        out[at + 1] = static_cast<std::uint8_t>(value >> 8);
    };
    half(0, out.size() + size);
    half(6, size);
    half(8, 24);
    half(10, 2);   // Ethernet
    out[15] = 11;  // 54 Mbit/s
    out[16] = 50;  // above the noise, and the noise
    out[17] = static_cast<std::uint8_t>(-95);
    out.insert(out.end(), frame.begin(), frame.end());
    send(1, std::move(out));
}

// Commands as Bluetooth has them. There is nobody else around.
void WifiChip::bluetooth(ByteSpan data) {
    const unsigned id = data[4] | data[5] << 8;
    const auto event = [&](std::uint8_t kind, std::uint8_t packet, std::initializer_list<unsigned> head,
                           const Bytes& rest = {}) {
        Bytes out{0, 0, 0, packet, kind, static_cast<std::uint8_t>(head.size() + rest.size())};
        for (const unsigned byte : head)
            out.push_back(static_cast<std::uint8_t>(byte));
        out.insert(out.end(), rest.begin(), rest.end());
        out[0] = static_cast<std::uint8_t>(out.size());
        send(2, std::move(out));
    };
    constexpr std::uint8_t kStandard = 0x04, kMakers = 0xFE;
    const auto done = [&](const Bytes& rest = {}) { event(0x0E, kStandard, {1, data[4], data[5], 0}, rest); };
    // The kernel goes on with the maker's event, but sends its next command only after the standard one.
    const auto makers = [&](std::initializer_list<unsigned> body) {
        done();
        event(0xFF, kMakers, body);
    };
    const unsigned first = data.size() > 7 ? data[7] : 0;
    switch (id) {
    case 0x0401: {  // who is there? For as many times 1.28 s
        event(0x0F, kStandard, {0, 1, data[4], data[5]});
        const unsigned length = data.size() > 10 ? data[10] : 0;
        scheduler_.schedule(length * kInquiryUnit, [this, now = ++inquiry_] {
            if (now == inquiry_)
                send(2, {7, 0, 0, 4, 0x01, 1, 0});  // it has ended, without a single answer
        });
        if (on_alarm_set)
            on_alarm_set();
        break;
    }
    case 0x0402:  // enough
        inquiry_++;
        done();
        break;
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
    case 0x0C01:  // events to tell of
    case 0x0C05:  // whom to let in
    case 0x0C12:  // forget a key
    case 0x0C13:  // its name
    case 0x0C16:  // how long to wait for the other side
    case 0x0C18:
    case 0x0C1A:  // whether it can be found
    case 0x0C1C:  // how often it listens
    case 0x0C1E:
    case 0x0C24:  // what kind of device it is
    case 0x0C43:
    case 0x0C45:
    case 0x0C47:
    case 0x080F:
    case 0xFC06:
    case 0xFC59:  // how to wake the console
    case 0xFC69: done(); break;
    default: diag_.stop("wifi chip", "Bluetooth command " + hex_number(id) + " is not modelled");
    }
}

void WifiChip::send(unsigned function, Bytes data) {
    out_[function].push_back(std::move(data));
    if (out_[function].size() == 1)
        show(function);
}

void WifiChip::show(unsigned function) {
    if (out_[function].empty())
        return;
    scheduler_.schedule(out_[function].front()[2] ? kThinks : kPasses, [this, function] {
        if (out_[function].empty() || shown_[function])
            return;
        shown_[function] = true;
        const std::size_t size = out_[function].front().size();
        auto& regs = regs_[function];
        unsigned port = 0;  // that of answers; frames have the others
        if (function == 1 && !out_[function].front()[2]) {
            port = data_port_;
            data_port_ = port == 15 ? 1 : port + 1;
        }
        regs[kCanRead] = static_cast<std::uint8_t>(1u << port);
        regs[kCanRead + 1] = static_cast<std::uint8_t>(1u << port >> 8);
        regs[kLength + 2 * port] = static_cast<std::uint8_t>(size);
        regs[kLength + 2 * port + 1] = static_cast<std::uint8_t>(size >> 8);
        if (function == 2)
            regs[kBluetoothLength] = static_cast<std::uint8_t>(size);
        regs[kAsks] |= kSent;
        line();
    });
    if (on_alarm_set)
        on_alarm_set();
}

void WifiChip::load(ByteSpan data) {
    auto& wifi = regs_[1];
    const auto word = [&](std::size_t at) {
        return data[at] | data[at + 1] << 8 | data[at + 2] << 16 | static_cast<std::uint32_t>(data[at + 3]) << 24;
    };
    std::uint32_t next = kHeader;
    if (left_) {
        const std::uint32_t now = std::min(left_, kMostAtOnce);
        left_ -= now;
        taken_ += now;
        next = left_ ? std::min(left_, kMostAtOnce) : kHeader;
    } else {
        kind_ = word(0);
        left_ = word(8);
        NOTE(std::format("program: kind {} to {:08x}, {} bytes, so far {}", kind_, word(4), left_, taken_));
        next = left_ ? std::min(left_, kMostAtOnce) : kHeader;
        if (!left_) {
            runs_ = true;
            next = 0;
            for (unsigned f = 1; f < kFunctions; f++) {
                regs_[f][kScratch] = kRuns & 0xFF;
                regs_[f][kScratch + 1] = kRuns >> 8;
                regs_[f][kCanWrite] = regs_[f][kCanWrite + 1] = 0xFF;
                regs_[f][kCardStatus] = kIoReady | kLoadReady;
            }
            NOTE("the program is there and runs");
        }
    }
    wifi[kLoadLength] = static_cast<std::uint8_t>(next);
    wifi[kLoadLength + 1] = static_cast<std::uint8_t>(next >> 8);
}

}  // namespace vitaemu

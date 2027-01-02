#include "hw/radio/radio_mac.h"

#include <algorithm>
#include <map>

#include "common/numbers.h"
#include "hw/board/wifi_network.h"

namespace vitaemu {

namespace {
enum Register : Addr {
    kPackets = 0x000,   // where the rings of what shall go begin
    kFinished = 0x010,  // and how far the ring is filled that says which went
    kHold = 0x254,      // a bit for each ring
    kHeld = 0x258,
    kTableCommand = 0x310,  // bits 0 to 7 which entry
    kTableLow = 0x314,
    kTableHigh = 0x318,
    kEvents = 0x510,
    kEventsAsked = 0x514,
    kAddressLow = 0x528,  // this chip's
    kAddressHigh = 0x52C,
    kClockLow = 0x600,
    kClockHigh = 0x604,
    kStop = 0x650,
    kStopped = 0x658,
};

constexpr std::uint32_t kReadEntry = 1u << 9, kWriteEntry = 1u << 10;
constexpr std::uint32_t kStopBoth = 3;                        // of kStop: it shall neither send nor receive
constexpr std::uint32_t kStands = 3u << 4;                    // of kStopped
constexpr std::uint32_t kSent = 1u << 15, kHeard = 1u << 25;  // events
constexpr std::uint64_t kPicosecondsPerMicrosecond = 1'000'000, kLowWord = 0xFFFF'FFFF;

// The program also reads and writes a part of a word.
struct Part {
    Addr word = 0;
    unsigned shift = 0;
    std::uint32_t mask = 0;
    Part(Addr offset, unsigned size)
        : word(offset - offset % 4),
          shift(8 * (offset % 4)),
          mask(static_cast<std::uint32_t>((std::uint64_t{1} << 8 * size) - 1) << shift) {}
};

// How far a ring of received frames is filled and how far it is free again: a descriptor's offset, and a bit that
// turns with every round. It is full where both are the same.
constexpr std::uint32_t kRound = 0x1000, kDescriptor = 0x0FF8, kDescriptorSize = 8;
// A descriptor: this, the size of the buffer, and where the buffer is
constexpr std::uint32_t kFree = 1u << 31, kBegins = 1u << 21 | 1u << 0, kEnds = 1u << 20;
constexpr unsigned kRoomShift = 4;
constexpr std::uint32_t kRoom = 0xFFFF;

// What is before a received frame
constexpr std::size_t kStatusSize = 64;
enum Status : std::size_t { kReady = 2, kNoiseAt = 7, kSignalAt = 11, kRateAt = 27, kWayAt = 52 };
constexpr std::uint16_t kReadyMark = 0xBEEF;
constexpr std::uint8_t kSpread = 1u << 3;  // in kWayAt: one of the four old rates
constexpr int kOffset = -15;               // of the levels, which the program takes away

// A frame in the packet memory: how long its body is, and then a header with always four addresses. Before the body
// of a received one, 4 bytes more that are not used.
constexpr std::size_t kHeaderSize = 32, kGap = 4, kLengthSize = 2, kFourthAddress = 26, kAddressSize = 6;

// A ring of what shall go: 64 addresses of requests
constexpr unsigned kRingShift = 8;
constexpr std::uint32_t kInRing = 0xFC, kFill = 0x1FF, kAddressStep = 4, kFinishedRing = 0xD00;
// A request
enum Request : Addr { kFrameAt = 4, kRetriesAt = 8, kFlagsAt = 28, kOwnRate = 40, kRatesAt = 44 };
constexpr std::uint32_t kFailed = 1u << 16;                        // in its first word
constexpr std::uint32_t kNoAnswer = 1u << 8, kHasRate = 1u << 12;  // flags
constexpr std::uint32_t kHighThroughput = 1u << 0;                 // of a rate
constexpr unsigned kRateShift = 3, kRateMask = 0x1F, kRetriesShift = 16;

constexpr unsigned kTries = 8;
constexpr Picoseconds kBetweenFrames = 50'000'000;
constexpr std::uint8_t kWithQuality = 1u << 7;  // in a data frame's first byte

// What the program's numbers for rates mean, in units of 100 kbit/s, and what it gets for one that it hears
struct Rate {
    unsigned rate = 0;
    std::uint8_t heard = 0;
};
constexpr std::array<Rate, 14> kRates = {{{10, 10},
                                          {20, 20},
                                          {55, 55},
                                          {110, 110},
                                          {220, 220},
                                          {60, 0x0B},
                                          {90, 0x0F},
                                          {120, 0x0A},
                                          {180, 0x0E},
                                          {240, 0x09},
                                          {360, 0x0D},
                                          {480, 0x08},
                                          {540, 0x0C},
                                          {720, 0x07}}};
constexpr std::size_t kOldRates = 5;

// Those that the program uses
constexpr std::array<Addr, 319> kSettings = {
    0x000, 0x004, 0x008, 0x010, 0x014, 0x018, 0x01C, 0x020, 0x024, 0x028, 0x02C, 0x030, 0x034, 0x038, 0x03C, 0x040,
    0x044, 0x048, 0x04C, 0x050, 0x054, 0x058, 0x05C, 0x060, 0x064, 0x068, 0x06C, 0x070, 0x074, 0x078, 0x07C, 0x088,
    0x090, 0x0A0, 0x0A4, 0x0A8, 0x0AC, 0x0B0, 0x0B4, 0x0B8, 0x0BC, 0x0C0, 0x0C4, 0x0C8, 0x0CC, 0x0D0, 0x0D4, 0x0D8,
    0x0DC, 0x0E0, 0x100, 0x104, 0x108, 0x10C, 0x110, 0x114, 0x118, 0x11C, 0x120, 0x124, 0x128, 0x12C, 0x130, 0x134,
    0x138, 0x13C, 0x178, 0x194, 0x198, 0x1A0, 0x1A8, 0x1AC, 0x1C8, 0x1CC, 0x1D0, 0x234, 0x240, 0x244, 0x248, 0x24C,
    0x254, 0x260, 0x264, 0x268, 0x26C, 0x270, 0x274, 0x278, 0x27C, 0x2A0, 0x2A4, 0x2C0, 0x2D0, 0x2D4, 0x2DC, 0x2E0,
    0x2E4, 0x2E8, 0x2F4, 0x2FC, 0x300, 0x310, 0x314, 0x318, 0x31C, 0x320, 0x35C, 0x360, 0x364, 0x368, 0x36C, 0x370,
    0x380, 0x390, 0x3A0, 0x3A4, 0x3A8, 0x3C0, 0x3E0, 0x3F0, 0x3F4, 0x410, 0x414, 0x418, 0x41C, 0x420, 0x424, 0x468,
    0x46C, 0x470, 0x474, 0x47C, 0x480, 0x490, 0x494, 0x498, 0x4C8, 0x4D4, 0x4F4, 0x4F8, 0x4FC, 0x500, 0x510, 0x514,
    0x518, 0x528, 0x52C, 0x530, 0x534, 0x538, 0x540, 0x544, 0x548, 0x550, 0x554, 0x558, 0x55C, 0x560, 0x564, 0x568,
    0x56C, 0x570, 0x5F8, 0x600, 0x604, 0x608, 0x60C, 0x610, 0x614, 0x618, 0x61C, 0x620, 0x624, 0x628, 0x62C, 0x634,
    0x640, 0x644, 0x648, 0x650, 0x654, 0x66C, 0x670, 0x674, 0x680, 0x684, 0x688, 0x68C, 0x690, 0x694, 0x698, 0x69C,
    0x6A0, 0x6A4, 0x6A8, 0x6AC, 0x6B0, 0x6B4, 0x6B8, 0x6BC, 0x6C0, 0x6C4, 0x6C8, 0x6CC, 0x6D0, 0x6D4, 0x6D8, 0x6DC,
    0x6E0, 0x6E4, 0x700, 0x708, 0x70C, 0x710, 0x730, 0x73C, 0x778, 0x77C, 0x78C, 0x790, 0x79C, 0x7A0, 0x7AC, 0x7E0,
    0x7E4, 0x7E8, 0x7EC, 0x7F4, 0x800, 0x804, 0x80C, 0x814, 0x820, 0x824, 0x828, 0x830, 0x834, 0x838, 0x83C, 0x840,
    0x844, 0x848, 0x84C, 0x850, 0x854, 0x858, 0x85C, 0x860, 0x868, 0x874, 0x890, 0x8C0, 0x8D8, 0x8E4, 0x8FC, 0x924,
    0x928, 0x92C, 0x930, 0x934, 0x938, 0x93C, 0x940, 0x944, 0x948, 0x94C, 0x950, 0x954, 0x958, 0x95C, 0x960, 0x964,
    0x968, 0x96C, 0x9F0, 0x9F4, 0x9F8, 0x9FC, 0xA70, 0xA74, 0xA78, 0xA7C, 0xAC0, 0xAC8, 0xACC, 0xAD0, 0xAD8, 0xAE0,
    0xAE4, 0xAE8, 0xAF0, 0xAF4, 0xB68, 0xB70, 0xB74, 0xB78, 0xB7C, 0xBC4, 0xD1C, 0xD20, 0xD24, 0xD28, 0xDD0, 0xDD4,
    0xE00, 0xE08, 0xE58, 0xE5C, 0xE80, 0xEC0, 0xEC4, 0xEC8, 0xECC, 0xED0, 0xED4, 0xED8, 0xEDC, 0xEF4, 0xEF8};

std::map<Addr, RegisterList::Kind> registers() {
    std::map<Addr, RegisterList::Kind> out;
    for (const Addr at : kSettings)
        out[at] = RegisterList::Kind::ReadWrite;
    return out;
}

// As the program finds it: what the receiver says of the frame, and the frame.
Bytes record_of(const AirFrame& frame) {
    Bytes out(kStatusSize + kHeaderSize + kGap);
    wr16(out, kReady, kReadyMark);
    out[kNoiseAt] = static_cast<std::uint8_t>(kOffset - WifiNetwork::kNoise);
    out[kSignalAt] = static_cast<std::uint8_t>(kOffset - WifiNetwork::kSignal);
    const auto rate = std::ranges::find(kRates, frame.rate, &Rate::rate);
    if (rate != kRates.end()) {
        out[kRateAt] = rate->heard;
        out[kWayAt] = rate - kRates.begin() < static_cast<std::ptrdiff_t>(kOldRates) ? kSpread : 0;
    }
    const std::size_t header = std::min(frame.data.size(), AirFrame::kBody);
    std::ranges::copy(ByteSpan(frame.data).first(header), out.begin() + kStatusSize + kLengthSize);
    out.insert(out.end(), frame.data.begin() + static_cast<std::ptrdiff_t>(header), frame.data.end());
    wr16(out, kStatusSize, static_cast<std::uint16_t>(out.size() - kGap));
    return out;
}
}  // namespace

// The offsets of its registers: how many descriptors it has, and in the upper half how far it is filled; where they
// are; and how far it is free again. Then its event.
struct RadioMac::ReceiveRing {
    Addr filled = 0;
    Addr descriptors = 0;
    Addr free = 0;
    std::uint32_t event = 0;
};

// The offsets of the registers that say how far it is filled and how far it is sent
struct RadioMac::TransmitRing {
    unsigned number = 0;
    Addr filled = 0;
    Addr sent = 0;
};

RadioMac::RadioMac(RadioWires& wires, Bus& memories, Air air)
    : RegisterList("radio chip MAC", registers()), wires_(wires), bus_(memories), air_(std::move(air)) {}

std::uint64_t RadioMac::clock() const { return wires_.now() / kPicosecondsPerMicrosecond + ahead_; }

bool RadioMac::stands() const { return (peek(kStop) & kStopBoth) == kStopBoth && !sending_; }

// ---------------------------------------------------------------- its registers

std::uint32_t RadioMac::read(Addr offset, unsigned size) {
    const Part part(offset, size);
    const std::uint32_t value = word(part.word);
    if (part.word == kEvents) {
        told_ |= events_ & peek(kEventsAsked);
        tell();
    }
    return (value & part.mask) >> part.shift;
}

std::uint32_t RadioMac::word(Addr offset) {
    switch (offset) {
    case kHeld: return peek(kHold);
    case kTableCommand: return 0;  // it is never busy
    case kEvents: return events_;
    case kClockLow: return static_cast<std::uint32_t>(clock());
    case kClockHigh: return static_cast<std::uint32_t>(clock() >> 32);
    case kStopped: return stands() ? kStands : 0;
    default: return RegisterList::read(offset, 4);
    }
}

void RadioMac::write(Addr offset, unsigned size, std::uint32_t value) {
    const Part part(offset, size);
    value = (word(part.word) & ~part.mask) | (value << part.shift & part.mask);
    switch (part.word) {
    case kTableCommand: use_table(value); return;
    case kEvents:
        events_ &= value;  // a 0 clears
        told_ &= value;
        tell();
        return;
    case kClockLow: set_clock((clock() & ~kLowWord) | value); return;
    case kClockHigh: set_clock((clock() & kLowWord) | std::uint64_t{value} << 32); return;
    case kStopped: return;  // the program clears it, and it says again how it is
    default: break;
    }
    RegisterList::write(part.word, 4, value);
    tell();
    send_next();
}

void RadioMac::use_table(std::uint32_t command) {
    Entry& entry = table_[command % kEntries];
    if (command & kWriteEntry)
        entry = {peek(kTableLow), peek(kTableHigh)};
    if (command & kReadEntry) {
        RegisterList::write(kTableLow, 4, entry.low);
        RegisterList::write(kTableHigh, 4, entry.high);
    }
}

void RadioMac::reset() {
    RegisterList::reset();
    table_ = {};
    ahead_ = 0;
    events_ = told_ = 0;
    if (sending_)
        wires_.scheduler.cancel(sending_->event);
    sending_.reset();
    tell();
}

void RadioMac::raise(std::uint32_t events) {
    events_ |= events;
    told_ &= ~events;
    tell();
}

// The program clears some events long after its interrupt, where it does what they ask for: one that it has read asks
// no more until it comes again.
void RadioMac::tell() {
    wires_.irq(static_cast<unsigned>(RadioLine::Mac), (events_ & ~told_ & peek(kEventsAsked)) != 0);
}

std::uint32_t RadioMac::memory(Addr at) {
    std::uint32_t value = 0;
    if (!bus_.read(at, 4, value))
        cannot("a descriptor at " + hex_number(at));
    return value;
}

void RadioMac::set_memory(Addr at, std::uint32_t value) {
    if (!bus_.write(at, 4, value))
        cannot("a descriptor at " + hex_number(at));
}

// ---------------------------------------------------------------- what it hears

const RadioMac::ReceiveRing& RadioMac::ring_for(const AirFrame& frame) {
    static constexpr ReceiveRing kData{0x3F0, 0x3F4, 0x390, 1u << 7};
    static constexpr ReceiveRing kManagement{0x410, 0x414, 0x3A0, 1u << 11};
    static constexpr ReceiveRing kOfEverybody{0x418, 0x41C, 0x3A4, 1u << 26};
    static constexpr ReceiveRing kControl{0x420, 0x424, 0x3A8, 1u << 31};
    switch (frame.type()) {
    case AirType::Data: return kData;
    case AirType::Control: return kControl;
    default: break;
    }
    return frame.kind() == AirKind::Beacon || frame.kind() == AirKind::ProbeRequest ? kOfEverybody : kManagement;
}

bool RadioMac::is_for_this(const AirFrame& frame) const {
    const std::uint64_t own = std::uint64_t{peek(kAddressHigh) & 0xFFFF} << 32 | peek(kAddressLow);
    return (rd64(frame.data, AirFrame::kTo) & 0xFFFF'FFFF'FFFF) == own;
}

bool RadioMac::hear(const AirFrame& frame) {
    if (stands() || sending_ || frame.megahertz != air_.tuned())
        return false;
    const bool own = is_for_this(frame);
    if (!own && !frame.is_for_group())
        return false;
    const ReceiveRing& ring = ring_for(frame);
    if (!put(ring, record_of(frame)))
        return false;
    raise(ring.event | kHeard);
    wires_.look();
    return own;
}

// In as many buffers as it needs. If there are not enough, the frame is lost.
bool RadioMac::put(const ReceiveRing& ring, ByteSpan record) {
    const std::uint32_t count = peek(ring.filled) & 0xFFFF;
    const auto next = [count](std::uint32_t at) {
        const std::uint32_t after = at + kDescriptorSize;
        return (after & kDescriptor) / kDescriptorSize == count ? ~at & kRound : after;
    };
    const std::uint32_t free = peek(ring.free) & (kRound | kDescriptor);
    const std::uint32_t first = peek(ring.filled) >> 16;
    const auto descriptor = [&](std::uint32_t at) { return peek(ring.descriptors) + (at & kDescriptor); };
    const auto room = [&](std::uint32_t at) { return memory(descriptor(at)) >> kRoomShift & kRoom; };

    std::uint32_t end = first;
    for (std::size_t has = 0; has < record.size(); end = next(end)) {
        if (!count || end == free || !room(end))
            return false;
        has += room(end);
    }
    for (std::uint32_t at = first; at != end; at = next(at)) {
        const ByteSpan part = record.first(std::min<std::size_t>(record.size(), room(at)));
        record = record.subspan(part.size());
        if (!bus_.write_block(memory(descriptor(at) + 4), part))
            cannot("a buffer at " + hex_number(memory(descriptor(at) + 4)));
        std::uint32_t state = memory(descriptor(at)) & kRoom << kRoomShift;
        state |= (at == first ? kBegins : 0) | (record.empty() ? kEnds : 0);
        set_memory(descriptor(at), state);
    }
    RegisterList::write(ring.filled, 4, end << 16 | count);
    return true;
}

// ---------------------------------------------------------------- what it sends

const RadioMac::TransmitRing* RadioMac::next_ring() const {
    // The order is assumed: those of the highest number first.
    static constexpr std::array<TransmitRing, 13> kRings = {{{12, 0x028, 0x02C},
                                                             {11, 0x020, 0x024},
                                                             {10, 0x018, 0x01C},
                                                             {9, 0x038, 0x03C},
                                                             {8, 0x030, 0x034},
                                                             {7, 0x078, 0x07C},
                                                             {6, 0x070, 0x074},
                                                             {5, 0x068, 0x06C},
                                                             {4, 0x060, 0x064},
                                                             {3, 0x058, 0x05C},
                                                             {2, 0x050, 0x054},
                                                             {1, 0x048, 0x04C},
                                                             {0, 0x040, 0x044}}};
    const auto ring = std::ranges::find_if(kRings, [this](const TransmitRing& each) {
        return !(peek(kHold) >> each.number & 1) && ((peek(each.filled) ^ peek(each.sent)) & kFill);
    });
    return ring == kRings.end() ? nullptr : &*ring;
}

void RadioMac::send_next() {
    if (sending_ || stands())
        return;
    const TransmitRing* const ring = next_ring();
    if (!ring)
        return;
    const Addr request = memory(peek(kPackets) | ring->number << kRingShift | (peek(ring->sent) & kInRing));
    std::optional<AirFrame> frame = frame_of(request);
    if (!frame)
        return;
    try_sending(sending_.emplace(Sending{.ring = ring, .request = request, .frame = *std::move(frame)}));
}

void RadioMac::try_sending(Sending& now) {
    now.event = wires_.later(kBetweenFrames + now.frame.takes(), [this, &now] { tried(now); });
}

void RadioMac::tried(Sending& now) {
    const bool arrives = air_.send(now.frame);
    const bool wants = !now.frame.is_for_group() && !(memory(now.request + kFlagsAt) & kNoAnswer);
    now.tries++;
    if (wants && !arrives && now.tries < kTries) {
        try_sending(now);
    } else {
        finish(now, arrives || !wants);
    }
}

void RadioMac::finish(const Sending& now, bool arrived) {
    if (!arrived)
        set_memory(now.request, memory(now.request) | kFailed);
    set_memory(now.request + kRetriesAt, (memory(now.request + kRetriesAt) & 0xFFFF) | (now.tries - 1) << kRetriesShift);
    set_memory(peek(kPackets) | kFinishedRing | (peek(kFinished) & kInRing), now.request);
    for (const Addr at : {now.ring->sent, Addr{kFinished}})
        RegisterList::write(at, 4, (peek(at) + kAddressStep) & kFill);
    sending_.reset();
    raise(kSent);
    send_next();
}

std::optional<AirFrame> RadioMac::frame_of(Addr request) {
    const Addr at = memory(request + kFrameAt);
    Bytes header(kHeaderSize);
    if (!bus_.read_block(at, header)) {
        cannot("a frame at " + hex_number(at));
        return std::nullopt;
    }
    AirFrame out{.megahertz = air_.tuned(),
                 .data = Bytes(header.begin() + kLengthSize, header.begin() + kFourthAddress)};
    if ((out.type() == AirType::Control && out.kind() != AirKind::PowerSavePoll) ||
        (out.type() == AirType::Data && (out.data[0] & kWithQuality))) {
        cannot("a frame of the kind " + hex_number(out.data[0]));
        return std::nullopt;
    }
    const std::optional<unsigned> rate = rate_of(request);
    if (!rate)
        return std::nullopt;
    out.rate = *rate;
    if (out.kind() == AirKind::PowerSavePoll) {
        out.data.resize(AirFrame::kThird);
        return out;
    }
    if (out.has(AirFrame::kToNetwork) && out.has(AirFrame::kFromNetwork))
        out.data.insert(out.data.end(), header.begin() + kFourthAddress, header.end());
    Bytes body(rd16(header, 0));
    if (!bus_.read_block(at + kHeaderSize, body)) {
        cannot("a frame at " + hex_number(at));
        return std::nullopt;
    }
    out.data.insert(out.data.end(), body.begin(), body.end());
    return out;
}

// Its own, or the first one of a list of those to try.
std::optional<unsigned> RadioMac::rate_of(Addr request) {
    const bool own = memory(request + kFlagsAt) & kHasRate;
    const std::uint32_t rate = memory(own ? request + kOwnRate : memory(request + kRatesAt));
    const unsigned number = rate >> kRateShift & kRateMask;
    if ((rate & kHighThroughput) || number >= kRates.size()) {
        cannot("the rate " + hex_number(rate));
        return std::nullopt;
    }
    return kRates.at(number).rate;
}

}  // namespace vitaemu

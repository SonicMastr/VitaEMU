#include "hw/radio/access_point.h"

#include <algorithm>
#include <array>
#include <utility>

#include "hw/board/wifi_network.h"

namespace vitaemu {

namespace {
constexpr unsigned kMegahertz = 2407 + 5 * WifiNetwork::kChannel;
constexpr unsigned kFast = 540;  // for the console's own frames of data, in units of 100 kbit/s
constexpr Picoseconds kMicrosecond = 1'000'000;
constexpr Picoseconds kBeaconsApart = WifiNetwork::kBetweenBeacons * 1024 * kMicrosecond;
constexpr Picoseconds kBetweenFrames = 50 * kMicrosecond;
constexpr unsigned kTries = 8;     // for one frame
constexpr unsigned kMostLost = 4;  // one after another, then the console is gone
constexpr std::size_t kMostWaiting = 64;

constexpr AirAddress kEverybody{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// Elements
constexpr std::uint8_t kName = 0, kChannel = 3, kMap = 5, kCiphers = 48;
constexpr std::uint8_t kGroupWaits = 1u << 0;  // of the map, and then a bit for each number that a member has
constexpr std::uint16_t kNumber = 1;           // the console's
constexpr std::uint16_t kNumberMark = 0xC000;

constexpr std::uint16_t kYes = 0, kNotThisWay = 13, kNotTheseCiphers = 40;  // what an answer says
constexpr std::uint8_t kNotAMember = 7, kNoAnswer = 15;                     // why somebody is sent away
constexpr std::size_t kAskedElements = 4;        // where they begin in who wants to be a member
constexpr std::size_t kAskedAgainElements = 10;  // and in who was one of another access point

// What is before the data in a frame of data: that a kind of Ethernet follows
constexpr std::array<std::uint8_t, 6> kEthernetFollows{0xAA, 0xAA, 0x03, 0, 0, 0};
constexpr std::size_t kEthernetHeader = 14, kEthernetKind = 12;
constexpr std::uint16_t kFirstKind = 0x600;  // below it is a length
constexpr std::array<std::uint8_t, 2> kKeyKind{0x88, 0x8E};

constexpr Picoseconds kForAnswer = 1'000'000 * kMicrosecond;
constexpr unsigned kQuestions = 4;

void add16(Bytes& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
}

void add(Bytes& out, ByteSpan more) { out.insert(out.end(), more.begin(), more.end()); }

// What an element holds, of a list of them; none: an empty one, or none
ByteSpan element(ByteSpan list, std::uint8_t kind) {
    while (list.size() >= 2 && list.size() >= 2u + list[1]) {
        if (list[0] == kind)
            return list.subspan(2, list[1]);
        list = list.subspan(2u + list[1]);
    }
    return {};
}

ByteSpan from(ByteSpan body, std::size_t at) { return body.subspan(std::min(body.size(), at)); }
}  // namespace

AccessPoint::AccessPoint(RadioWires& wires, NetLink& network, const std::string& password,
                         std::function<bool(const AirFrame& frame)> hears)
    : wires_(wires),
      network_(network),
      hears_(std::move(hears)),
      master_(password.empty() ? Bytes() : WifiNetwork::master_key(password)),
      began_(wires.scheduler.now()) {
    wires_.scheduler.schedule(kBeaconsApart, [this] { beacon(); });
}

// ---------------------------------------------------------------- what comes from the console

bool AccessPoint::take(const AirFrame& frame) {
    const AirAddress to = frame.address(AirFrame::kTo);
    if (frame.megahertz != kMegahertz || (to != WifiNetwork::kAddress && !frame.is_for_group()))
        return false;
    const AirAddress who = frame.address(AirFrame::kFrom);
    if (frame.kind() == AirKind::ProbeRequest) {
        answer(frame);
    } else if (frame.kind() == AirKind::Authentication) {
        authenticate(frame);
    } else if (who != console_ || station_ == Station::Unknown) {
        if (frame.type() == AirType::Data)
            send(this->frame(AirKind::Deauthentication, who, {kNotAMember, 0}));
    } else if (frame.kind() == AirKind::AssociationRequest || frame.kind() == AirKind::ReassociationRequest) {
        associate(frame);
    } else if (frame.kind() == AirKind::Deauthentication || frame.kind() == AirKind::Disassociation) {
        let_go();
    } else if (station_ != Station::Known) {
        from_console(frame);
    }
    return to == WifiNetwork::kAddress;
}

void AccessPoint::answer(const AirFrame& frame) {
    const ByteSpan name = element(frame.body(), kName);
    if (name.empty() || text_in(name) == WifiNetwork::kName)
        send(this->frame(AirKind::ProbeResponse, frame.address(AirFrame::kFrom), description(false)));
}

// Everybody gets a yes who asks without a key; a password is asked for later.
void AccessPoint::authenticate(const AirFrame& frame) {
    const ByteSpan body = frame.body();
    if (body.size() < 6 || rd16(body, 2) != 1)
        return;
    const std::uint16_t way = rd16(body, 0);
    let_go();
    console_ = frame.address(AirFrame::kFrom);
    if (way == 0)
        station_ = Station::Known;
    Bytes reply;
    add16(reply, way);
    add16(reply, 2);
    add16(reply, way == 0 ? kYes : kNotThisWay);
    send(this->frame(AirKind::Authentication, console_, reply));
}

void AccessPoint::associate(const AirFrame& frame) {
    const bool again = frame.kind() == AirKind::ReassociationRequest;
    const ByteSpan elements = from(frame.body(), again ? kAskedAgainElements : kAskedElements);
    if (text_in(element(elements, kName)) != WifiNetwork::kName)
        return;
    const bool asks = !master_.empty();
    const bool good = !asks || std::ranges::equal(element(elements, kCiphers), from(WifiNetwork::kCiphers, 2));
    if (asks)
        let_go();
    station_ = good ? std::max(station_, Station::Asked) : Station::Known;
    sleeps_ = false;
    Bytes reply;
    add16(reply, abilities());
    add16(reply, good ? kYes : kNotTheseCiphers);
    add16(reply, kNumberMark | kNumber);
    add(reply, WifiNetwork::kRates);
    send(this->frame(again ? AirKind::ReassociationResponse : AirKind::AssociationResponse, console_, reply));
    if (!good)
        return;
    if (!asks) {
        let_in();
        return;
    }
    keys_.emplace(
        Keys{.exchange = {master_, WifiNetwork::kAddress, console_, made_up("Init Counter", Wpa2Exchange::kNonceSize)},
             .group = {made_up("Group key expansion", Wpa2Exchange::kKeySize), Wpa2Exchange::kGroupKey}});
    ask(*keys_);
}

void AccessPoint::ask(Keys& keys) {
    keys.question = 0;
    if (keys.asked++ == kQuestions) {
        send(frame(AirKind::Deauthentication, console_, {kNoAnswer, 0}));
        let_go();
        return;
    }
    Bytes body(kEthernetFollows.begin(), kEthernetFollows.end());
    add(body, kKeyKind);
    add(body, keys.exchange.question(keys.group.key(), keys.group.sent()));
    AirFrame question = frame(AirKind::Data, console_, body);
    question.data[1] |= AirFrame::kFromNetwork;
    send(std::move(question));
    keys.question = wires_.later(kForAnswer, [this, &keys] { ask(keys); });
}

void AccessPoint::answered(Keys& keys, ByteSpan message) {
    if (!keys.exchange.take(message))
        return;
    wires_.scheduler.cancel(std::exchange(keys.question, 0));
    keys.asked = 0;
    if (!keys.exchange.done()) {
        ask(keys);
        return;
    }
    keys.own.emplace(keys.exchange.key(), std::uint8_t{0});
    let_in();
}

void AccessPoint::let_in() {
    if (std::exchange(station_, Station::Member) == Station::Member)
        return;
    network_.on_frame = [this](ByteSpan data) { from_network(data); };
    network_.attached(wires_.scheduler, NetLink::Turn{wires_.now, wires_.look});
}

void AccessPoint::let_go() {
    if (keys_ && keys_->question)
        wires_.scheduler.cancel(keys_->question);
    keys_.reset();
    if (std::exchange(station_, Station::Unknown) != Station::Member)
        return;
    network_.on_frame = nullptr;
    network_.detached();
    waits_.clear();
    groups_.clear();
}

void AccessPoint::from_console(AirFrame frame) {
    if (frame.kind() == AirKind::PowerSavePoll) {
        if (waits_.empty())
            return;
        AirFrame next = std::move(waits_.front());
        waits_.pop_front();
        if (!waits_.empty())
            next.data[1] |= AirFrame::kMore;
        send(std::move(next));
        return;
    }
    if (std::exchange(sleeps_, frame.has(AirFrame::kSleeps)) && !sleeps_)
        wakes();
    if (frame.kind() != AirKind::Data || !frame.has(AirFrame::kToNetwork))
        return;
    const bool is_secret = frame.has(AirFrame::kProtected);
    if (is_secret && !(keys_ && keys_->own && keys_->own->open(frame)))
        return;
    const ByteSpan body = frame.body();
    if (body.size() < kEthernetFollows.size() + 2)
        return;
    if (keys_ && std::ranges::equal(body.subspan(kEthernetFollows.size(), kKeyKind.size()), kKeyKind)) {
        answered(*keys_, body.subspan(kEthernetFollows.size() + kKeyKind.size()));
        return;
    }
    if (station_ != Station::Member || is_secret != keys_.has_value())
        return;
    Bytes out;
    add(out, frame.address(AirFrame::kThird));
    add(out, frame.address(AirFrame::kFrom));
    if (std::ranges::equal(body.first(kEthernetFollows.size()), kEthernetFollows)) {
        add(out, body.subspan(kEthernetFollows.size()));
    } else {
        out.insert(out.end(), {static_cast<std::uint8_t>(body.size() >> 8), static_cast<std::uint8_t>(body.size())});
        add(out, body);
    }
    network_.send(out);
}

// ---------------------------------------------------------------- what goes to the console

void AccessPoint::from_network(ByteSpan data) {
    if (data.size() < kEthernetHeader || waits_.size() + groups_.size() + out_.size() >= kMostWaiting)
        return;
    const auto kind = static_cast<std::uint16_t>(data[kEthernetKind] << 8 | data[kEthernetKind + 1]);
    Bytes body;
    if (kind >= kFirstKind) {
        add(body, kEthernetFollows);
        add(body, data.subspan(kEthernetKind));
    } else {
        const ByteSpan rest = data.subspan(kEthernetHeader);
        add(body, rest.first(std::min<std::size_t>(rest.size(), kind)));
    }
    AirAddress to{};
    std::ranges::copy(data.first(to.size()), to.begin());
    AirFrame out = frame(AirKind::Data, to, body);
    out.data[1] |= AirFrame::kFromNetwork;
    std::ranges::copy(data.subspan(to.size(), to.size()), out.data.begin() + AirFrame::kThird);
    const bool group = out.is_for_group();
    if (!group)
        out.rate = kFast;
    if (keys_ && keys_->own)
        (group ? keys_->group : *keys_->own).protect(out);
    if (sleeps_) {
        (group ? groups_ : waits_).push_back(std::move(out));
    } else {
        send(std::move(out));
    }
}

void AccessPoint::wakes() {
    for (AirFrame& frame : std::exchange(waits_, {}))
        send(std::move(frame));
}

void AccessPoint::beacon() {
    wires_.scheduler.schedule(kBeaconsApart, [this] { beacon(); });
    send(frame(AirKind::Beacon, kEverybody, description(true)));
    while (!groups_.empty()) {
        AirFrame next = std::move(groups_.front());
        groups_.pop_front();
        if (!groups_.empty())
            next.data[1] |= AirFrame::kMore;
        send(std::move(next));
    }
}

Bytes AccessPoint::description(bool in_beacon) const {
    Bytes out(8);  // the clock, for when it is sent
    add16(out, WifiNetwork::kBetweenBeacons);
    add16(out, abilities());
    out.insert(out.end(), {kName, static_cast<std::uint8_t>(WifiNetwork::kName.size())});
    add(out, bytes_in(WifiNetwork::kName));
    add(out, WifiNetwork::kRates);
    out.insert(out.end(), {kChannel, 1, WifiNetwork::kChannel});
    if (in_beacon) {
        // Every beacon is one that the sleepers listen to.
        out.insert(out.end(), {kMap, 4, 0, 1, groups_.empty() ? std::uint8_t{0} : kGroupWaits,
                               static_cast<std::uint8_t>(waits_.empty() ? 0 : 1u << kNumber)});
    }
    if (!master_.empty())
        add(out, WifiNetwork::kCiphers);
    return out;
}

std::uint16_t AccessPoint::abilities() const {
    return master_.empty() ? WifiNetwork::kOpen : WifiNetwork::kWithPassword;
}

// Not by chance, so that a run can be repeated.
Bytes AccessPoint::made_up(std::string_view name, std::size_t size) const {
    Bytes from(WifiNetwork::kAddress.begin(), WifiNetwork::kAddress.end());
    from.resize(from.size() + 8);
    wr64(from, WifiNetwork::kAddress.size(), wires_.now());
    return wpa2_expand(master_, name, from, size);
}

AirFrame AccessPoint::frame(AirKind kind, const AirAddress& to, const Bytes& body) {
    AirFrame out{.megahertz = kMegahertz, .data = {static_cast<std::uint8_t>(kind), 0, 0, 0}};
    add(out.data, to);
    add(out.data, WifiNetwork::kAddress);
    add(out.data, WifiNetwork::kAddress);
    add16(out.data, static_cast<std::uint16_t>(number_++ << 4));
    add(out.data, body);
    return out;
}

void AccessPoint::send(AirFrame frame) {
    out_.push_back(std::move(frame));
    if (out_.size() == 1)
        begin();
}

void AccessPoint::begin() {
    const AirFrame& frame = out_.front();
    if (frame.kind() == AirKind::Beacon || frame.kind() == AirKind::ProbeResponse) {
        const std::uint64_t clock = (wires_.now() - began_) / kMicrosecond;
        wr64(out_.front().data, AirFrame::kBody, clock);
    }
    wires_.later(kBetweenFrames + frame.takes(), [this] { sent(); });
}

void AccessPoint::sent() {
    const bool wants = !out_.front().is_for_group();
    const bool arrived = hears_(out_.front());
    if (wants && !arrived && ++tries_ < kTries) {
        begin();
        return;
    }
    if (wants)
        lost_ = arrived ? 0 : lost_ + 1;
    tries_ = 0;
    out_.pop_front();
    if (lost_ >= kMostLost) {
        lost_ = 0;
        let_go();
    }
    if (!out_.empty())
        begin();
}

}  // namespace vitaemu

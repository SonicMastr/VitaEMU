#include "hw/soc/dmac.h"

#include <algorithm>
#include <format>
#include <utility>
namespace vitaemu {

namespace {
constexpr std::uint32_t kEnd = 0xFFFFFFFF;    // no other tag
constexpr std::uint32_t kInterrupt = 0x1000;  // of a command: say when it is done
// These go through the caches: its source and target, and what it keeps between two pieces, to read and to write.
constexpr std::uint32_t kSourceCached = 0x01000000, kTargetCached = 0x02000000, kKeptCached = 0x04000000,
                        kKeepCached = 0x08000000;
constexpr std::uint32_t kTagsCached = 0x07FC0000;  // of a channel's coherency mask
// Bit 13 is in every command that was seen.
constexpr std::uint32_t kIgnored = kSourceCached | kTargetCached | kKeptCached | kKeepCached | 0x2000 | kInterrupt;
// Of the status: over because of an error, and which. Of the interrupts: for an error.
constexpr std::uint32_t kAborted = 2, kReadError = 0x10000, kWriteError = 0x20000, kTagError = 0x80000,
                        kErrorInterrupt = 2;
constexpr std::uint32_t kLength = 0x00FFFFFF;  // above it: addresses that wrap
constexpr std::uint32_t kAsks = 0x00FFC000;    // the devices that ask for each piece: 14-18 from, 19-23 to
// A tag that feeds a device's FIFO: its target stays put, and it goes in blocks of 64.
constexpr std::uint32_t kToFifo = 0x00100000, kStays = 0x40000000, kFifoBlock = 64;
// And one that empties it: its source stays put.
constexpr std::uint32_t kFromFifo = 0x00008000, kSourceStays = 0x04000000;
constexpr std::uint32_t kWraps = 5;  // the address wraps at 16 bytes: a device's port
constexpr unsigned kLongestChain = 65536;

// Of the ciphers and hashes: bits 0-2 which, 3-5 how, 6 DES, 7-9 the key, 10 and 11 which piece of a hash.
constexpr std::uint32_t kWhich = 7, kHow = 0x38, kDes = 0x40, kExternalKey = 0x80, kKey = 0x380, kHmac = 0x20;
constexpr std::uint32_t kAlone = 0, kChained = 0x08, kCounter = 0x20;  // how a cipher's blocks go together
constexpr std::uint32_t kCmac = 0x38;                                  // how, of a hash
constexpr std::uint32_t kFirst = 0x400, kMiddle = 0xC00, kLast = 0x800, kPiece = 0xC00;
constexpr std::uint32_t kOnePlace = 0x10000000;  // of a hash's length: its result goes to one place

// The hash that bits 3 and 4 of how name.
HashKind hash_kind(std::uint32_t how) {
    if (how & 0x10)
        return HashKind::Sha256;
    return how & 0x08 ? HashKind::Sha224 : HashKind::Sha1;
}

}  // namespace

Dmac::Dmac(unsigned number, Bus& bus, Diagnostics& diag, Scheduler& scheduler, std::function<Picoseconds()> now,
           Random* random)
    : name_("dmac " + std::to_string(number)),
      bus_(bus),
      diag_(diag),
      scheduler_(scheduler),
      now_(std::move(now)),
      random_(random),
      channels_(number == 4 ? 16 : 2),
      common_(number == 4 ? 0x800 : 0x100) {}

Dmac::~Dmac() {
    for (Channel& c : channels_)
        cancel(c);
}

// What a sound device has at its end of a tag; none: that end is memory.
std::optional<Addr> Dmac::source_port(const Tag& tag) {
    return tag.length >> 24 & 0xF ? std::optional<Addr>(tag.src) : std::nullopt;
}
std::optional<Addr> Dmac::target_port(const Tag& tag) {
    return tag.length >> 28 ? std::optional<Addr>(tag.dst) : std::nullopt;
}

Picoseconds Dmac::time_of(std::uint32_t command, Addr from, Addr to, std::uint32_t length) {
    // Measured on a dev kit with the driver's own copies and fills; the start is an assumption, too short to be seen
    // there
    enum { cached, memory, video };
    static constexpr unsigned kFill[3] = {1028, 399, 405};
    static constexpr unsigned kCopy[3][3] = {{5657, 5295, 3827}, {2569, 999, 1413}, {1030, 1641, 923}};
    static constexpr Picoseconds kStart = 200'000;
    const auto kind = [](Addr at, bool coherent) {
        if (at >> 27 == 0x2000'0000 >> 27)
            return video;
        return coherent ? cached : memory;
    };
    const auto target = kind(to, command & kTargetCached);
    return kStart + Picoseconds{length} *
                        ((command & 0x7F) == 0x0C ? kFill[target] : kCopy[kind(from, command & kSourceCached)][target]);
}

void Dmac::cancel(Channel& channel) {
    if (channel.event)
        scheduler_.cancel(std::exchange(channel.event, 0));
}

void Dmac::reset() {
    for (Channel& c : channels_) {
        cancel(c);
        c = Channel{};
    }
    settings_[0] = settings_[1] = 0;
    for (std::uint32_t& g : gates_)
        g = 0;
    lines();
}

std::uint32_t Dmac::asking() const {
    std::uint32_t channels = 0;
    for (std::size_t c = 0; c < channels_.size(); c++)
        channels |= (channels_[c].interrupt ? 1u : 0u) << c;
    return channels;
}

// A line for each channel; the one with sixteen has a line for each of its gates.
void Dmac::lines() {
    std::uint32_t levels = asking();
    if (channels_.size() == 16) {
        const std::uint32_t channels = std::exchange(levels, 0);
        for (unsigned gate = 0; gate < 4; gate++)
            levels |= (channels & gates_[gate] ? 1u : 0u) << gate;
    }
    const std::uint32_t changed = levels ^ levels_;
    levels_ = levels;
    for (unsigned line = 0; line < 4; line++) {
        if ((changed >> line & 1) && on_interrupt)
            on_interrupt(line, levels >> line & 1);
    }
}

void Dmac::stop(const Tag& tag, const char* why) {
    diag_.stop("unknown dma operation",
               std::format("{}: command 0x{:08x}, from 0x{:08x} to 0x{:08x}, length 0x{:08x}: {}", name(), tag.command,
                           tag.src, tag.dst, tag.length, why));
}

bool Dmac::run(Channel& channel, const Tag& tag) {
    lost_ = 0;
    if (carry_out(channel, tag))
        return true;
    if (lost_)
        fail(channel, tag, lost_);
    return false;
}

void Dmac::fail(Channel& channel, const Tag& tag, std::uint32_t how) {
    channel.error = kAborted | how;
    channel.failed = tag;
    channel.interrupt |= kErrorInterrupt;
}

// Whether that is an error on the bus, and not something this model lacks.
bool Dmac::nobody(Addr at, std::size_t size, bool write) {
    if (!on_unanswered)
        return false;
    const std::optional<Addr> hole = bus_.hole(at, size);
    if (!hole)
        return false;
    on_unanswered(*hole, write);
    lost_ = write ? kWriteError : kReadError;
    return true;
}

Via Dmac::via(std::uint32_t set) { return set ? Via::Caches : Via::Memory; }

bool Dmac::source(const Tag& tag, std::span<std::uint8_t> data) {
    return get(tag, tag.src, data, via(tag.command & kSourceCached));
}

bool Dmac::kept(const Tag& tag, std::span<std::uint8_t> data) {
    return get(tag, tag.iv, data, via(tag.command & kKeptCached));
}

bool Dmac::get(const Tag& tag, Addr at, std::span<std::uint8_t> data, Via via) {
    if (bus_.read_block(at, data, via))
        return true;
    if (!nobody(at, data.size(), false))
        stop(tag, "its source is not all memory");
    return false;
}

bool Dmac::carry_out(Channel& channel, const Tag& tag) {
    const std::uint32_t what = tag.command & ~kIgnored;
    if (keys && !(what & ~(kWhich | kHow | kDes | kKey | kPiece))) {
        if ((what & kWhich) == 1 || (what & kWhich) == 2)
            return cipher(channel, tag) && done(channel, tag);
        if ((what & kWhich) == 3 && !(what & kDes))
            return hash(channel, tag) && done(channel, tag);
    }
    if (what == kToFifo && (tag.length & ~kLength) == kStays)
        return fifo(tag) && done(channel, tag);
    if (what == kFromFifo && (tag.length & ~kLength) == kSourceStays)
        return from_fifo(tag) && done(channel, tag);
    if (tag.length & ~kLength)
        return stop(tag, "addresses that wrap are not modelled"), false;
    Bytes data(tag.length);
    if (what == 0x00) {
        if (!source(tag, data))
            return false;
    } else if (what == 0x0C) {
        for (std::size_t i = 0; i < data.size(); i++)
            data[i] = static_cast<std::uint8_t>(channel.fill >> 8 * (i & 3));
    } else if (what == 0x04 && random_) {
        data = random_->bytes(tag.length);
    } else {
        return stop(tag, "only a copy, a fill, random numbers, AES, DES, SHA and AES-CMAC are modelled"), false;
    }
    return target(tag, data) && done(channel, tag);
}

bool Dmac::fifo(const Tag& tag) {
    const std::uint32_t length = tag.length & kLength;
    if (tag.block != kFifoBlock << 16 || !length || length % kFifoBlock)
        return stop(tag, "only whole blocks of 64 bytes go to a device's FIFO"), false;
    Bytes data(length);
    if (!source(tag, data))
        return false;
    if (!on_fifo_write || !on_fifo_write(tag.dst, data))
        return stop(tag, "no device's FIFO is at its target"), false;
    return true;
}

bool Dmac::from_fifo(const Tag& tag) {
    const std::uint32_t length = tag.length & kLength;
    if (tag.block != kFifoBlock || !length || length % kFifoBlock)
        return stop(tag, "only whole blocks of 64 bytes come from a device's FIFO"), false;
    const std::optional<Bytes> data = on_fifo_read ? on_fifo_read(tag.src, length) : std::nullopt;
    if (!data)
        return stop(tag, "no device's FIFO has something at its source"), false;
    return target(tag, *data);
}

bool Dmac::target(const Tag& tag, ByteSpan data) { return put(tag, tag.dst, data, via(tag.command & kTargetCached)); }

bool Dmac::keep(const Tag& tag, ByteSpan data) { return put(tag, tag.iv, data, via(tag.command & kKeepCached)); }

bool Dmac::put(const Tag& tag, Addr at, ByteSpan data, Via via) {
    if (bus_.write_block(at, data, via))
        return true;
    if (!nobody(at, data.size(), true))
        stop(tag, "its target is not all memory");
    return false;
}

// The key of the size that the command names; empty if not all of it was ever written.
ByteSpan Dmac::key(const Channel& channel, const Tag& tag) const {
    const ByteSpan all = tag.command & kExternalKey ? ByteSpan(channel.external_key) : keys->key(tag.key);
    const std::size_t size = 8 + (tag.command >> 8 & 3) * 8;
    return all.first(all.size() < size ? 0 : size);
}

bool Dmac::cipher(const Channel& channel, const Tag& tag) {
    const std::uint32_t how = tag.command & kHow;
    const bool encrypt = (tag.command & kWhich) == 1;
    const bool des = tag.command & kDes;
    const std::size_t block = des ? 8 : 16;
    if ((how != kAlone && how != kChained && (how != kCounter || des)) || (tag.command & kPiece)) {
        return stop(tag,
                    "of the ciphers, only blocks by themselves, chained blocks and AES with a counter are modelled"),
               false;
    }
    const ByteSpan with = key(channel, tag);
    if (with.empty() || with.size() == (des ? 32u : 8u))
        return stop(tag, "a key slot that was never filled, or a key of a size that the cipher does not have"), false;
    if (!tag.length || tag.length % block || (tag.length & ~kLength))
        return stop(tag, "a cipher of something that is not whole blocks"), false;
    Bytes data(tag.length);
    Bytes chain(how == kAlone ? 0 : block);
    if (!source(tag, data) || (!chain.empty() && !kept(tag, chain)))
        return false;
    if (how == kCounter) {
        // The lowest byte is the first in memory: the drivers turn their counters round.
        std::ranges::reverse(chain);
        const Bytes out = aes_ctr_crypt(with, chain, data);
        std::uint64_t more = tag.length / block;
        for (std::size_t n = block; n-- > 0; more >>= 8)
            chain[n] = static_cast<std::uint8_t>(more += chain[n]);
        std::ranges::reverse(chain);
        return target(tag, out) && keep(tag, chain);
    }
    Bytes out;
    if (des) {
        out = encrypt ? des_encrypt(with, data, chain) : des_decrypt(with, data, chain);
    } else if (how == kAlone) {
        out = encrypt ? aes_ecb_encrypt(with, data) : aes_ecb_decrypt(with, data);
    } else {
        out = encrypt ? aes_cbc_encrypt(with, chain, data) : aes_cbc_decrypt(with, chain, data);
    }
    // What the next piece is chained to
    return target(tag, out) && (chain.empty() || keep(tag, ByteSpan(encrypt ? out : data).last(block)));
}

// Between two pieces the last block of the chain is in memory.
bool Dmac::cmac(const Channel& channel, const Tag& tag) {
    const std::uint32_t piece = tag.command & kPiece;
    const std::uint32_t length = tag.length & kLength;
    const bool goes_on = piece == kFirst || piece == kMiddle;
    const ByteSpan with = key(channel, tag);
    if (with.size() < 16)
        return stop(tag, "a key slot that was never filled, or a key of 64 bits"), false;
    if (!length || (tag.length & ~kLength & ~kOnePlace) || (goes_on && length % 16))
        return stop(tag, "a hash of nothing, or a piece that is not whole blocks"), false;
    Bytes data(length);
    Bytes chain(16);
    if (!source(tag, data) || ((piece == kMiddle || piece == kLast) && !kept(tag, chain)))
        return false;
    if (!goes_on)
        return target(tag, aes_cmac_end(with, chain, data));
    return keep(tag, ByteSpan(aes_cbc_encrypt(with, chain, data)).last(16));
}

// Between two pieces the state of the hash is in memory: eight words and the length.
bool Dmac::hash(const Channel& channel, const Tag& tag) {
    const std::uint32_t how = tag.command & kHow;
    const std::uint32_t piece = tag.command & kPiece;
    const std::uint32_t length = tag.length & kLength;
    const bool hmac = how & kHmac;
    const bool goes_on = piece == kFirst || piece == kMiddle;
    const HashKind kind = hash_kind(how);
    if (how == kCmac)
        return cmac(channel, tag);
    if ((how & 0x18) == 0x18)
        return stop(tag, "no such hash is known"), false;
    if (!length || (tag.length & ~kLength & ~kOnePlace) || (goes_on && length % 64))
        return stop(tag, "a hash of nothing, or a piece that is not whole blocks"), false;
    const ByteSpan with = hmac ? key(channel, tag) : ByteSpan();
    if (hmac && with.empty())
        return stop(tag, "a key slot that was never filled"), false;
    Bytes data(length);
    Bytes before(40);
    if (!source(tag, data) || (piece && !kept(tag, before)))
        return false;
    HashState state = hmac ? hmac_begin(kind, with) : hash_begin(kind);
    if (piece == kMiddle || piece == kLast) {
        state = hash_from(before);
        if (state.bytes % 64)
            return stop(tag, "a hash goes on from the middle of a block"), false;
    }
    if (!goes_on)
        return target(tag, hmac ? hmac_end(kind, state, with, data) : hash_end(kind, state, data));
    hash_blocks(kind, state, data);
    return keep(tag, hash_kept(state));
}

bool Dmac::done(Channel& channel, const Tag& tag) {
    if (tag.command & kInterrupt)
        channel.interrupt |= 1;
    return true;
}

bool Dmac::paced(const Tag& tag) { return channels_.size() == 16 && (tag.command & kAsks); }

// Frames up to `until` of the tag that is playing.
bool Dmac::move(Channel& channel, std::uint32_t until) {
    const Tag& tag = channel.playing;
    if (until <= channel.moved)
        return true;
    const std::uint32_t count = until - channel.moved;
    const std::uint32_t done = 4 * channel.moved;
    const std::optional<Addr> from = source_port(tag);
    const std::optional<Addr> to = target_port(tag);
    // At another rate only the first one's place counts: the others follow it.
    const std::uint64_t at = sound_frame(channel.began) + channel.before + channel.moved;
    if (from && to) {
        sound->pass(*from, *to, at, channel.rate, channel.before + channel.moved != 0, count);
        channel.moved = until;
        return true;
    }
    std::vector<SoundFrame> frames(count);
    Bytes data(std::size_t{4} * count);
    if (from) {
        frames = sound->take(*from, at, count);
    } else {
        if (!bus_.read_block(tag.src + done, data, via(tag.command & kSourceCached)))
            return stop(tag, "its source is not all memory"), false;
        for (std::size_t n = 0; n < 2 * std::size_t{count}; n++)
            frames[n / 2][n % 2] = static_cast<std::int16_t>(data[2 * n] | data[2 * n + 1] << 8);
    }
    if (to) {
        sound->give(*to, at, channel.rate, channel.before + channel.moved != 0, std::move(frames));
    } else {
        for (std::size_t n = 0; n < 2 * std::size_t{count}; n++) {
            data[2 * n] = static_cast<std::uint8_t>(frames[n / 2][n % 2]);
            data[2 * n + 1] = static_cast<std::uint8_t>(frames[n / 2][n % 2] >> 8);
        }
        if (!bus_.write_block(tag.dst + done, data, via(tag.command & kTargetCached)))
            return stop(tag, "its target is not all memory"), false;
    }
    channel.moved = until;
    return true;
}

// All transfers go on together: what a mixer gives is made of what it has been given by then.
void Dmac::catch_up(Picoseconds until, const Channel* over) {
    std::vector<Channel*> busy;
    for (Channel& c : channels_) {
        if (c.event) {
            busy.push_back(&c);
            until = std::min(until, c.ends);  // what comes behind it is not known yet
        }
    }
    if (busy.empty())
        return;
    const auto order = [this](const Channel* c) { return sound->order(source_port(c->playing)); };
    std::ranges::stable_sort(busy, [&](const Channel* a, const Channel* b) { return order(a) < order(b); });
    for (Channel* c : busy) {
        const std::uint32_t all = (c->playing.length & kLength) / 4;
        const std::uint64_t now = sound_frame(std::max(until, c->began)) - sound_frame(c->began);
        const std::uint64_t due = now * c->rate.frames / c->rate.of;
        if (!move(*c, c == over ? all
                                : static_cast<std::uint32_t>(
                                      std::min<std::uint64_t>(due > c->before ? due - c->before : 0, all))))
            return;
    }
}

void Dmac::start(Channel& channel, const Tag& tag) {
    const std::uint32_t length = tag.length & kLength;
    const std::uint32_t from = tag.length >> 24 & 0xF;
    const std::uint32_t to = tag.length >> 28;
    const bool goes_on = std::exchange(channel.event, 0) != 0;
    if ((tag.command & ~kIgnored & ~kAsks) || (from && from != kWraps) || (to && to != kWraps) || (!from && !to) ||
        !length || length % 4 || !sound) {
        stop(tag, "only what the sound devices ask for is modelled");
        return;
    }
    const std::optional<SoundRate> rate = sound->rate(source_port(tag), target_port(tag));
    if (!rate) {
        stop(tag, "no ports of sound devices, or one whose clock does not run");
        return;
    }
    if (goes_on && *rate == channel.rate) {
        channel.before += (channel.playing.length & kLength) / 4;
    } else {
        channel.began = goes_on ? channel.ends : now_();
        channel.before = 0;
    }
    channel.playing = tag;
    channel.rate = *rate;
    channel.moved = 0;
    // So many frames at 48,000 a second, and what is left of one.
    const std::uint64_t parts = (channel.before + length / 4) * rate->of;
    channel.ends =
        channel.began + sound_time(parts / rate->frames) + parts % rate->frames * sound_time(1) / rate->frames;
    const Picoseconds clock = scheduler_.now();
    channel.event = scheduler_.schedule(std::max(channel.ends, clock) - clock, [this, &channel, tag] {
        catch_up(channel.ends, &channel);
        if (diag_.stopped())
            return;
        if (tag.command & kInterrupt)
            channel.interrupt |= 1;
        chain(channel, next(channel));
        lines();
    });
    if (on_alarm_set)
        on_alarm_set();
}

// The tag behind the present one, which may have been added while that one was going on
std::uint32_t Dmac::next(const Channel& channel) const {
    std::uint8_t word[4];
    return bus_.read_block((channel.current & ~std::uint32_t{0x1F}) + 0x1C, word, via(channel.coherency & kTagsCached))
               ? rd32(ByteSpan(word, sizeof word), 0)
               : kEnd;
}

void Dmac::begin(Channel& channel, const Tag& tag, Picoseconds at, bool chained) {
    channel.ends = at + time_of(tag.command, tag.src, tag.dst, tag.length & kLength);
    const Picoseconds clock = scheduler_.now();
    channel.event = scheduler_.schedule(std::max(channel.ends, clock) - clock, [this, &channel, tag, chained] {
        channel.event = 0;
        if (run(channel, tag) && chained)
            chain(channel, next(channel), channel.ends);
        lines();
    });
    if (on_alarm_set)
        on_alarm_set();
}

// Bit 0 of a tag's address is set by the driver; it looks for the address as it wrote it.
void Dmac::chain(Channel& channel, std::uint32_t first, std::optional<Picoseconds> goes_on) {
    unsigned tags = 0;
    for (std::uint32_t at = first; at != kEnd; tags++) {
        std::uint8_t raw[0x20];
        Tag tag;
        const bool read = tags < kLongestChain &&
                          bus_.read_block(at & ~std::uint32_t{0x1F}, raw, via(channel.coherency & kTagsCached));
        if (!read && tags < kLongestChain && nobody(at & ~std::uint32_t{0x1F}, sizeof raw, false)) {
            channel.current = at;
            fail(channel, tag, kTagError);
            break;
        }
        if (!read) {
            tag.next = at;
            stop(tag, "a chain that does not end, or a tag that is not in memory");
            return;
        }
        const ByteSpan bytes(raw, sizeof raw);
        tag = Tag{rd32(bytes, 0),  rd32(bytes, 4),  rd32(bytes, 8),  rd32(bytes, 12),
                  rd32(bytes, 16), rd32(bytes, 20), rd32(bytes, 24), rd32(bytes, 28)};
        channel.current = at;
        if (paced(tag)) {
            start(channel, tag);
            return;
        }
        if (takes_time) {
            begin(channel, tag, goes_on.value_or(now_()), true);
            return;
        }
        if (!run(channel, tag))
            break;
        at = tag.next;
    }
    channel.event = 0;
}

std::uint32_t Dmac::read(Addr offset, unsigned size) {
    if (size != 4 || offset % 4)
        throw UnmappedOffset(name(), offset);
    if (offset < 0x80 * channels_.size()) {
        const Channel& c = channels_[offset / 0x80];
        switch (offset % 0x80) {
        case 0x00: return c.tag.src;
        case 0x04: return c.tag.dst;
        case 0x08: return c.tag.length;
        case 0x0C: return c.tag.command;
        case 0x10: return c.tag.key;
        case 0x14: return c.tag.iv;
        case 0x18: return c.tag.block;
        case 0x1C: return c.event ? 1 : 0;
        case 0x24: return c.event ? 1 : c.error;
        case 0x28: return c.interrupt;
        case 0x2C: return c.coherency;
        case 0x30: return c.iv_coherency;
        case 0x34: return c.fill;
        case 0x3C:
            if (random_)
                return rd32(random_->bytes(4), 0);
            break;
        case 0x40: return c.failed.src;
        case 0x44: return c.failed.dst;
        case 0x48: return c.failed.length;
        case 0x4C: return c.current;
        default: break;
        }
    } else if (offset == common_ || offset == common_ + 4) {
        return settings_[(offset - common_) / 4];
    } else if (channels_.size() == 16 && offset >= 0x900 && offset < 0x940) {
        const unsigned gate = (offset - 0x900) / 8;
        if (offset & 4)
            return gates_[gate];
        return gate < 4 ? asking() & gates_[gate] : 0;
    }
    throw UnmappedOffset(name(), offset);
}

void Dmac::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size != 4 || offset % 4)
        throw UnmappedOffset(name(), offset);
    if (offset < 0x80 * channels_.size()) {
        Channel& c = channels_[offset / 0x80];
        switch (offset % 0x80) {
        case 0x00: c.tag.src = value; return;
        case 0x04: c.tag.dst = value; return;
        case 0x08: c.tag.length = value; return;
        case 0x0C: c.tag.command = value; return;
        case 0x10: c.tag.key = value; return;
        case 0x14: c.tag.iv = value; return;
        case 0x18: c.tag.block = value; return;
        case 0x1C:
            catch_up_sound();
            cancel(c);
            c.error = 0;
            if ((value & 1) && paced(c.tag)) {
                stop(c.tag, "what a device asks for is modelled in a chain only");
            } else if ((value & 1) && takes_time) {
                begin(c, c.tag, now_(), false);
            } else if (value & 1) {
                run(c, c.tag);
            }
            lines();
            return;
        case 0x20:
            catch_up_sound();
            cancel(c);
            c.error = 0;
            if (value)  // 0 is no tag (docs/STANDINS.md, 319)
                chain(c, value);
            lines();
            return;
        case 0x28:
            c.interrupt &= ~value;
            lines();
            return;
        case 0x2C: c.coherency = value; return;
        case 0x30: c.iv_coherency = value; return;
        case 0x34: c.fill = value; return;
        default: break;
        }
    } else if (offset == common_ || offset == common_ + 4) {
        settings_[(offset - common_) / 4] = value;
        return;
    } else if (channels_.size() == 16 && offset >= 0x900 && offset < 0x940 && (offset & 4)) {
        gates_[(offset - 0x900) / 8] = value;
        lines();
        return;
    } else if (random_ && offset >= 0x200 && offset < 0x300 && !(offset & 0x40)) {
        for (unsigned n = 0; n < 4; n++) {
            channels_[(offset - 0x200) / 0x80].external_key[offset % 0x80 + n] =
                static_cast<std::uint8_t>(value >> 8 * n);
        }
        return;
    }
    throw UnmappedOffset(name(), offset);
}

}  // namespace vitaemu

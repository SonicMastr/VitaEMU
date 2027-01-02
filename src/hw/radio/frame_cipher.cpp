#include "hw/radio/frame_cipher.h"

#include <map>
#include <optional>
#include <utility>

#include "common/numbers.h"
#include "hw/radio/ccmp.h"

namespace vitaemu {

namespace {
enum Register : Addr {
    kControl = 0x00,
    kMode = 0x04,
    kKey = 0x08,
    kSource = 0x38,
    kDestination = 0x3C,
    kBlocks = 0x40,  // three of 16 bytes
    kSwitch = 0x1100,
};
constexpr unsigned kKeyWords = 4, kBlockWords = 12;

constexpr std::uint32_t kStart = 1u << 0, kFailed = 1u << 3, kDone = 3u << 8;  // control
constexpr std::uint32_t kEncrypts = 0x410, kDecrypts = 0x418;                  // mode, and the data's size above
constexpr unsigned kSizeShift = 16;
constexpr std::uint32_t kThisOne = 0x8000;  // switch

constexpr Picoseconds kForBlock = 50'000;

std::map<Addr, RegisterList::Kind> registers() {
    std::map<Addr, RegisterList::Kind> out;
    for (const Addr at : {kControl, kMode, kSource, kDestination, kSwitch})
        out[at] = RegisterList::Kind::ReadWrite;
    for (unsigned n = 0; n < kKeyWords; n++)
        out[kKey + 4 * n] = RegisterList::Kind::ReadWrite;
    for (unsigned n = 0; n < kBlockWords; n++)
        out[kBlocks + 4 * n] = RegisterList::Kind::ReadWrite;
    return out;
}
}  // namespace

FrameCipher::FrameCipher(RadioWires& wires, Bus& memories)
    : RegisterList("radio chip cipher", registers()), wires_(wires), bus_(memories) {}

void FrameCipher::write(Addr offset, unsigned size, std::uint32_t value) {
    const bool starts = offset == kControl && (value & kStart);
    RegisterList::write(offset, size, starts ? value & ~(kStart | kFailed | kDone) : value);
    tell();
    if (starts)
        start();
}

void FrameCipher::reset() {
    RegisterList::reset();
    if (event_)
        wires_.scheduler.cancel(std::exchange(event_, 0));
    tell();
}

void FrameCipher::tell() { wires_.irq(static_cast<unsigned>(RadioLine::Cipher), (peek(kControl) & kDone) != 0); }

Bytes FrameCipher::words(Addr from, unsigned count) const {
    Bytes out(std::size_t{count} * 4);
    for (unsigned n = 0; n < count; n++)
        wr32(out, std::size_t{n} * 4, peek(from + 4 * n));
    return out;
}

void FrameCipher::start() {
    const std::uint32_t way = peek(kMode) & 0xFFFF;
    if ((way != kEncrypts && way != kDecrypts) || peek(kSwitch) != kThisOne || event_) {
        cannot("the way " + hex_number(way) + " with the switch at " + hex_number(peek(kSwitch)));
        return;
    }
    const std::uint32_t blocks = kBlockWords / 4 + (peek(kMode) >> kSizeShift) / 16 + 1;
    event_ = wires_.later(blocks * kForBlock, [this, way] { finish(way == kDecrypts); });
}

void FrameCipher::finish(bool decrypts) {
    event_ = 0;
    Bytes data((peek(kMode) >> kSizeShift) + (decrypts ? kCcmCheck : 0));
    if (!bus_.read_block(peek(kSource), data)) {
        cannot("a frame at " + hex_number(peek(kSource)));
        return;
    }
    const Bytes key = words(kKey, kKeyWords);
    const Bytes first = words(kBlocks, kBlockWords);
    const std::optional<Bytes> out =
        decrypts ? ccm_decrypt(key, first, data) : std::optional(ccm_encrypt(key, first, data));
    if (out && !bus_.write_block(peek(kDestination), *out)) {
        cannot("a frame at " + hex_number(peek(kDestination)));
        return;
    }
    RegisterList::write(kControl, 4, peek(kControl) | kDone | (out ? 0 : kFailed));
    tell();
}

}  // namespace vitaemu

#include "hw/radio/wpa2.h"

#include <algorithm>
#include <utility>

#include "crypto/crypto.h"
#include "hw/board/wifi_network.h"

namespace vitaemu {

namespace {
constexpr std::size_t kHashSize = 20, kPiece = 8;

// A message
enum Field : std::size_t {
    kPacketKind = 1,
    kSize = 2,  // of what comes after it
    kDescriptor = 4,
    kInfo = 5,
    kKeySize = 7,
    kCount = 9,
    kNonce = 17,
    kGroupSent = 65,
    kCheck = 81,
    kDataSize = 97,
    kData = 99,
};
constexpr std::size_t kCheckSize = 16;
constexpr std::uint8_t kVersion = 2, kIsKey = 3, kOfWpa2 = 2;

// Information about it
constexpr std::uint16_t kAes = 2, kOfTwo = 1u << 3, kInstall = 1u << 6, kWantsAnswer = 1u << 7, kHasCheck = 1u << 8,
                        kSecure = 1u << 9, kIsWrapped = 1u << 12;
constexpr std::uint16_t kFirst = kAes | kOfTwo | kWantsAnswer, kSecond = kAes | kOfTwo | kHasCheck;
constexpr std::uint16_t kThird = kFirst | kHasCheck | kInstall | kSecure | kIsWrapped, kFourth = kSecond | kSecure;

// Numbers in it have their highest byte first.
template <std::size_t kBytes>
void put(Bytes& out, std::size_t at, std::uint64_t value) {
    for (std::size_t n = 0; n < kBytes; n++)
        out.at(at + n) = static_cast<std::uint8_t>(value >> 8 * (kBytes - 1 - n));
}
template <std::size_t kBytes>
std::uint64_t get(ByteSpan from, std::size_t at) {
    std::uint64_t out = 0;
    for (const std::uint8_t byte : sub(from, at, kBytes))
        out = out << 8 | byte;
    return out;
}

Bytes message(std::uint16_t info, std::uint64_t count, ByteSpan nonce, ByteSpan data) {
    Bytes out(kData);
    out[0] = kVersion;
    out[kPacketKind] = kIsKey;
    put<2>(out, kSize, kData - kDescriptor + data.size());
    out[kDescriptor] = kOfWpa2;
    put<2>(out, kInfo, info);
    put<2>(out, kKeySize, Wpa2Exchange::kKeySize);
    put<8>(out, kCount, count);
    std::ranges::copy(nonce, out.begin() + kNonce);
    put<2>(out, kDataSize, data.size());
    out.insert(out.end(), data.begin(), data.end());
    return out;
}
}  // namespace

Bytes wpa2_expand(ByteSpan key, std::string_view name, ByteSpan from, std::size_t size) {
    const HashState begun = hmac_begin(HashKind::Sha1, key);
    Bytes out;
    for (std::uint8_t part = 0; out.size() < size; part++) {
        Bytes text(name.begin(), name.end());
        text.push_back(0);
        text.insert(text.end(), from.begin(), from.end());
        text.push_back(part);
        const Bytes more = hmac_end(HashKind::Sha1, begun, key, text);
        out.insert(out.end(), more.begin(), more.end());
    }
    out.resize(size);
    return out;
}

Bytes wrap_key(ByteSpan key, ByteSpan data) {
    Bytes out(kPiece, 0xA6);
    out.insert(out.end(), data.begin(), data.end());
    std::uint8_t count = 0;
    for (unsigned round = 0; round < 6; round++) {
        for (std::size_t at = kPiece; at < out.size(); at += kPiece) {
            Bytes block(out.begin(), out.begin() + kPiece);
            const ByteSpan piece = ByteSpan(out).subspan(at, kPiece);
            block.insert(block.end(), piece.begin(), piece.end());
            block = aes_ecb_encrypt(key, block);
            block[kPiece - 1] ^= ++count;
            std::ranges::copy(ByteSpan(block).first(kPiece), out.begin());
            std::ranges::copy(ByteSpan(block).last(kPiece), out.begin() + static_cast<std::ptrdiff_t>(at));
        }
    }
    return out;
}

Wpa2Keys::Wpa2Keys(ByteSpan master, const AirAddress& one, const AirAddress& other, ByteSpan one_nonce,
                   ByteSpan other_nonce) {
    Bytes from;
    const auto add_in_order = [&from](ByteSpan a, ByteSpan b) {
        if (std::ranges::lexicographical_compare(b, a))
            std::swap(a, b);
        from.insert(from.end(), a.begin(), a.end());
        from.insert(from.end(), b.begin(), b.end());
    };
    add_in_order(one, other);
    add_in_order(one_nonce, other_nonce);
    constexpr std::ptrdiff_t kEach = Wpa2Exchange::kKeySize;
    const Bytes all = wpa2_expand(master, "Pairwise key expansion", from, 3 * kEach);
    check.assign(all.begin(), all.begin() + kEach);
    wrap.assign(all.begin() + kEach, all.begin() + 2 * kEach);
    frames.assign(all.begin() + 2 * kEach, all.end());
}

Bytes wpa2_check(ByteSpan key, Bytes message) {
    std::ranges::fill(std::span(message).subspan(kCheck, kCheckSize), std::uint8_t{0});
    Bytes out = hmac_end(HashKind::Sha1, hmac_begin(HashKind::Sha1, key), key, message);
    static_assert(kCheckSize <= kHashSize);
    out.resize(kCheckSize);
    return out;
}

Wpa2Exchange::Wpa2Exchange(Bytes master, const AirAddress& own, const AirAddress& other, Bytes nonce)
    : master_(std::move(master)), own_(own), other_(other), nonce_(std::move(nonce)) {}

Bytes Wpa2Exchange::question(ByteSpan group_key, std::uint64_t group_sent) {
    count_++;
    if (step_ == Step::Nonces)
        return message(kFirst, count_, nonce_, {});
    // The ciphers once more, so that nobody can have changed them on the way, and the group's key
    Bytes data(WifiNetwork::kCiphers.begin(), WifiNetwork::kCiphers.end());
    data.insert(data.end(), {0xDD, static_cast<std::uint8_t>(6 + group_key.size()), 0x00, 0x0F, 0xAC, 1, kGroupKey, 0});
    data.insert(data.end(), group_key.begin(), group_key.end());
    if (data.size() % kPiece != 0) {
        data.push_back(0xDD);
        data.resize((data.size() + kPiece - 1) / kPiece * kPiece);
    }
    Bytes out = message(kThird, count_, nonce_, wrap_key(keys_.wrap, data));
    wr64(out, kGroupSent, group_sent);
    std::ranges::copy(wpa2_check(keys_.check, out), out.begin() + kCheck);
    return out;
}

bool Wpa2Exchange::take(ByteSpan message) {
    const std::uint16_t wanted = step_ == Step::Nonces ? kSecond : kFourth;
    if (done() || message.size() < kData || message[kPacketKind] != kIsKey || get<2>(message, kInfo) != wanted ||
        get<8>(message, kCount) != count_)
        return false;
    const ByteSpan whole = message.first(std::min<std::size_t>(message.size(), kDescriptor + get<2>(message, kSize)));
    Wpa2Keys keys = keys_;
    if (step_ == Step::Nonces)
        keys = Wpa2Keys(master_, own_, other_, nonce_, message.subspan(kNonce, kNonceSize));
    if (!std::ranges::equal(wpa2_check(keys.check, Bytes(whole.begin(), whole.end())),
                            message.subspan(kCheck, kCheckSize)))
        return false;
    keys_ = std::move(keys);
    step_ = step_ == Step::Nonces ? Step::Group : Step::Done;
    return true;
}

}  // namespace vitaemu

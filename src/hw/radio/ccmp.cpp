#include "hw/radio/ccmp.h"

#include <algorithm>

#include "crypto/crypto.h"

namespace vitaemu {

namespace {
constexpr std::size_t kBlock = 16;
constexpr unsigned kNumberSize = 6;  // a frame's number, the highest byte first in the first block
constexpr std::size_t kHeader = 8;   // before the data: the number, the lowest byte first, and the key
constexpr std::uint8_t kHasNumber = 1u << 5;
constexpr unsigned kWhich = 6;

Bytes check_of(ByteSpan key, ByteSpan first, ByteSpan data) {
    Bytes all(first.begin(), first.end());
    all.insert(all.end(), data.begin(), data.end());
    all.resize((all.size() + kBlock - 1) / kBlock * kBlock);
    const Bytes chained = aes_cbc_encrypt(key, Bytes(kBlock), all);
    const ByteSpan last = ByteSpan(chained).last(kBlock).first(kCcmCheck);
    return {last.begin(), last.end()};
}

// The check has the counter's first block for itself.
Bytes counted(ByteSpan key, ByteSpan first, ByteSpan check, ByteSpan data) {
    Bytes counter(first.begin(), first.begin() + kBlock);
    counter[0] = 1;
    wr16(counter, kBlock - 2, 0);
    Bytes all(check.begin(), check.end());
    all.resize(kBlock);
    all.insert(all.end(), data.begin(), data.end());
    return aes128_ctr(key, counter, all);
}

// What goes into the check before the data: the number, and of the header what nobody may change on the way.
Bytes blocks_of(const AirFrame& frame, std::uint64_t number, std::size_t size) {
    Bytes out{0x59, 0};
    const auto add = [&out](ByteSpan more) { out.insert(out.end(), more.begin(), more.end()); };
    add(frame.address(AirFrame::kFrom));
    for (unsigned at = kNumberSize; at-- > 0;)
        out.push_back(static_cast<std::uint8_t>(number >> 8 * at));
    out.insert(out.end(), {static_cast<std::uint8_t>(size >> 8), static_cast<std::uint8_t>(size)});
    out.insert(out.end(), {0, static_cast<std::uint8_t>(AirFrame::kBody - 2)});
    constexpr std::uint8_t kChanges = 0x38;  // tried again, sleeps, has more
    out.insert(out.end(),
               {static_cast<std::uint8_t>(frame.data[0] & 0x8F), static_cast<std::uint8_t>(frame.data[1] & ~kChanges)});
    add(ByteSpan(frame.data).subspan(AirFrame::kTo, AirFrame::kSequence - AirFrame::kTo));
    out.push_back(frame.data[AirFrame::kSequence] & 0xF);
    out.resize(3 * kBlock);
    return out;
}
}  // namespace

Bytes ccm_encrypt(ByteSpan key, ByteSpan first, ByteSpan data) {
    Bytes out = counted(key, first, check_of(key, first, data), data);
    std::ranges::rotate(out, out.begin() + kBlock);
    out.resize(data.size() + kCcmCheck);
    return out;
}

std::optional<Bytes> ccm_decrypt(ByteSpan key, ByteSpan first, ByteSpan data) {
    if (data.size() < kCcmCheck)
        return std::nullopt;
    const ByteSpan body = data.first(data.size() - kCcmCheck);
    Bytes out = counted(key, first, data.last(kCcmCheck), body);
    const Bytes check(out.begin(), out.begin() + kCcmCheck);
    out.erase(out.begin(), out.begin() + kBlock);
    if (check != check_of(key, first, out))
        return std::nullopt;
    return out;
}

void CcmpKey::protect(AirFrame& frame) {
    frame.data[1] |= AirFrame::kProtected;
    const std::uint64_t number = ++sent_;
    const auto byte = [number](unsigned at) { return static_cast<std::uint8_t>(number >> 8 * at); };
    const Bytes body = ccm_encrypt(key_, blocks_of(frame, number, frame.body().size()), frame.body());
    frame.data.resize(AirFrame::kBody);
    frame.data.insert(frame.data.end(), {byte(0), byte(1), 0, static_cast<std::uint8_t>(which_ << kWhich | kHasNumber),
                                         byte(2), byte(3), byte(4), byte(5)});
    frame.data.insert(frame.data.end(), body.begin(), body.end());
}

bool CcmpKey::open(AirFrame& frame) {
    const ByteSpan body = frame.body();
    if (!frame.has(AirFrame::kProtected) || body.size() < kHeader + kCcmCheck || body[3] >> kWhich != which_)
        return false;
    const std::uint64_t number = rd16(body, 0) | std::uint64_t{rd32(body, 4)} << 16;
    const std::size_t size = body.size() - kHeader - kCcmCheck;
    const std::optional<Bytes> data = ccm_decrypt(key_, blocks_of(frame, number, size), body.subspan(kHeader));
    if (!data || number <= heard_)
        return false;
    heard_ = number;
    frame.data.resize(AirFrame::kBody);
    frame.data.insert(frame.data.end(), data->begin(), data->end());
    return true;
}

}  // namespace vitaemu

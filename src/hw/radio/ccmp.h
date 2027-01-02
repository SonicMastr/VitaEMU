// The cipher of WPA2's frames, CCMP (802.11, 12.5.3): AES that counts, and a check of 8 bytes over all that is in the
// frame. The radio chip has an engine for the first half of it (frame_cipher.h), the access point does all by itself.
#pragma once

#include <cstdint>
#include <optional>

#include "common/bytes.h"
#include "hw/radio/air_frame.h"

namespace vitaemu {

// With a key of 16 bytes. `first` are whole blocks that only the check covers; the first of them has the frame's
// number, with which the counting begins too. Encrypted, the check is behind the data.
inline constexpr std::size_t kCcmCheck = 8;
Bytes ccm_encrypt(ByteSpan key, ByteSpan first, ByteSpan data);
std::optional<Bytes> ccm_decrypt(ByteSpan key, ByteSpan first, ByteSpan data);  // none: the check is wrong

// A key that two have for their frames.
class CcmpKey final {
public:
    CcmpKey(Bytes key, std::uint8_t which) : key_(std::move(key)), which_(which) {}
    const Bytes& key() const { return key_; }
    std::uint64_t sent() const { return sent_; }  // the number of the last frame
    void protect(AirFrame& frame);
    bool open(AirFrame& frame);  // false: it is not of this key, or an old one

private:
    Bytes key_;
    std::uint8_t which_;
    std::uint64_t sent_ = 0, heard_ = 0;
};

}  // namespace vitaemu

// How an access point and who has joined it come to keys of their own from one that both know already, WPA2's exchange
// of four messages (802.11, 12.7.6), as the access point has it. The messages are those after the Ethernet kind 0x888E.
#pragma once

#include <cstdint>
#include <string_view>

#include "common/bytes.h"
#include "hw/radio/air_frame.h"

namespace vitaemu {

// As many bytes as are wanted, from a key, a name for what they are for, and what nobody else has (802.11, 12.7.1.2)
Bytes wpa2_expand(ByteSpan key, std::string_view name, ByteSpan from, std::size_t size);
// A key in a wrapping of AES (RFC 3394): whole pieces of 8 bytes, and 8 more
Bytes wrap_key(ByteSpan key, ByteSpan data);

// What the two get: for the check of the messages, for the group's key on its way, and for their frames
struct Wpa2Keys {
    Bytes check, wrap, frames;
    Wpa2Keys() = default;
    Wpa2Keys(ByteSpan master, const AirAddress& one, const AirAddress& other, ByteSpan one_nonce, ByteSpan other_nonce);
};
Bytes wpa2_check(ByteSpan key, Bytes message);  // whatever is where the check goes

class Wpa2Exchange final {
public:
    static constexpr std::uint8_t kGroupKey = 1;  // which of the four it is
    static constexpr std::size_t kNonceSize = 32, kKeySize = 16;

    Wpa2Exchange(Bytes master, const AirAddress& own, const AirAddress& other, Bytes nonce);
    Bytes question(ByteSpan group_key, std::uint64_t group_sent);  // the next message; if no answer comes, once more
    bool take(ByteSpan message);                                   // whether it answers that
    bool done() const { return step_ == Step::Done; }
    const Bytes& key() const { return keys_.frames; }

private:
    enum class Step : std::uint8_t { Nonces, Group, Done };

    Bytes master_;
    AirAddress own_, other_;
    Bytes nonce_;
    Wpa2Keys keys_;
    Step step_ = Step::Nonces;
    std::uint64_t count_ = 0;  // of the questions
};

}  // namespace vitaemu

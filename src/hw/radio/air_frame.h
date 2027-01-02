// A frame of 802.11 on its way through the air: from its control field on, without the check sequence at its end.
// Nobody disturbs another one there, and nothing gets lost on the way: docs/STANDINS.md, 441.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "common/bytes.h"
#include "core/scheduler.h"

namespace vitaemu {

using AirAddress = std::array<std::uint8_t, 6>;

// The first byte of the control field: type and subtype
enum class AirKind : std::uint8_t {
    AssociationRequest = 0x00,
    AssociationResponse = 0x10,
    ReassociationRequest = 0x20,
    ReassociationResponse = 0x30,
    ProbeRequest = 0x40,
    ProbeResponse = 0x50,
    Beacon = 0x80,
    Disassociation = 0xA0,
    Authentication = 0xB0,
    Deauthentication = 0xC0,
    PowerSavePoll = 0xA4,
    Data = 0x08,
    Null = 0x48,  // it only says whether who sent it sleeps
};
enum class AirType : std::uint8_t { Management, Control, Data };

struct AirFrame {
    // In its second byte
    static constexpr std::uint8_t kToNetwork = 1u << 0, kFromNetwork = 1u << 1, kSleeps = 1u << 4, kMore = 1u << 5,
                                  kProtected = 1u << 6;
    // Where the three addresses are, the sequence number and what comes after the header
    static constexpr std::size_t kTo = 4, kFrom = 10, kThird = 16, kSequence = 22, kBody = 24;
    static constexpr std::uint16_t kSlowest = 10;

    unsigned megahertz = 0;    // the middle of its channel
    unsigned rate = kSlowest;  // in units of 100 kbit/s
    Bytes data;

    AirKind kind() const { return AirKind{data[0]}; }
    AirType type() const { return AirType{static_cast<std::uint8_t>(data[0] >> 2 & 3)}; }
    bool has(std::uint8_t flag) const { return data[1] & flag; }
    AirAddress address(std::size_t at) const;
    bool is_for_group() const { return data[kTo] & 1; }
    ByteSpan body() const { return ByteSpan(data).subspan(kBody); }
    Picoseconds takes() const;  // from its beginning to its end
};

}  // namespace vitaemu

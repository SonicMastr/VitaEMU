// Thumb code of architecture v5T, said in ARM code: every Thumb instruction does what one ARM instruction does, but for
// the branches, which are left out here.
#pragma once

#include <cstdint>

namespace vitaemu::armv5 {

inline constexpr std::uint32_t kNotAnInstruction = 0xE7F0'00F0;  // one that will stay undefined

// Of a branch, and of what is no instruction: kNotAnInstruction.
std::uint32_t arm_for(std::uint16_t thumb);

}  // namespace vitaemu::armv5

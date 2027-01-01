// Notes a shader's instructions down for eight lanes, to be written as machine code (eight_code.h).
#pragma once

#include <span>

#include "hw/gpu/eight_code.h"
#include "hw/gpu/usse.h"

namespace vitaemu {

class UsseRecorder {
public:
    // The program's `sames` are where a machine has them from `at` on; those that are values are constants.
    UsseRecorder(EightCode& code, std::span<const UsseProgram::Same> sames, std::uint32_t at)
        : code_(code), sames_(sames), at_(at) {}

    // active: all ones for the lanes that take part, or EightCode::kNone if all do.
    void add(const UsseEights& op, EightCode::Value active) const;
    void add(const UsseEights& first, const UsseEights& second, EightCode::Value active) const;  // a pair

    EightCode::Value word(const UsseEights::From& from) const {
        if (from.step)
            return code_.there(from.at);
        const UsseProgram::Same& same = sames_[(from.at - at_) / (4 * EightCode::kLanes)];
        return same.is_register ? code_.load(from.at, false) : code_.same(same.value);
    }

private:
    EightCode& code_;
    std::span<const UsseProgram::Same> sames_;
    std::uint32_t at_;
};

}  // namespace vitaemu

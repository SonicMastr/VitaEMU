// What the caches of the ARM cores cost a program, learnt once and then known beforehand.
//
// ArmCaches knows how long a core waits for its memory and for wrongly guessed branches, but it has to be asked at
// each access, and a run then takes several times as long. Most of what a piece of code waits is a matter of what the
// code does. So one run with the caches notes the mean of it for every instruction that ran, and later runs without
// them add that to what the instruction takes. docs/hardware/cortex-a9.md, "Waits that are learnt".
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <unordered_map>
#include <vector>

#include "cpu/arm/arm_core.h"

namespace vitaemu {

class ArmWaits {
public:
    // What stands for an instruction: itself and those after it, without the addresses that move with the place where a
    // program is loaded, so that it is the same one in another run, and mostly in a program that was built again.
    static std::uint64_t key(const ArmInstruction& at);

    // Of a block of code as it was translated. The core counts both up.
    struct Block {
        std::uint64_t runs = 0;
        std::uint64_t waited = 0;  // parts of a clock
    };
    // To learn: `begin` as a block is translated, `add` for each instruction in it. The block stays where it is.
    Block& begin();
    void add(const ArmInstruction& at);
    // What has been learnt since the last time goes to what was known.
    void learn();

    // To use: how long this one waits, in parts of a clock. Over many instructions that is the mean as it was learnt;
    // one that is not known waits like the mean of all, of user code or of the kernel.
    unsigned share(const ArmInstruction& at) const;

    struct Mean {
        std::uint64_t ran = 0, waited = 0;  // instructions, and parts of a clock
    };
    std::size_t size() const { return known_.size(); }
    Mean all(bool privileged) const { return all_[privileged]; }

    // std::runtime_error if the file cannot be read or written, or is none.
    void load(const std::filesystem::path& file);
    void save(const std::filesystem::path& file) const;

private:
    // The same code is translated many times, also in shorter pieces where a run ends inside it. Each time is a block
    // of its own, and those with the same instructions share what these are.
    struct Code {
        bool privileged = false;
        std::vector<std::uint64_t> keys;
    };
    struct Translated {
        Block block;
        const Code* code = nullptr;  // null while it is being translated
    };
    void close();

    std::deque<Translated> blocks_;
    std::unordered_map<std::uint64_t, Code> codes_;
    Code open_;  // of the last block, as far as it has come
    std::unordered_map<std::uint64_t, Mean> known_;
    std::array<Mean, 2> all_;
};

}  // namespace vitaemu

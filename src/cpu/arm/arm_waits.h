// What the caches of the ARM cores cost a program, learnt once and then known beforehand.
//
// ArmCaches knows how long a core waits for its memory and for wrongly guessed branches, but it has to be asked at
// each access, and a run then takes several times as long. Most of what a piece of code waits is a matter of what the
// code does. So one run with the caches notes the mean of it for every instruction that ran, and later runs without
// them add that to what the instruction takes. docs/hardware/cortex-a9.md, "Waits that are learnt".
#pragma once

#include <cstdint>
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

    // To learn: `begin` as a block of code is translated, `add` for each instruction in it. The number is how often
    // it has run, which the core counts up.
    std::uint64_t* begin(const ArmInstruction& first);
    void add(const ArmInstruction& at);
    // The core has waited in a block, which may be null, for so many parts of a clock.
    void waited(std::uint64_t* block, std::uint64_t parts);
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
    struct Block {
        std::uint64_t runs = 0;  // the first: `begin` returns where it is
        std::uint64_t waited = 0;
        bool privileged = false;
        std::vector<std::uint64_t> keys;
    };
    std::unordered_map<std::uint64_t, Block> blocks_;  // what is in it stays where it is
    Block* open_ = nullptr;                            // the one that is being translated
    std::size_t at_ = 0;                               // how many of its instructions have come
    std::unordered_map<std::uint64_t, Mean> known_;
    Mean all_[2];
};

}  // namespace vitaemu

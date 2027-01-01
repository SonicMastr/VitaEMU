// Work on eight lanes of 32 bits at a time that is noted down first, then written as machine code
// (AVX2 or AVX-512: eight_x64.h, or NEON: eight_neon.h). What is noted is a list of values, each made of others by one
// instruction. On the way in the same value is made only once, what follows from constants alone is worked out, and of
// what is left in a register or in memory only the last one counts.
//
// The code goes over all lanes, EightCode::kLanes at a time: memory is counted in bytes from what rbx points to.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "common/simd.h"
#include "cpu/jit/x64_emitter.h"

namespace vitaemu {

enum class EightOp : std::uint8_t {
    // No instructions of their own
    Constant,
    Load,
    Rarely,
    Gather,
    // Of two values, in any order
    Add32,
    And,
    Or,
    Xor,
    Equal32,
    Min32,
    Max32,
    Multiply32,
    MultiplyWide,
    Add16,
    Add8,
    Equal16,
    MultiplyAdd16,
    MinBytes,
    MaxBytes,
    AddFloats,
    MultiplyFloats,
    // Of two values
    Sub32,
    Sub16,
    AndNot,
    Greater32,
    RightEach,
    LeftEach,
    RightSignedEach,
    MoveEach,  // to the left, or to the right by as much as it is below 0: up to 32; for ARM64 only, like these two
    MostUnsigned32,
    AboveUnsigned32,
    Shuffle8,
    MultiplyAddBytes,
    Pack32,
    Pack32Signed,
    Pack16,
    LowBytes,
    HighBytes,
    LowHalves,
    HighHalves,
    SubFloats,
    DivideFloats,
    MinFloats,
    MaxFloats,
    // Of two values and a number
    Blend32,
    Blend16,
    Insert,
    CompareFloats,
    // One or the other, as the highest bit of each byte or word of the third says
    ChooseBytes,
    ChooseWords,
    // For ARM64 only: the second one's bits where the third has ones, else the first one's
    ChooseBits,
    // For AVX-512 only, and put there by whoever writes the code: two of And, Or, Xor and AndNot in one. The number has
    // what comes of a bit of each value: its bit 4 for one of the first value alone, 2 of the second and 1 of the third
    Logic,
    // For ARM64 only, of two values and TurnLow of the second one: a product as the chip has it (chip_eights.inc) with
    // 16 more, over 2 to the number, which is 1 or 5
    Columns,
    // Of one value
    Abs32,
    ToFloats,
    ToWhole,
    CutToWhole,
    Root,
    FromHalves,
    Widen16,
    TurnLow,  // the low 18 bits, the last one first; for ARM64 only
    // Of one value and a number
    Round,
    Permute64,
    Right32,
    Left32,
    RightSigned32,
    Right64,
    Left64,
    Right16,
    ToHalves,
    Extract,
    kCount
};

class EightCode {
public:
    using Value = std::uint16_t;
    static constexpr Value kNone = 0xFFFF;
    static constexpr unsigned kLanes = kLanesAtOnce;  // that its code goes over: an eight, or two treated alike
    struct Words {
        alignas(32) std::array<std::uint32_t, 8> w{};
        bool operator==(const Words&) const = default;
    };
    // More than a list can hold, or than there is room for on the way.
    struct TooMuch {};

    // Values that do not fit in the registers go to `spare`, where so many of them have room.
    EightCode(std::uint32_t spare, unsigned room);

    Value constant(const Words& words);
    Value same(std::uint32_t word);
    // What is in memory before the code runs; each: 32 bytes further on for the next eight lanes, otherwise as many
    // lanes as kLanes have the same there.
    Value load(std::uint32_t at, bool each);
    Value gather(const void* table, Value index);
    Value make(EightOp op, Value a, Value b = kNone, Value c = kNone, std::uint32_t number = 0);
    // The lower 128 bits of a value, where only those count.
    Value low_half(Value v);
    // `slow` works a value out that is `usual` where there is nothing in mask, which hardly ever happens to
    // have anything. half: only its lower 128 bits count. What `slow` works with has to follow from mask,
    // usual and what kind of thing it is, so that the same one is found again.
    template <class Slow>
    Value rarely(Value mask, Value usual, bool half, const Slow& slow) {
        if (const Words* known = constant_of(mask))
            return nothing_in(*known, half) ? usual : slow();
        if (region_)  // it is slow already
            return slow();
        static char what;  // one for each kind of `slow`
        if (const Value before = rarely_before(mask, usual, &what); before != kNone)
            return before;
        begin_slow();
        const Value result = slow();
        return end_slow(mask, usual, half, result, &what);
    }

    const Words* constant_of(Value v) const {
        return nodes_[v].op == EightOp::Constant ? &constants_[nodes_[v].number] : nullptr;
    }
    // Of eight lanes in memory: what is there by now, and what is to be there.
    Value there(std::uint32_t at);
    void put(std::uint32_t at, Value value);
    bool is_put(std::uint32_t at) const { return now_.contains(at); }
    // Before anything is there: these words are 0, whatever memory says.
    void starts_as(std::uint32_t at, Value value) { starts_.insert_or_assign(at, value); }
    void forget(std::uint32_t at) { now_.erase(at); }  // nobody asks for what was put there

    // The constants, then the code, which expects the end of the lanes times 4 in r15 and jumps to `leave`.
    // The result is where it starts. Throws Emitter::OutOfRoom.
    const std::uint8_t* write(x64::Emitter& to, const std::uint8_t* leave);
    std::size_t size() const { return nodes_.size(); }

private:
    friend class EightWriter;
    struct Node {
        EightOp op{};
        bool half = false;         // of Rarely
        std::uint16_t region = 0;  // 0, or the number of the Rarely that it is for
        Value a = kNone, b = kNone, c = kNone;
        std::uint32_t number = 0;
        Value next = kNone;  // with the same hash
    };
    static bool nothing_in(const Words& words, bool half);
    static Words work_out(EightOp op, const Words& first, const Words& second, const Words& third,
                          std::uint32_t number);
    Value simpler(EightOp op, Value a, Value b, Value c, std::uint32_t number);
    Value add(const Node& node);
    Value halves_of(Value words, bool high);
    void begin_slow() { region_ = ++regions_; }
    Value end_slow(Value mask, Value usual, bool half, Value result, const void* what);
    Value rarely_before(Value mask, Value usual, const void* what) const;

    std::vector<Node> nodes_;
    std::vector<Words> constants_;
    std::vector<const void*> tables_;
    struct KnownRarely {
        const void* what;
        Value mask, usual, value;
    };
    std::vector<KnownRarely> known_rarely_;
    std::array<Value, 1024> first_{};  // by hash
    std::unordered_map<std::uint32_t, Value> now_, starts_;
    std::vector<std::uint32_t> order_;  // of now_
    std::uint16_t region_ = 0, regions_ = 0;
    std::uint32_t spare_;
    unsigned room_;
};

}  // namespace vitaemu

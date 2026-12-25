// The shader processor of the GPU: programs of 64-bit instructions over registers of 32
// bits, which hold one 32-bit value, two 16-bit floats or four bytes. A program is decoded
// once, then run for up to 64 vertices or pixels at a time. docs/hardware/gpu.md.
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "hw/gpu/gpu_memory.h"
#include "hw/gpu/texture.h"

namespace vitaemu {

// Where the code of the GPU is: an address of a program names one of these and an offset.
using CodeBases = std::array<std::uint32_t, 16>;

struct UsseOperand {
    enum class Bank : std::uint8_t { Temporary, Output, Primary, Secondary, Internal, Constant, Immediate };
    Bank bank = Bank::Temporary;
    std::uint8_t reg = 0;                              // counts 32-bit registers; internal ones have four channels
    std::array<std::uint8_t, 4> swizzle{0, 1, 2, 3};  // for each channel: 0-3 a channel of the source, then 0, 1, 2 and 0.5
    bool negate = false, absolute = false;             // where bits are worked on, negate turns every one of them
    // Of four bytes: whether they are of 10-bit fixed point instead, and whether what counts of
    // the colour, or of the alpha, is what it lacks to 1.
    bool ten = false, less_colour = false, less_alpha = false;
    std::uint32_t value = 0;                           // of an immediate
};

// The first eight are numbered as a pack writes them.
enum class UsseFormat : std::uint8_t { U8, S8, O8, U16, S16, F16, F32, C10, S32, U32 };

struct UsseInstruction {
    enum class Operation : std::uint8_t {
        Mad, Mul, Add, Fraction, SlopeX, SlopeY, Min, Max, Dot, Move, Reciprocal, ReciprocalRoot, Log2, Exp2,  // of floats
        Choose,                             // the second or the third, by a test of the first
        Test,                               // sets a predicate by a test of the first, or of it and the second
        CompareMask,                        // the same test, written as all ones or none
        Select,                             // the second or the third of whole numbers, element by element
        Kill,                               // the pixels that reach it are not drawn
        Depth,                              // the depth of the pixel is the first source
        Mad32, Mad16,                       // of whole numbers: a * b + c, of one half of b, or of halves
        Pack, And, Or, Xor, ShiftLeft, RotateLeft, ShiftRight, ShiftRightSigned, MadShort, Blend, Texture,
        MadFour,                            // a * b + c of four bytes each
        Load,                               // words of memory: where, and offset
        Store,                              // a word to the memory that is each instance's own
        Branch                              // go on at instruction `offset`
    };
    Operation operation;
    // Only where this predicate is true, or is not: 0-3, or -1 for everywhere.
    std::int8_t when = -1;
    bool unless = false;
    bool with_next = false;    // both of a pair read what was there before either wrote
    bool single = false;       // one value, for all the channels that are written
    UsseFormat from = UsseFormat::F32, to = UsseFormat::F32;
    std::uint8_t mask = 15;    // the channels of the target that are written
    std::uint8_t repeat = 1;   // once for each of as many registers
    std::uint8_t channels = 4; // that a dot product sums, or that a load reads
    // A test: zero (1) or not (2), below zero (1) or above (2); one of them, or both.
    std::uint8_t zero = 0, sign = 0;
    bool both = false;
    // What a test makes of its operands before it tests.
    enum class Alu : std::uint8_t { First, Sum, Difference, Product, And, Or, Xor, ShiftLeft, ShiftRight, ShiftRightSigned, RotateLeft };
    Alu alu = Alu::First;
    bool by_byte = false;      // a choice of which each channel is tested in its own byte of one register
    // What a mask is written as: a byte for each channel, all in one register; all ones; the number 1.
    enum class Marks : std::uint8_t { Bytes, Ones, One } marks = Marks::Bytes;
    bool high = false;         // of Mad32 the second half; of Mad16 the high half of the first number
    bool second_high = false;  // of Mad16, the high half of the second
    bool is_signed = false;    // of Mad16
    std::uint8_t predicate = 0;
    enum class Detail : std::uint8_t { Neighbours, Bias, Level, Slopes } detail = Detail::Neighbours;  // whether a texture is shown smaller
    std::uint8_t dimension = 2;  // of the coordinates of a texture: 1, 2, or 3 of a cube map
    bool partial = false;        // a query of fewer than four channels
    bool local = false;          // of a load: each instance has its own
    std::uint8_t texture = 0;  // which of those that the program reads
    std::uint32_t offset = 0;
    bool normalize = false;
    UsseOperand target;
    std::array<UsseOperand, 3> source;
    // A blend: what each side's colour and alpha are multiplied by, and how the sides meet.
    struct Factor {
        // Saturated: the first alpha, or what the second lacks to 1 if that is less. The third is only a factor.
        enum class Of : std::uint8_t { Zero, FirstColour, SecondColour, FirstAlpha, SecondAlpha, Saturated, ThirdColour, ThirdAlpha } of = Of::Zero;
        bool inverted = false;
    };
    std::array<Factor, 2> colour, alpha;
    std::uint8_t colour_meets = 0, alpha_meets = 0;  // add, subtract, the smaller, the larger
    // Of MadFour: the colour that is added is the third source's, the first's, or the alpha of
    // either; its alpha is the third source's or the first's. And the result is held at the largest.
    std::uint8_t adds_colour = 0;
    bool adds_first_alpha = false, held = false;
    // Whether a blend is of bytes alone, and of two sources as they are: the usual one.
    bool blends_bytes() const {
        const auto simple = [](const Factor& f) { return f.of < Factor::Of::Saturated; };
        return !target.ten && !source[0].ten && !source[1].ten && !source[0].less_colour && simple(colour[0]) && simple(colour[1]) && simple(alpha[0]) && simple(alpha[1]);
    }

    // Whether what is not a number keeps its bits: 16-bit floats that are only moved
    bool moves_halves() const { return (operation == Operation::Move || operation == Operation::Choose) && from == UsseFormat::F16 && to == UsseFormat::F16; }
    // Whether a pack finds its third and fourth channel in the second source: two registers have
    // room for two 32-bit floats. An internal register has all four of them.
    bool two_sources() const { return operation == Operation::Pack && from == UsseFormat::F32 && source[0].bank != UsseOperand::Bank::Internal; }
};

// An instruction for eight lanes at a time: what does it, and where its numbers are, counted in
// bytes from the start of the machine that runs it.
struct UsseEights {
    // How two 16-bit floats are taken out of one register: the low half first, the low or the
    // high one twice, or the high half first.
    enum Twos : std::uint8_t { kAsTheyAre, kLowTwice, kHighTwice, kTurned };
    using Kernel = void (*)(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes);
    struct From {
        std::uint32_t at = 0;
        std::uint8_t step = 4;              // bytes from a lane to the next; 0: the same eight words for all
        std::uint8_t half = 0;              // 0: whole words; 1, 2: 16-bit floats in the low, the high halves; or Twos
        std::uint32_t keep = ~0u, flip = 0; // the bits that stay, then those that change
    };
    struct To {
        std::uint32_t at = 0;
        std::uint8_t half = 0;              // as above; 3: this channel and the next. Of a byte, its first bit
        std::uint8_t channel = 0;           // of those that are computed
    };
    Kernel kernel = nullptr;                // none: not one of those that can be done so
    bool apart = false;                     // one of a pair: it is only computed
    bool of_bytes = false;                  // it writes only these bits of one register
    std::uint8_t computed = 0, stored = 0, sources = 0;
    std::array<From, 12> from{};            // three for each channel, or two of them, or register that is computed; so many of them count
    std::array<To, 4> to{};
    std::uint32_t bits = 0;                 // that are written, of bytes
    float scale = 1.0f;
    std::array<std::array<UsseInstruction::Factor, 2>, 2> factors{};  // of a blend: colour, alpha
    std::array<std::uint8_t, 2> meets{};
};

inline constexpr unsigned kUsseRegisters = 128 + 20;  // room for what starts at the last one

struct UsseProgram {
    std::vector<UsseInstruction> instructions;
    std::vector<UsseEights> eights;  // one for each, or none at all
    struct Same {                    // the same for all lanes: a secondary register, or a value
        bool is_register;
        std::uint32_t value;
        bool operator==(const Same&) const = default;
    };
    std::vector<Same> sames;
    bool internals = true;     // it uses the internal registers
    unsigned temporaries = 0;  // how many it uses
    unsigned primaries = kUsseRegisters;  // and none from this one on
    unsigned textures = 0;     // how many of its instructions read one
    bool splits = false;       // it branches, or does something only for some of the lanes

    // If each instruction is one of `eights` and is done for all lanes: those that are left to do,
    // and where the first two output registers are found then. UsseMachine::settle leaves out
    // what does not differ from lane to lane.
    bool direct = false;
    std::vector<UsseEights> steps;
    struct Result {
        std::uint32_t at = 0;     // as in UsseEights
        bool same = false;        // `value` for all lanes, and nothing in the machine
        bool untouched = false;   // what was there before
        bool needs_there = true;  // it depends on what was there before
        std::uint32_t value = 0;
    };
    std::array<Result, 2> results{};
};

struct UsseCode {  // words that lie together
    std::uint32_t at;
    std::vector<std::uint32_t> words;
};
// Throws GpuUnknown for an instruction that is not known, GpuFault for code that is not there.
// A secondary program computes what stays the same for all pixels: what it calls primary
// registers are the secondary ones.
// code: gets every word that was read, piece by piece.
UsseProgram read_usse(GpuView& memory, const CodeBases& bases, std::uint32_t program, bool secondary, std::vector<UsseCode>* code = nullptr);
std::uint32_t usse_address(const CodeBases& bases, std::uint32_t program);

// 16-bit floats, in the low or the high half of each word.
void from_halves(const std::uint32_t* words, unsigned half, float* out, unsigned count);
std::uint32_t to_half(float value);
void to_halves(const float* values, std::uint32_t* out, unsigned count);  // in the low half
// What a sum, a product, a quotient or a root is that is not a number: always the same one.
inline constexpr std::uint32_t kNotANumber = 0x7FFF'FFFF;
// The same as an instruction gives them: what is 65536 or more, but not infinite, is the largest
// one, while what only rounds up to that is infinite; what is not a number has all the bits set
// below its sign.
std::uint32_t to_shader_half(float value);
void to_shader_halves(const float* values, std::uint32_t* out, unsigned count);
float from_half(std::uint32_t half);

class UsseMachine {
public:
    static constexpr unsigned kLanes = 64;  // of pixels: up to four pieces of 8 x 2 (lanes.h)
    static constexpr unsigned kRegisters = kUsseRegisters;
    using Register = std::array<std::uint32_t, kLanes>;
    using Uniforms = std::array<std::uint32_t, kRegisters>;

    alignas(32) std::array<Register, kRegisters> temporary{}, primary{};
    alignas(32) std::array<Register, kRegisters> output{};

    // Looks up what there is of a program once it is read. A program runs without it as well.
    static void prepare(UsseProgram& program);
    // Once it is known what is the same for all lanes: does what follows from that alone, on this
    // machine, and takes it out of the program.
    void settle(UsseProgram& program, const Uniforms& uniforms);
    const std::uint32_t* result(const UsseProgram& program, unsigned word) const {
        return reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::byte*>(this) + program.results[word].at);
    }
    // textures is what each instruction that reads one reads, in their order; memory is for loads.
    // Without neighbours, for vertices or what is no whole piece, the level of a texture is 0.
    void run(const UsseProgram& program, Uniforms& secondary, const std::vector<const Texture*>& textures, unsigned lanes, GpuView* memory = nullptr,
             bool neighbours = true);
    bool killed(unsigned lane) const { return killed_[lane] != 0; }  // by the last run
    // The depth that the last run gave a pixel in place of its own, if it did.
    bool replaced(unsigned lane, float& depth) const {
        if (deep_[lane])
            depth = std::bit_cast<float>(depth_[lane]);
        return deep_[lane] != 0;
    }

private:
    using Values = std::array<float, kLanes>;
    using Results = std::array<Values, 4>;
    void step(const UsseProgram& program, std::size_t number, const std::vector<const Texture*>& textures);
    void run_apart(const UsseProgram& program, const std::vector<const Texture*>& textures);
    static bool look_up(UsseProgram& program, std::size_t number, UsseEights& out);
    static void find_results(UsseProgram& program, bool leaves_out);
    static std::uint32_t same_word(const UsseOperand& operand, unsigned offset);  // of a constant
    void load(const UsseOperand& operand, UsseFormat format, unsigned channel, float* out) const;
    void store(const UsseInstruction& op, const Results& from);  // which are of its `to`
    void put(std::uint32_t* to, const std::uint32_t* from, std::uint32_t bits = ~0u) const;
    void compute(const UsseInstruction& op);
    void test(const UsseInstruction& op);
    void judge(const UsseInstruction& op, unsigned channel, Register& out) const;  // all ones where the test holds
    void compare_mask(const UsseInstruction& op);
    void select(const UsseInstruction& op);
    void mad_short(const UsseInstruction& op);
    void mad_four(const UsseInstruction& op);
    void mad_whole(const UsseInstruction& op);
    void load_memory(const UsseInstruction& op);
    void local_memory(const UsseInstruction& op);
    const std::uint32_t* words(const UsseOperand& operand, unsigned offset, Register& scratch) const;
    std::uint32_t* target(const UsseOperand& operand, unsigned offset);
    void pack(const UsseInstruction& op);
    void bits(const UsseInstruction& op);
    void blend(const UsseInstruction& op);
    void blend_any(const UsseInstruction& op);
    void move_whole(const UsseInstruction& op);
    // The four channels of what is bytes, or 10-bit fixed point, as whole numbers.
    using Fours = std::array<std::array<std::int32_t, kLanes>, 4>;
    void load_four(const UsseOperand& operand, Fours& out) const;
    void store_four(const UsseOperand& operand, unsigned mask, const Fours& from);
    void texture(const UsseInstruction& op, const Texture& from);

    static constexpr unsigned kSames = 64;
    alignas(32) std::array<std::array<std::uint32_t, 8>, kSames> same_{};
    alignas(32) std::array<std::array<Values, 4>, 4> internal_{};
    alignas(32) Results result_{}, held_{};
    alignas(32) Register active_{};      // all ones for the lanes that take part, when not all do
    std::array<Register, 4> predicate_{};
    Register killed_{}, deep_{}, depth_{};
    bool all_ = true, neighbours_ = true, marked_ = false;  // marked_: some of killed_ or deep_ are not 0
    const UsseInstruction* pending_ = nullptr;  // the first of a pair: its result is in held_
    Uniforms* secondary_ = nullptr;
    std::unordered_map<std::uint64_t, std::uint32_t> local_;  // by address and lane
    GpuView* memory_ = nullptr;
    unsigned lanes_ = 0;
};

// How large a texture is shown at each pixel, by the places of its neighbours.
void levels_of(const Texture& texture, const float* u, const float* v, float* levels, unsigned lanes);
void cube_levels_of(const Texture& texture, const float* x, const float* y, const float* z, float* levels, unsigned lanes);

}  // namespace vitaemu

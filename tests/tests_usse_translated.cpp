// Shaders as machine code of the PC: whatever a program does, it does the same as when it is interpreted.
#include <algorithm>
#include <memory>
#include <string>
#include <utility>

#include "hw/gpu/eight_code.h"
#include "hw/gpu/lanes.h"
#include "hw/gpu/usse.h"
#include "hw/gpu/usse_translator.h"
#include "random_shaders.h"
#include "test_util.h"

namespace vitaemu {

namespace {
using Operation = UsseInstruction::Operation;
using Bank = UsseOperand::Bank;
constexpr unsigned kUsed = 20;  // registers of each kind, as many as the programs reach

// Two machines with the same numbers in them: one translates a program at once, the other never does.
struct Both {
    std::unique_ptr<UsseMachine> translated = std::make_unique<UsseMachine>(), plain = std::make_unique<UsseMachine>();
    UsseMachine::Uniforms uniforms{};
    unsigned pieces = 0, code = 0, whole = 0;

    void fill(RandomShaders& shaders, bool halves) {
        for (unsigned reg = 0; reg < kUsed; reg++) {
            uniforms[reg] = shaders.number(halves);
            for (unsigned n = 0; n < UsseMachine::kLanes; n++) {
                translated->temporary[reg][n] = plain->temporary[reg][n] = shaders.number(halves);
                translated->primary[reg][n] = plain->primary[reg][n] = shaders.number(halves);
                translated->output[reg][n] = plain->output[reg][n] = shaders.number(halves);
            }
        }
    }
    void run(UsseProgram& program, unsigned lanes, const std::string& what) {
        const unsigned before = std::exchange(UsseRuns::patience_by_default, 0u);
        UsseMachine::prepare(program);
        UsseRuns::patience_by_default = before;
        translated->run(program, uniforms, {}, lanes);
        const UsseTranslation* const made = program.runs->again(program);
        UsseMachine::translated_by_default = false;
        plain->run(program, uniforms, {}, lanes);
        UsseMachine::translated_by_default = true;
        if (made) {
            pieces += static_cast<unsigned>(made->pieces.size());
            whole += made->whole;
            for (const auto& piece : made->pieces)
                code += piece.code[0] != nullptr;
        }
        const auto same = [&](const auto& a, const auto& b, const char* name) {
            for (unsigned reg = 0; reg < kUsed; reg++) {
                for (unsigned n = 0; n < lanes; n++) {
                    if (a[reg][n] != b[reg][n]) {
                        throw TestFailure(what + ": " + name + std::to_string(reg) + " of lane " + std::to_string(n) +
                                          " is " + std::to_string(a[reg][n]) + ", not " + std::to_string(b[reg][n]));
                    }
                }
            }
        };
        same(translated->output, plain->output, "output ");
        same(translated->primary, plain->primary, "primary ");
        if (program.branches)  // else nobody asks for them once it is done
            same(translated->temporary, plain->temporary, "temporary ");
        for (unsigned n = 0; n < lanes; n++) {
            CHECK(translated->killed(n) == plain->killed(n));
            float depths[2] = {};
            CHECK(translated->replaced(n, depths[0]) == plain->replaced(n, depths[1]) &&
                  gpu_test::bits(depths[0]) == gpu_test::bits(depths[1]));
        }
    }
};

void add_some(UsseProgram& program, RandomShaders& shaders, bool halves, unsigned count, int when = -1,
              bool unless = false) {
    for (unsigned k = 0; k < count; k++) {
        UsseInstruction i = shaders.instruction(halves, k && program.instructions.back().with_next, k + 1 < count);
        if (k && program.instructions.back().with_next && !RandomShaders::computes(i))
            program.instructions.back().with_next = false;  // only what computes is one of a pair
        i.when = static_cast<std::int8_t>(when);
        i.unless = unless;
        program.instructions.push_back(i);
    }
}

UsseInstruction copy_of(Bank to, unsigned target, Bank from, unsigned source, unsigned count = 1) {
    UsseInstruction i{};
    i.operation = Operation::Or;
    i.repeat = static_cast<std::uint8_t>(count);
    i.target.bank = to;
    i.target.reg = static_cast<std::uint8_t>(target);
    i.source[0].bank = from;
    i.source[0].reg = static_cast<std::uint8_t>(source);
    i.source[1].bank = Bank::Immediate;
    return i;
}

UsseInstruction test_of(unsigned predicate, unsigned primary) {  // whether a primary register is below 0
    UsseInstruction i{};
    i.operation = Operation::Test;
    i.source[0].bank = Bank::Primary;
    i.source[0].reg = static_cast<std::uint8_t>(primary);
    i.sign = 1;
    i.both = true;
    i.predicate = static_cast<std::uint8_t>(predicate);
    return i;
}

// Each instruction for eight lanes gives what is worked out of constants, whichever register its operands and its
// result are in.
TEST(gpu_eight_code_each) {
    if (!UsseTranslator::possible())
        throw TestSkip("nothing is translated on this PC");
    using Op = EightOp;
    using Value = EightCode::Value;
    using Words = EightCode::Words;
    constexpr std::uint32_t kSpecial[] = {0,           0x8000'0000, 0x3F80'0000, 0xBF80'0000, 0x7F80'0000,
                                          0xFF80'0000, 0x7FC0'0000, 0x7FFF'FFFF, 0x4F00'0000, 0xCF00'0000,
                                          0x4EFF'FFFF, 0xCF00'0001, 0x3F00'0000, 0x3FC0'0000, 0x0000'7C00,
                                          0x0000'03FF, 0x3C00'BC00, 0x0080'8000, 0x8000'7FFF, 0xFFFF'FFFF};
    RandomShaders shaders(25);
    const FlushDenormals flush;
    const CodeMemory memory(1 << 20);
    struct Machine {
        alignas(32) Words in[3][2], out[2][2], spare[EightCode::kLanes];
    };
    const auto number = [&](bool small) -> std::uint32_t {
        const std::uint32_t any = shaders.below(1 << 16) << 16 | shaders.below(1 << 16);
        const unsigned kind = shaders.below(4);
        if (small)
            return shaders.below(40);
        if (kind == 0)
            return kSpecial[shaders.below(static_cast<unsigned>(std::size(kSpecial)))];
        return kind == 1 ? (any & 0x81FF'FFFF) | 0x3E00'0000 : any;
    };
    const auto operands_of = [](Op op) {
        if (op <= Op::CompareFloats)
            return 2;
        return op <= Op::Columns ? 3 : 1;
    };
    const auto number_with = [&](Op op) -> std::uint32_t {
        constexpr std::uint32_t kCompare[] = {0, 3, 0x11, 0x19, 0x1D};
        if (op == Op::CompareFloats)
            return kCompare[shaders.below(5)];
        if (op == Op::Round || op == Op::Insert || op == Op::Extract)
            return 1;
        if (op == Op::ToHalves)
            return 0;
        if (op == Op::Columns)
            return shaders.below(2) ? 5 : 1;
        if (op >= Op::Right32 && op <= Op::Right16)
            return 1 + shaders.below(op == Op::Right16 ? 15 : 31);
        return shaders.below(256);
    };
    for (unsigned round = 0; round < 40; round++) {
        for (auto op = Op::Add32; op < Op::kCount; op = static_cast<Op>(static_cast<unsigned>(op) + 1)) {
#ifndef __aarch64__
            if (op == Op::Columns || op == Op::TurnLow || op == Op::ChooseBits ||
                (op >= Op::MoveEach && op <= Op::AboveUnsigned32))
                continue;
#endif
#ifndef VITAEMU_AVX512
            if (op == Op::Logic)
                continue;
#endif
            const bool each = op >= Op::RightEach && op <= Op::RightSignedEach;
            const std::uint32_t with = number_with(op);
            Machine machine{};
            for (unsigned k = 0; k < 3; k++) {
                for (Words& words : machine.in[k]) {
                    for (std::uint32_t& w : words.w) {
                        w = number(each && k == 1);
                        if (op == Op::Columns)
                            w = (w & 0x7F'FFFF) | 0x80'0000;
                        if (op == Op::MoveEach && k == 1)
                            w = shaders.below(65) - 32;
                    }
                }
            }
            const auto place = [&](const Words& w) {
                return static_cast<std::uint32_t>(reinterpret_cast<const std::byte*>(&w) -
                                                  reinterpret_cast<const std::byte*>(&machine));
            };
            // Its operands are of one value or of several, stay or go, and the second one may be a constant.
            const bool same = shaders.below(4) == 0;
            const bool stay = shaders.below(2) != 0;
            const bool fixed = !same && shaders.below(3) == 0;
            const int operands = operands_of(op);
            if (fixed)
                machine.in[1][1] = machine.in[1][0];
            const auto noted = [&](EightCode& code, auto&& operand) {
                const Value a = operand(0);
                Value b = EightCode::kNone;
                if (operands > 1)
                    b = same ? a : operand(1);
                Value c = EightCode::kNone;
                if (operands > 2)
                    c = op == Op::Columns ? code.make(Op::TurnLow, b) : operand(2);
                return code.make(op, a, b, c, with);
            };
            EightCode code(place(machine.spare[0]), 8);
            const Value made = noted(code, [&](unsigned k) {
                return k == 1 && fixed ? code.constant(machine.in[1][0]) : code.load(place(machine.in[k][0]), true);
            });
            code.put(place(machine.out[0][0]), made);
            if (stay) {  // the operands are wanted afterwards
                code.put(place(machine.out[1][0]),
                         code.make(Op::Xor,
                                   code.make(Op::Add32, code.load(place(machine.in[0][0]), true),
                                             code.load(place(machine.in[1][0]), true)),
                                   code.load(place(machine.in[2][0]), true)));
            }
            x64::Emitter to(memory.begin(), memory.end());
            const std::uint8_t* const start = code.write(to, memory.leave());
            {
                const x64::Emitter written = std::exchange(to, x64::Emitter(memory.begin(), memory.end()));
            }
            memory.enter(&machine, 64, start);
            for (unsigned n = 0; n < 2; n++) {
                EightCode known(0, 0);
                const Words want =
                    *known.constant_of(noted(known, [&](unsigned k) { return known.constant(machine.in[k][n]); }));
                const unsigned count = op == Op::Extract || op == Op::ToHalves ? 4 : 8;
                for (unsigned lane = 0; lane < count; lane++) {
                    if (machine.out[0][n].w[lane] != want.w[lane]) {
                        throw TestFailure("instruction " + std::to_string(static_cast<unsigned>(op)) + " with " +
                                          std::to_string(with) + (same ? ", of one value" : "") +
                                          (fixed ? ", of a constant" : "") + ", lane " + std::to_string(lane) + ": " +
                                          std::to_string(machine.out[0][n].w[lane]) + ", not " +
                                          std::to_string(want.w[lane]) + "; of " +
                                          std::to_string(machine.in[0][n].w[lane]) + " and " +
                                          std::to_string(machine.in[1][n].w[lane]));
                    }
                }
                if (stay) {
                    for (unsigned lane = 0; lane < 8; lane++) {
                        CHECK(machine.out[1][n].w[lane] ==
                              ((machine.in[0][n].w[lane] + machine.in[1][n].w[lane]) ^ machine.in[2][n].w[lane]));
                    }
                }
            }
        }
    }
}

// One instruction after the other, up to as many as need more registers than the PC has.
TEST(gpu_usse_translated) {
    if (!UsseTranslator::possible())
        throw TestSkip("nothing is translated on this PC");
    RandomShaders shaders(21);
    Both both;
    for (unsigned round = 0; round < 3000; round++) {
        const bool halves = shaders.below(2) != 0;
        both.fill(shaders, halves);
        UsseProgram program;
        program.temporaries = kUsed;
        if (shaders.below(8) == 0) {  // registers that change places, more than fit in the PC's
            constexpr Bank kBanks[] = {Bank::Primary, Bank::Output, Bank::Temporary};
            for (unsigned k = 0; k < 60; k++) {
                program.instructions.push_back(copy_of(kBanks[shaders.below(3)], shaders.below(9),
                                                       kBanks[shaders.below(3)], shaders.below(9),
                                                       1 + shaders.below(4)));
            }
        } else {
            add_some(program, shaders, halves, 1 + shaders.below(shaders.below(8) ? 6 : 40));
            if (shaders.below(3) == 0)
                shaders.make_choosy(program);
            RandomShaders::finish(program);
        }
        both.run(program, shaders.below(3) ? 16 * (1 + shaders.below(4)) : 1 + shaders.below(64),
                 "program " + std::to_string(round));
    }
    CHECK(both.code > 2000 && both.whole > 500 && both.pieces > both.code);

    // All registers change places with those half way round, by way of others: more of what is still
    // to be written somewhere is written over than the PC has registers for.
    constexpr Bank kBanks[] = {Bank::Primary, Bank::Output};
    constexpr unsigned kAll = 2 * kUsed;
    UsseProgram program;
    program.temporaries = kUsed + kAll;
    for (unsigned w = 0; w < kAll; w++)
        program.instructions.push_back(copy_of(Bank::Temporary, kUsed + w, kBanks[w / kUsed], w % kUsed));
    for (unsigned w = 0; w < kAll; w++) {
        program.instructions.push_back(
            copy_of(kBanks[w / kUsed], w % kUsed, Bank::Temporary, kUsed + (w + kAll / 2) % kAll));
    }
    both.fill(shaders, false);
    unsigned before = both.code;
    both.run(program, 64, "all change places");
    CHECK(both.code == before + 1);
    // More than can be kept until the end: it goes in several pieces.
    for (unsigned w = 0; w < kAll; w++) {
        for (const Bank to : kBanks) {
            for (const unsigned reg : {kUsed + w, kUsed + kAll + w, kUsed + 2 * kAll + w}) {
                UsseInstruction turned = copy_of(to, reg, kBanks[w / kUsed], w % kUsed);
                turned.operation = Operation::Xor;
                turned.source[1].value = reg;
                program.instructions.push_back(turned);
            }
        }
    }
    for (unsigned w = 0; w < kAll; w++)
        program.instructions.push_back(copy_of(kBanks[w / kUsed], w % kUsed, Bank::Primary, kUsed + kAll + w));
    for (const bool branches : {false, true}) {
        if (branches) {  // to what comes next
            UsseInstruction on{};
            on.operation = Operation::Branch;
            on.offset = static_cast<std::uint32_t>(program.instructions.size() + 1);
            program.instructions.push_back(on);
            program.splits = true;
        }
        before = both.code;
        both.run(program, 64, "more than fits");
        CHECK(both.code > before + 1);
    }
}

// Some lanes only, branches there and back, and pixels that are not drawn.
TEST(gpu_usse_translated_apart) {
    if (!UsseTranslator::possible())
        throw TestSkip("nothing is translated on this PC");
    RandomShaders shaders(22);
    Both both;
    for (unsigned round = 0; round < 1500; round++) {
        const bool halves = shaders.below(2) != 0;
        both.fill(shaders, halves);
        if (shaders.below(3) == 0) {  // often all lanes go the same way
            for (unsigned reg = 0; reg < 4; reg++) {
                for (unsigned n = 0; n < UsseMachine::kLanes; n++)
                    both.translated->primary[reg][n] = both.plain->primary[reg][n] = both.plain->primary[reg][0];
            }
        }
        UsseProgram program;
        program.temporaries = kUsed + 1;
        program.splits = true;
        const auto here = [&] { return static_cast<std::uint32_t>(program.instructions.size()); };
        const auto branch = [&](int when, bool unless) {
            UsseInstruction i{};
            i.operation = Operation::Branch;
            i.when = static_cast<std::int8_t>(when);
            i.unless = unless;
            program.instructions.push_back(i);
            return here() - 1;
        };
        for (unsigned part = 0, parts = 1 + shaders.below(4); part < parts; part++) {
            const unsigned p = shaders.below(4);
            const bool unless = shaders.below(2) != 0;
            const auto some = [&](int when = -1) {
                add_some(program, shaders, halves, 1 + shaders.below(4), when, when >= 0 && unless);
            };
            some();
            program.instructions.push_back(test_of(p, shaders.below(4)));
            switch (shaders.below(5)) {
            case 0:  // only for some
                some(static_cast<int>(p));
                break;
            case 1: {  // one way or the other
                const std::uint32_t away = branch(static_cast<int>(p), unless);
                some();
                const std::uint32_t over = branch(-1, false);
                program.instructions[away].offset = here();
                some();
                program.instructions[over].offset = here();
                break;
            }
            case 2: {  // in the middle of what comes after it, or a kill
                const std::uint32_t away = branch(static_cast<int>(p), unless);
                some();
                program.instructions[away].offset = here();
                UsseInstruction kill{};
                kill.operation = Operation::Kill;
                kill.when = static_cast<std::int8_t>(shaders.below(3) ? static_cast<int>(p) : -1);
                kill.unless = unless;
                if (shaders.below(4) == 0)
                    program.instructions.push_back(kill);
                some();
                break;
            }
            case 3: {  // around and around: temporary kUsed counts down from how often, which differs from lane to lane
                UsseInstruction count{};
                count.operation = Operation::Add;
                count.mask = 1;
                count.target.reg = kUsed;
                count.source[0].reg = kUsed;
                count.source[1].bank = Bank::Constant;
                count.source[1].value = 0xBF80'0000;
                UsseInstruction start = count;
                start.operation = Operation::And;
                start.repeat = 1;
                start.source[0].bank = Bank::Primary;
                start.source[1].bank = Bank::Immediate;
                start.source[1].value = 0x40C0'0000;
                program.instructions.push_back(start);
                const std::uint32_t again = here();
                some();
                program.instructions.push_back(count);
                UsseInstruction more = test_of(p, 0);
                more.source[0].bank = Bank::Temporary;
                more.source[0].reg = kUsed;
                more.sign = 2;
                program.instructions.push_back(more);
                program.instructions[branch(static_cast<int>(p), false)].offset = again;
                break;
            }
            default: break;
            }
        }
        RandomShaders::finish(program);
        both.run(program, shaders.below(3) ? 16 * (1 + shaders.below(4)) : 1 + shaders.below(64),
                 "program " + std::to_string(round));
    }
    CHECK(both.code > 5000 && both.pieces > both.code);
}

// With what is the same for all lanes worked out before: the outputs are where the program says.
TEST(gpu_usse_translated_settled) {
    if (!UsseTranslator::possible())
        throw TestSkip("nothing is translated on this PC");
    RandomShaders shaders(23);
    Both both;
    unsigned done = 0;
    unsigned constant = 0;
    unsigned elsewhere = 0;
    for (unsigned round = 0; round < 3000; round++) {
        const bool halves = shaders.below(2) != 0;
        both.fill(shaders, halves);
        UsseProgram program;
        program.temporaries = kUsed;
        add_some(program, shaders, halves, 1 + shaders.below(6));
        if (shaders.below(2))  // the output is then said to be where it is copied from
            program.instructions.push_back(copy_of(Bank::Output, shaders.below(2), Bank::Temporary, shaders.below(8)));
        UsseMachine::prepare(program);
        if (!program.direct)
            continue;
        const unsigned before = std::exchange(UsseRuns::patience_by_default, 0u);
        UsseProgram settled = program;
        both.translated->settle(settled, both.uniforms);
        UsseRuns::patience_by_default = before;
        CHECK(settled.runs != program.runs);
        const UsseMachine::Uniforms uniforms = both.uniforms;
        both.fill(shaders, halves);  // the registers it did some of it in are what they were
        both.uniforms = uniforms;
        const unsigned lanes = 16 * (1 + shaders.below(4));
        both.translated->run(settled, both.uniforms, {}, lanes);
        UsseMachine::translated_by_default = false;
        both.plain->run(program, both.uniforms, {}, lanes);
        UsseMachine::translated_by_default = true;
        for (unsigned o = 0; o < 2; o++) {
            for (unsigned n = 0; n < lanes; n++) {
                CHECK((settled.results[o].same ? settled.results[o].value : both.translated->result(settled, o)[n]) ==
                      both.plain->output[o][n]);
            }
        }
        done += settled.runs->again(settled) != nullptr;
        constant += settled.steps.empty();
        elsewhere += both.translated->result(settled, 0) != both.translated->output[0].data();
    }
    CHECK(done > 1000 && constant > 20 && elsewhere > 100);
}

// A program is translated once it has run often enough, and only then.
TEST(gpu_usse_translated_when) {
    if (!UsseTranslator::possible())
        throw TestSkip("nothing is translated on this PC");
    RandomShaders shaders(24);
    Both both;
    both.fill(shaders, false);
    UsseProgram program;
    program.temporaries = kUsed;
    UsseInstruction i{};
    i.operation = Operation::Mul;
    i.target.bank = Bank::Output;
    i.source[0].bank = i.source[1].bank = Bank::Primary;
    program.instructions = {i};
    UsseMachine::prepare(program);
    const std::uint64_t before = UsseTranslator::made().programs;
    for (unsigned n = 0; n < UsseRuns::patience_by_default; n++)
        both.translated->run(program, both.uniforms, {}, 16);
    CHECK(UsseTranslator::made().programs == before);
    for (unsigned n = 0; n < 3; n++)
        both.translated->run(program, both.uniforms, {}, 16);
    CHECK(UsseTranslator::made().programs == before + 1 && UsseTranslator::made().bytes > 0);
    // Nothing in it that could be: it stays as it is.
    program.instructions[0].operation = Operation::SlopeX;
    UsseMachine::prepare(program);
    for (unsigned n = 0; n < 2 * UsseRuns::patience_by_default; n++)
        both.translated->run(program, both.uniforms, {}, 16);
    CHECK(UsseTranslator::made().programs == before + 1);
}
}  // namespace

}  // namespace vitaemu

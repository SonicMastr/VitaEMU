// The processor of the GPU's microkernel, with small programs of our own. docs/hardware/gpu.md.
#include <map>

#include "event_code.h"
#include "gpu_world.h"
#include "hw/gpu/event_core.h"
#include "test_util.h"

using namespace vitaemu;
using namespace gpu_test;
using namespace event_code;

namespace {
struct Events : World, EventCore::World {
    std::map<std::uint32_t, std::uint32_t> registers;
    std::vector<std::array<std::uint32_t, 2>> written;
    EventCore core{*this};

    std::uint32_t read_register(std::uint32_t offset) override { return registers[offset]; }
    void write_register(std::uint32_t offset, std::uint32_t value) override {
        registers[offset] = value;
        written.push_back({offset, value});
    }
    std::uint32_t word(std::uint32_t at) override { return memory().word(at); }
    void set_word(std::uint32_t at, std::uint32_t value) override { memory().set_word(at, value); }

    // A program that gives a task both words and starts it, whatever they are
    Small always(std::uint32_t name) {
        return small({0, 0x100, name, 1}, {0x0702'0806, 0x0702'1906, 0x0700'0B85});
    }
    std::uint64_t task(const std::vector<Code>& program_code, std::array<std::uint32_t, 2> events = {}) {
        const std::uint32_t name = shader(program_code);
        core.set_code(bases, 0);
        const Small program = always(name);
        core.event(program.at, program.size, events);
        return core.run();
    }
};

void gpu_events_numbers() {
    Events w;
    w.core.shared(3) = 0x8000'0010;
    const std::uint64_t took = w.task({kSteps,
                                       bits(kOr, sa(10), pa(0), pa(1)),
                                       bits(kLeft, sa(11), pa(1), num(5)),
                                       bits(kRight, sa(12), sa(3), num(4)),
                                       clear(sa(13), sa(3), 0x10),
                                       bits(kXor, sa(14), sa(3), num(0xFFFF)),
                                       number(sa(15), 0x1234'5678),
                                       number(r(2), 0xFFFF'FFFF),
                                       // 16 bits by 16 bits, and a sum
                                       product(sa(16), r(2), num(3), num(7)),
                                       // both halves, less one each where the number has one
                                       join({group(0x14), {1u << 21 | 1u << 11, 0}, target(sa(17)), first_short(r(2)), second(num(1)), third(num(1))}),
                                       with_sign(product(sa(19), r(2), num(0x7E), num(0x7F))), with_sign(product(sa(20), pa(0), num(1), num(0x7F))),
                                       // 32 bits in two steps
                                       join({group(0x1A), {1u << 9, 0}, target(r(4)), first_short(r(2)), second(num(5)), third(num(9))}),
                                       join({group(0x1A), {1u << 9 | 1u << 20, 0}, target(sa(18)), first_short(r(2)), second(num(5)), third(r(4))}),
                                       kDone},
                                      {0x12, 0x40});
    CHECK(took == 15 && !w.core.parked());
    CHECK(w.core.shared(10) == 0x52 && w.core.shared(11) == 0x800 && w.core.shared(12) == 0x0800'0001 && w.core.shared(13) == 0x8000'0000);
    CHECK(w.core.shared(14) == 0x8000'FFEF && w.core.shared(15) == 0x1234'5678 && w.core.shared(16) == 0xFFFF * 3 + 7);
    CHECK(w.core.shared(19) == 1 && w.core.shared(20) == 0x11);
    // The first factor's upper half times nothing, less nothing
    CHECK(w.core.shared(17) == 0x0000'FFFE && w.core.shared(18) == 0xFFFF'FFFFu * 5 + 9);
}

void gpu_events_tests_and_calls() {
    Events w;
    // 0: count to five, by a call for each; then by what a test says
    w.task({number(r(6), 1),                                                 // 0
            number(r(1), 5),                                                 // 1
            call(8),                                                         // 2
            test_and_keep(0, kTestLess, r(1), r(1), num(1), kIsZero),        // 3
            hop(-2, 5),                                                      // 4: unless the first predicate
            test(1, kTestAnd, sa(20), num(4), kIsNot),                       // 5
            bits(kOr, sa(21), sa(21), num(1), 2),                            // 6
            jump(10),                                                        // 7
            product(sa(20), r(6), num(1), sa(20)),                           // 8
            kReturn,                                                         // 9
            link_to(r(5)),                                                   // 10
            call(14),                                                        // 11
            link_from(r(5)),                                                 // 12
            kDone,                                                           // 13
            // A sign: what is not below nothing is nothing too
            number(r(7), 0x80),                                              // 14
            test(0, kTestLeft, r(7), num(24), kNotBelow),                    // 15
            test(1, kTestLeft, r(8), num(24), kNotBelow),                    // 16
            test(2, kTestLeft, r(7), num(24), kBelow),                       // 17
            bits(kOr, sa(22), sa(22), num(1), 1), bits(kOr, sa(22), sa(22), num(2), 2), bits(kOr, sa(22), sa(22), num(4), 3), kReturn});
    CHECK(w.core.shared(20) == 5 && w.core.shared(21) == 1 && w.core.shared(22) == 6);
    // By an index: from there, and to there
    w.task({bits(kOr, kIndex, num(40), num(0)), bits(kOr, by_index(3, 2), num(7), num(0)), bits(kOr, sa(44), by_index(3, 2), num(8)), kDone});
    CHECK(w.core.shared(42) == 7 && w.core.shared(44) == 15);
}

void gpu_events_memory() {
    Events w;
    const std::uint32_t from = w.put({1, 2, 3, 4, 5, 0x0006'0007, 0x0908}), to = w.put(Words(56, 0xFFFF'FFFF));
    w.core.shared(0) = from;
    w.core.shared(1) = to;
    w.task({kSteps,
            load(r(1), sa(0), 1, 1, kOne),          // the second word
            load(r(2), sa(0), 1, 3, 0),             // from the one after that on
            bits(kOr, r(8), sa(0), num(0)),
            load(r(10), r(8), 1, 1, kOne | kNext | 1u << 19),  // the first, and then the next two
            load(r(11), r(8), 0, 2, kNext),
            load(r(13), r(8), 0, 1, kOne),
            store(sa(1), 0, r(1), 1, kOne),
            store(sa(1), 1, r(2), 3, 0),            // at 2, 3 and 4
            number(r(9), to + 24),
            store(r(9), 0, r(10), 4, kNext),        // at 6 to 9
            store(r(9), 1, num(0), 16, kOne | kNext),
            store(r(9), 1, r(1), 1, kOne | 8),      // back by one: the last of those
            number(r(14), to + 160),
            store(r(14), 1, r(2), 2, kNext), store(r(14), 1, num(9), 2, kNext),  // at 41 and 42, at 43 and 44
            store(r(14), 3, num(6), 2, kOne | kNext), store(r(14), 1, num(5), 1, kOne | kNext),  // at 44 and 47, at 50
            load(r(20), sa(0), 11, 1, kOne | 1u << 4), load(r(21), sa(0), 25, 1, kOne | 2u << 4),
            store(sa(1), 60, r(20), 1, kOne | 1u << 4), store(sa(1), 124, r(21), 1, kOne | 2u << 4),
            number(r(3), 4u << 16 | 33), store_by(sa(1), r(3), num(77)),
            kDone});
    const auto at = [&](unsigned n) { return w.memory().word(to + 4 * n); };
    CHECK(at(0) == 2 && at(1) == ~0u && at(2) == 3 && at(3) == 4 && at(4) == 5 && at(5) == ~0u);
    CHECK(at(6) == 1 && at(7) == 2 && at(8) == 3 && at(9) == 4 && at(10) == 0 && at(24) == 0 && at(25) == 2 && at(26) == ~0u);
    CHECK(at(40) == ~0u && at(41) == 3 && at(42) == 4 && at(43) == 9 && at(44) == 6 && at(45) == ~0u && at(47) == 6 && at(50) == 5 && at(51) == ~0u);
    CHECK(at(30) == 0xFFFF'0006 && at(31) == 0xFFFF'FF09 && at(33) == 77 && at(32) == ~0u);
}

void gpu_events_registers() {
    Events w;
    w.registers[0x8B44] = 7;
    // The routine for what only it may change writes a register, and the task goes on
    const std::uint32_t name = w.shader({kSteps, get(r(1), 0x8B44), set(0x0A68, r(1)), number(r(2), 0x1000), set_by(r(2), num(5)), bits(kOr, sa(41), num(0x31), num(0)), kSupervisor, set(0x0110, num(1)), kDone,
                                         bits(kOr, r(24), sa(41), num(0)), set_by(r(24), num(9)), go_on(7)});
    w.core.set_code(w.bases, 9);
    const auto program = w.always(name);
    w.core.event(program.at, program.size, {});
    w.core.run();
    CHECK((w.written == std::vector<std::array<std::uint32_t, 2>>{{0x0A68, 7}, {0x4000, 5}, {0x31 * 4, 9}, {0x0110, 1}}));
}

// What a program for events decides
void gpu_events_programs() {
    Events w;
    // Bit 6 of the second word starts one task; bit 4 of the first, and nothing else, another; the rest a third
    const std::uint32_t one = w.shader({bits(kOr, sa(10), num(1), num(0)), kDone}), two = w.shader({bits(kOr, sa(10), num(2), num(0)), kDone}),
                        three = w.shader({bits(kOr, sa(10), pa(0), num(0)), bits(kOr, sa(11), pa(1), num(0)), kDone});
    w.core.set_code(w.bases, 0);
    const auto program = w.small({0, 0x100, 0x40, 0x10, one, 1, two, three}, {
                                     0x0702'0806, 0x0702'1906,
                                     0xCF82'0070,              // the second word's bit 6
                                     0x8700'C100, 0x9000'0007,  // none
                                     0x0704'0185, 0xAF00'0000,
                                     0xCF80'0270,              // 7: the first word's bit 4
                                     0xD780'6070,              // and what else is in it
                                     0x8700'C100, 0x9000'000D,
                                     0x0704'1D85, 0xAF00'0000,
                                     0x0704'1985});
    const auto asked = [&](std::uint32_t first, std::uint32_t second) {
        w.core.shared(10) = w.core.shared(11) = 0;
        w.core.event(program.at, program.size, {first, second});
        w.core.run();
        return std::array<std::uint32_t, 2>{w.core.shared(10), w.core.shared(11)};
    };
    CHECK((asked(0, 0x40) == std::array<std::uint32_t, 2>{1, 0}));
    CHECK((asked(0x10, 0) == std::array<std::uint32_t, 2>{2, 0}));
    CHECK((asked(0x30, 0x3) == std::array<std::uint32_t, 2>{0x30, 3}));
}

// A task starts others: one that fills what is shared, and one that another pipe runs, which it waits for
void gpu_events_tasks() {
    Events w;
    const std::uint32_t block = w.put({11, 12, 13, 14});
    const std::uint32_t fills = w.shader({kDone});
    const auto filler = w.small({block, 3 | 5 << 8, fills, 1}, {0x0700'0103, 0x0700'0B85});
    const std::uint32_t answers = w.shader({set(0x8B44, num(1)), bits(kOr, sa(30), pa(0), num(0)), kDone});
    const auto other = w.small({0, 0x100, answers, 1}, {0x0702'0806, 0x0700'0B85});
    w.task({kSteps, number(r(0), filler.size << 23), number(r(2), filler.at >> 4), number(r(4), 0), emit(0, 2, 4, 0, true), emit(0, 2, 4, 1, true),
            number(r(0), other.size << 23), number(r(2), other.at >> 4), number(r(4), 0x77), emit(0, 2, 4, 1, false),
            get(r(1), 0x8B44, 1), test(2, kTestAnd, r(1), num(1), kIsZero), join({hop(-2, 3), {0x400, 0}}), bits(kOr, sa(31), num(1), num(0)), kDone});
    CHECK(w.core.shared(5) == 11 && w.core.shared(8) == 14 && w.core.shared(5, 1) == 11 && w.core.shared(8, 1) == 14 && w.core.shared(9) == 0);
    CHECK(w.core.shared(30) == 0 && w.core.shared(30, 1) == 0x77 && w.core.shared(31) == 1);
}

void gpu_events_ends() {
    Events w;
    w.task({lock(7), release(7), lock(7), release(7), kDone});
    CHECK(!w.core.parked());
    // The same lock twice: nobody gives it back, and what comes after it is not done
    w.task({lock(0), kNop, lock(0), bits(kOr, sa(1), num(1), num(0)), kDone});
    CHECK(w.core.parked() && w.core.shared(1) == 0);
    w.core.reset();
    CHECK(!w.core.parked());
    CHECK(throws<GpuUnknown>([&] { w.task({hop(0)}); }));
    w.core.reset();
    CHECK(throws<GpuUnknown>([&] { w.task({{0x0000'0000, 0}}); }));
    w.core.reset();
    CHECK(throws<GpuUnknown>([&] { w.task({{0x2800'0000, 0}}); }));
}
}  // namespace

void register_gpu_event_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["gpu_events_numbers"] = gpu_events_numbers;
    tests["gpu_events_tests_and_calls"] = gpu_events_tests_and_calls;
    tests["gpu_events_memory"] = gpu_events_memory;
    tests["gpu_events_registers"] = gpu_events_registers;
    tests["gpu_events_programs"] = gpu_events_programs;
    tests["gpu_events_tasks"] = gpu_events_tasks;
    tests["gpu_events_ends"] = gpu_events_ends;
}

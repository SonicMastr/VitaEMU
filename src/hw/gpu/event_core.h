// The processor for the GPU's own control program, the microkernel: the tasks that events start on the
// first shader core. They work with whole numbers, for one instance, and reach the GPU's registers.
// docs/hardware/gpu.md (The microkernel).
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <vector>

#include "hw/gpu/gpu_memory.h"
#include "hw/gpu/pds.h"
#include "hw/gpu/usse.h"

namespace vitaemu {

class EventCore {
public:
    // What the tasks reach. Registers by the byte that they start at.
    struct World {
        virtual ~World() = default;
        virtual std::uint32_t read_register(std::uint32_t offset) = 0;
        virtual void write_register(std::uint32_t offset, std::uint32_t value) = 0;
        virtual std::uint32_t word(std::uint32_t at) = 0;
        virtual void set_word(std::uint32_t at, std::uint32_t value) = 0;
        // Two words, the first one below: an instruction
        virtual std::uint64_t instruction(std::uint32_t at) { return word(at) | std::uint64_t{word(at + 4)} << 32; }
    };

    explicit EventCore(World& world) : world_(world) {}
    void reset();

    // Where the code is: the bases that shaders have too, and the instruction, counted from its task's
    // base, at which a task goes on that asks to change what only this routine may.
    void set_code(const CodeBases& bases, std::uint32_t supervisor) { bases_ = bases, supervisor_ = supervisor; }

    // Something happened: a PDS program with so many rows of data looks at the two words that say what,
    // and starts a task.
    void event(std::uint32_t program, unsigned rows, std::array<std::uint32_t, 2> events, unsigned pipe = 0, bool shared = false);
    // The tasks go on until each has ended or waits for a lock that nobody will give back.
    // How many instructions that took. Throws GpuUnknown for whatever is not known, and for a task that
    // goes on and on.
    std::uint64_t run();
    bool parked() const { return !tasks_.empty(); }

    // What all tasks of a pipe share, and what stays from one to the next
    std::uint32_t& shared(unsigned n, unsigned pipe = 0) { return shared_[pipe & 1][n & 127]; }

private:
    struct Task {
        std::array<std::uint32_t, 128> temporary{}, primary{};
        std::array<std::uint32_t, 2> index{};
        std::array<std::int8_t, 4> step{0, 0, 0, 1};  // of the target and three sources, when an instruction repeats
        std::array<bool, 4> predicate{};
        std::uint32_t base = 0, at = 0, link = 0;  // the code's address; the others count instructions
        unsigned pipe = 0;
        bool shares = false;  // it was started to fill what is shared: that and its own registers change places
        bool waits = false, ended = false;
    };
    enum class Bank : std::uint8_t { Temporary, Output, Primary, Shared, Number };
    struct Operand {
        Bank bank;
        std::uint32_t n;
    };

    bool step(Task& task);  // false: another one's turn
    [[noreturn]] void unknown(const Task& task, std::uint32_t high, std::uint32_t low, const char* what = "") const;
    std::uint32_t& reg(Task& task, const Operand& o, int more = 0);
    std::uint32_t value(Task& task, const Operand& o, int more = 0);

    World& world_;
    CodeBases bases_{};
    std::uint32_t supervisor_ = 0;
    std::array<std::array<std::uint32_t, 128>, 2> shared_{};
    std::array<bool, 16> locks_{};  // which are taken
    std::deque<Task> tasks_;
};

// What a PDS program does that events start: it computes with the two words of events and branches.
struct EventStart {
    struct Give {
        std::uint32_t reg, value;
    };
    std::vector<Give> given;
    std::vector<PdsLoad> loads;
    std::uint32_t shader = 0;
    bool starts = false;
};
EventStart read_event_program(EventCore::World& world, std::uint32_t at, unsigned rows, std::array<std::uint32_t, 2> events);

}  // namespace vitaemu

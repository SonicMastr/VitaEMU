// Core 1, which a game's main thread is on, runs on a thread of the PC's that is its own, and everything else on the
// first one: vitaemu run --two-threads. Included by vita_machine.cpp and two_threads.cpp only.
//
// One lock is the machine. Whoever is in translated code does not have it; the first thread has it all the rest of
// the time, core 1 only for a device, for an event that it sends and for what it drops of the others' translations.
// While it has it, `running_` is core 1. Core 1 gets turns of `quantum`, and neither side goes further ahead of the
// other than that, give or take a turn; within it they see each other's writes when the PC's processors do. So no two
// runs are the same.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>

#include "machine/vita_machine.h"

namespace vitaemu {

class VitaMachine::TwoThreads final : public ArmGate {
public:
    static constexpr unsigned kCore = 1, kProcessor = kArm0 + kCore;
    static constexpr std::uint64_t kCloseOn = 8;  // see kClose in vita_machine.cpp

    explicit TwoThreads(VitaMachine& machine) : m_(machine) {}
    ~TwoThreads() override;
    TwoThreads(const TwoThreads&) = delete;
    TwoThreads& operator=(const TwoThreads&) = delete;
    TwoThreads(TwoThreads&&) = delete;
    TwoThreads& operator=(TwoThreads&&) = delete;

    void enter(unsigned core) override;
    void leave(unsigned core) override;
    void go_in() override;
    void come_out() override;

    // All of these are for the first thread, with the lock but for `begin`.
    void begin();  // it gets the lock, and core 1 a thread
    void end();    // nobody has the lock any more; core 1 has ended its turn, which has been counted
    void start(std::uint64_t clocks);
    // Until core 1 has ended its turn, or, if it says so, until core 1 has done something that others may see.
    void wait(bool or_news);
    bool out() const { return out_; }  // it has a turn that has not been counted
    bool over() const { return done_.load(std::memory_order_acquire); }
    RunResult count_turn();  // which is over
    void deliver();          // what the other side has sent, to whom may have it now

    // From either side, with the lock
    bool by_core() const { return owner_.load(std::memory_order_relaxed) == kByCore; }
    bool set_line(unsigned core, unsigned line, bool level);  // false: the caller can do it
    void send_event(unsigned cores) { events_ |= cores; }
    // As long as there is one of these, the other side is out of translated code.
    class Alone {
    public:
        explicit Alone(TwoThreads& two);
        ~Alone() { two_.wants_.store(false); }
        Alone(const Alone&) = delete;
        Alone& operator=(const Alone&) = delete;
        Alone(Alone&&) = delete;
        Alone& operator=(Alone&&) = delete;

    private:
        TwoThreads& two_;
    };
    void clock_changes();  // the ARM cores' is about to: what core 1 has run so far took the old one. Alone.

    Picoseconds quantum = 0;

private:
    enum : int { kNobodys = -1, kFirst = 0, kByCore = 1 };
    void lock(int who);
    void unlock();
    void stop_the_others();
    void work();

    VitaMachine& m_;
    std::thread thread_;
    std::mutex sleeping_;
    std::condition_variable called_;
    std::uint64_t clocks_ = 0;
    RunResult result_;
    std::exception_ptr thrown_;
    // Core 1's turn: when it began, and since when the clock has been the same, in time and in clocks spent
    Picoseconds began_at_ = 0, since_ = 0;
    std::uint64_t began_ = 0, slice_start_ = 0;
    bool out_ = false;
    // As it was when core 1 took the lock
    unsigned was_running_ = 0, was_selected_ = 0;
    std::uint64_t was_slice_start_ = 0;
    std::uint32_t was_pc_ = 0;
    std::array<std::array<std::optional<bool>, 2>, 4> lines_{};  // set by the other side, not yet given
    unsigned events_ = 0;                                        // the same, a bit for each core
    int depth_ = 0;                                              // how often the owner has the lock

    // Each on a cache line of its own, as both threads look at them all the time
    static constexpr std::size_t kLine = 128;
    alignas(kLine) std::atomic<bool> go_{false};
    std::atomic<bool> quit_{false}, asleep_{false};
    alignas(kLine) std::atomic<bool> done_{false};
    alignas(kLine) std::atomic<bool> news_{false};
    alignas(kLine) std::atomic<bool> in_guest_{false};
    std::atomic<bool> wants_{false};
    alignas(kLine) std::atomic<int> owner_{kNobodys};
};

}  // namespace vitaemu

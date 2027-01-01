#include "machine/two_threads.h"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <utility>

#ifdef __APPLE__
#include <pthread.h>
#endif

namespace vitaemu {

namespace {

constexpr Picoseconds kFrameStep = 1'000'000;  // of the syscon's frame, while core 1 goes on beside it

// A look again in a moment. Who waits for long lets others have the PC's processor, as the one waited for may need it.
class Pause {
public:
    void again() {
        if (++looked_ % 4096 == 0) {
            std::this_thread::yield();
            return;
        }
#if defined(__aarch64__)
        asm volatile("yield");
#elif defined(__x86_64__)
        asm volatile("pause");
#endif
    }

private:
    unsigned looked_ = 0;
};

}  // namespace

VitaMachine::TwoThreads::~TwoThreads() {
    if (!thread_.joinable())
        return;
    {
        const std::lock_guard hold(sleeping_);
        quit_ = true;
    }
    called_.notify_one();
    thread_.join();
}

void VitaMachine::TwoThreads::lock(int who) {
    if (owner_.load(std::memory_order_relaxed) == who) {
        depth_++;
        return;
    }
    Pause pause;
    for (int none = kNobodys; !owner_.compare_exchange_weak(none, who, std::memory_order_acquire); none = kNobodys) {
        while (owner_.load(std::memory_order_relaxed) != kNobodys)
            pause.again();
    }
    depth_ = 1;
}

void VitaMachine::TwoThreads::unlock() {
    if (--depth_ == 0)
        owner_.store(kNobodys, std::memory_order_release);
}

void VitaMachine::TwoThreads::enter(unsigned core) {
    lock(core == kCore ? kByCore : kFirst);
    if (core != kCore || depth_ != 1)
        return;
    Diagnostics& diag = m_.cmep.diag;
    was_running_ = std::exchange(m_.running_, unsigned{kProcessor});
    was_slice_start_ = std::exchange(m_.slice_start_, slice_start_);
    was_selected_ = diag.selected_processor();
    was_pc_ = diag.pc();
    diag.select_processor(diagnostics_number(kProcessor));
}

void VitaMachine::TwoThreads::leave(unsigned core) {
    if (core == kCore && depth_ == 1) {
        m_.running_ = was_running_;
        m_.slice_start_ = was_slice_start_;
        m_.cmep.diag.select_processor(was_selected_);
        m_.cmep.diag.set_pc(was_pc_);
        m_.look_ = true;
        news_.store(true, std::memory_order_relaxed);
    }
    unlock();
}

void VitaMachine::TwoThreads::go_in() {
    Pause pause;
    while (wants_.load(std::memory_order_relaxed)) {
        unlock();
        while (wants_.load(std::memory_order_relaxed))
            pause.again();
        lock(kFirst);
    }
    in_guest_.store(true, std::memory_order_relaxed);
    unlock();
}

void VitaMachine::TwoThreads::come_out() {
    lock(kFirst);
    in_guest_.store(false, std::memory_order_relaxed);
}

void VitaMachine::TwoThreads::stop_the_others() {
    Pause pause;
    wants_.store(true);
    while (in_guest_.load()) {
        leave(kCore);
        while (in_guest_.load())
            pause.again();
        enter(kCore);
    }
}

void VitaMachine::TwoThreads::begin() {
    if (!thread_.joinable())
        thread_ = std::thread([this] { work(); });
    lock(kFirst);
    for (unsigned n = 0; n < m_.cores_.size(); n++)
        m_.cores_[n]->set_gate(this, n == kCore);
    m_.unlooked_ = {};
    m_.apart_ones_ = 1u << kProcessor;
}

void VitaMachine::TwoThreads::end() {
    deliver();
    m_.apart_ones_ = 0;
    for (const auto& core : m_.cores_)
        core->set_gate(nullptr, false);
    unlock();
}

void VitaMachine::TwoThreads::start(std::uint64_t clocks) {
    began_at_ = since_ = m_.time_[kProcessor];
    began_ = slice_start_ = m_.spent(kProcessor);
    clocks_ = clocks;
    out_ = true;
    go_.store(true);
    if (asleep_.load()) {
        {
            const std::lock_guard hold(sleeping_);
        }
        called_.notify_one();
    }
}

void VitaMachine::TwoThreads::work() {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    constexpr std::uint64_t kToTheBranch = 64;
    ArmCore& core = *m_.cores_[kCore];
    for (;;) {
        // The next turn mostly comes at once. When it does not, for a console that sleeps or waits for the PC's clock,
        // the PC's processor is let go.
        const auto since = std::chrono::steady_clock::now();
        Pause pause;
        for (unsigned n = 1; !go_.load(std::memory_order_acquire); n++) {
            pause.again();
            if (n % 1024 || std::chrono::steady_clock::now() - since < std::chrono::microseconds(100))
                continue;
            std::unique_lock hold(sleeping_);
            asleep_.store(true);
            called_.wait(hold, [this] { return go_.load() || quit_.load(); });
            asleep_.store(false);
            if (quit_)
                return;
        }
        go_.store(false, std::memory_order_relaxed);
        try {
            result_ = core.run_to_branch(clocks_, clocks_ + kToTheBranch);
        } catch (...) {
            thrown_ = std::current_exception();
        }
        done_.store(true, std::memory_order_release);
    }
}

void VitaMachine::TwoThreads::wait(bool or_news) {
    if (!out_ || over())
        return;
    unlock();
    Pause pause;
    while (!over() && !(or_news && news_.load(std::memory_order_relaxed)))
        pause.again();
    lock(kFirst);
}

VitaMachine::TwoThreads::Alone::Alone(TwoThreads& two) : two_(two) {
    if (two.by_core()) {
        two.stop_the_others();
    } else {
        two.wait(false);
    }
}

void VitaMachine::TwoThreads::clock_changes() {
    if (!out_)
        return;
    const std::uint64_t spent = m_.spent(kProcessor);
    since_ += (spent - slice_start_) * m_.arm_clock_;
    slice_start_ = spent;
}

RunResult VitaMachine::TwoThreads::count_turn() {
    out_ = false;
    done_.store(false, std::memory_order_relaxed);
    if (thrown_)
        std::rethrow_exception(std::exchange(thrown_, nullptr));
    const std::uint64_t spent = m_.spent(kProcessor);
    m_.time_[kProcessor] = since_ + (spent - slice_start_) * m_.arm_clock_;
    m_.work_.turns[kProcessor]++;
    m_.work_.instructions[kProcessor] += result_.cycles;
    m_.work_.clocks[kProcessor] += spent - began_;
    m_.work_.busy[kProcessor] += m_.time_[kProcessor] - began_at_;
    m_.set_asleep(kProcessor, result_.reason == StopReason::Sleep);
    m_.look_ = true;
    return result_;
}

bool VitaMachine::TwoThreads::set_line(unsigned core, unsigned line, bool level) {
    if (core == kCore ? by_core() || !out_ : !by_core()) {
        lines_[core][line].reset();  // what was sent before is no more so
        return false;
    }
    lines_[core][line] = level;
    return true;
}

void VitaMachine::TwoThreads::deliver() {
    news_.store(false, std::memory_order_relaxed);
    for (unsigned n = 0; n < lines_.size(); n++) {
        if (n == kCore && out_)
            continue;
        for (unsigned line = 0; line < 2; line++) {
            if (const auto level = std::exchange(lines_[n][line], std::nullopt)) {
                m_.cores_[n]->set_irq(line, *level);
                m_.look_ = true;
            }
        }
        if (events_ >> n & 1) {
            events_ &= ~(1u << n);
            const unsigned p = kArm0 + n;
            if (m_.cores_[n]->signal_event() && m_.asleep(p)) {
                m_.set_asleep(p, false);
                m_.time_[p] = std::max(m_.time_[p], m_.scheduler.now());
            }
        }
    }
}

VitaMachine::~VitaMachine() = default;

void VitaMachine::set_two_threads(bool on) {
    if (on && !two_)
        throw std::logic_error("VitaMachine: MachineOptions::two_threads is not set");
    want_two_ = on;
}

bool VitaMachine::on_two_threads() const { return apart_ones_ != 0; }

void VitaMachine::keep_one_thread(bool keep) {
    one_thread_ = keep;
    if (keep)
        stand_still();
}

void VitaMachine::stand_still() {
    if (on_two_threads())
        two_->wait(false);
}

// The kernel's start counts on cores that stay close to each other: see close(). And GDB can have the cores wait for
// their caches (time_arm_caches), which are for one thread.
bool VitaMachine::two_threads_now() const {
    return want_two_ && !one_thread_ && !arm_caches_ && released_ && !pause_ && reset_write_ == ResetWrite::None &&
           scheduler.now() >= released_at_ + options_.two_threads_after;
}

// Not for everything that an event does in one thread: there is no need to end a turn early for who runs already.
void VitaMachine::two_threads_sev(unsigned sender) {
    constexpr unsigned kOwn = TwoThreads::kProcessor;
    const std::uint32_t others = kArms & ~(1u << sender);
    if (sender == kOwn) {
        two_->send_event(others >> kArm0);
        cores_[TwoThreads::kCore]->sev_ends_nothing();
        return;
    }
    two_->send_event(1u << TwoThreads::kCore);
    const std::uint32_t here = others & ~(1u << kOwn);
    for (const unsigned p : Ones{here}) {
        if (!asleep(p) || cores_[p - kArm0]->awaits_event()) {
            sev_ = true;
            return;
        }
    }
    for (const unsigned p : Ones{here})
        cores_[p - kArm0]->signal_event();
    cores_[sender - kArm0]->sev_ends_nothing();
}

// With two_threads core 1 has translations of its own, also while there is one thread; the other cores share theirs.
void VitaMachine::drop_everywhere(unsigned sender, const ArmMaintenance& what) {
    const bool code = what.what == ArmMaintenance::What::Code;
    const bool two = on_two_threads();
    if (sender == TwoThreads::kCore) {
        std::optional<TwoThreads::Alone> alone;
        if (two)
            alone.emplace(*two_);
        for (unsigned n = 0; n < cores_.size(); n++) {
            if (n != sender && !(code && n))
                cores_[n]->apply(what);
        }
        return;
    }
    for (unsigned n = 0; n < cores_.size() && !code; n++) {
        if (n != sender && n != TwoThreads::kCore)
            cores_[n]->apply(what);
    }
    if (two)
        two_->wait(false);
    cores_[TwoThreads::kCore]->apply(what);
}

// As run_loop, but for core 1. It goes on until the run ends, or until there is to be one thread again: then there is
// no answer.
std::optional<VitaMachine::End> VitaMachine::run_two_threads(std::uint64_t max_instructions, std::uint64_t& done) {
    constexpr unsigned kOwn = TwoThreads::kProcessor;
    TwoThreads& two = *two_;
    two.begin();
    struct Both {  // however this ends, core 1 stands and nobody has the lock
        TwoThreads& two;
        std::uint64_t& done;
        bool ended = false;
        void end() {
            two.wait(false);
            if (two.out())
                done += two.count_turn().cycles;
            ended = true;
            two.end();
        }
        explicit Both(TwoThreads& threads, std::uint64_t& instructions) : two(threads), done(instructions) {}
        ~Both() {
            try {
                if (!ended)
                    end();
            } catch (...) {  // another one is on its way
                two.end();
            }
        }
        Both(const Both&) = delete;
        Both& operator=(const Both&) = delete;
        Both(Both&&) = delete;
        Both& operator=(Both&&) = delete;
    } both(two, done);

    const std::uint32_t others = ~(1u << kOwn);
    const auto first_of_the_others = [&] {
        unsigned p = kNobody;
        for (const unsigned n : Ones{runnable_ones() & ~asleep_ones_ & others}) {
            if (p == kNobody || time_[n] < time_[p] || (time_[n] == time_[p] && (woken_ >> n & 1) > (woken_ >> p & 1)))
                p = n;
        }
        return p;
    };
    const auto end = [&](End how) {
        both.end();
        return how;
    };
    bool ticked = false;

    for (;;) {
        if (cmep.diag.stopped())
            return end(End::Stopped);
        if (reached_)
            return end(End::Reached);
        if (powered_off_)
            return end(End::PoweredOff);
        if (ended_)
            return end(End::Ended);
        if (done >= max_instructions)
            return end(End::Budget);
        if (scheduler.now() >= next_second_ || !two_threads_now()) {
            both.end();
            apply_reset_write(scheduler.now());
            return std::nullopt;
        }
        if (two.out() && two.over()) {
            done += two.count_turn().cycles;
            ticked = false;
        }
        two.deliver();
        const Picoseconds now = scheduler.now();
        if (!syscon_until(now))
            continue;
        wake(now, 0);

        const unsigned p = first_of_the_others();
        if (!two.out() && awake(kOwn) && (p == kNobody || time_[kOwn] <= time_[p] + two.quantum)) {
            woken_ &= others;
            two.start(std::max<std::uint64_t>(two.quantum / arm_clock_, 1));
        }
        // Core 1's own time is that at which its turn began.
        const bool waits_for_it = awake(kOwn);
        const Picoseconds limit = waits_for_it ? time_[kOwn] + two.quantum : UINT64_MAX;
        if (p != kNobody && time_[p] < limit) {
            if (time_[p] != now || frame_open_) {
                if (!syscon_until(time_[p]))
                    continue;
                wake(time_[p], 0);
            }
            woken_ &= ~(1u << p);
            const std::uint64_t each = is_arm(p) ? arm_instruction_ / arm_clock_ : 1;
            const std::uint64_t left = until_event(p);
            const std::uint64_t wanted = each * slice(p);
            const Picoseconds before = time_[p];
            const RunResult result =
                run_slice(p, std::min(left, wanted),
                          is_arm(p) && stays_close() ? std::min(wanted + each * TwoThreads::kCloseOn, left) : left);
            if (result.reason == StopReason::Budget && result.cycles == 0 && time_[p] == before && !pause_)
                cmep.diag.stop("cpu error", "a processor was run and did nothing");
            set_asleep(p, result.reason == StopReason::Sleep);
            done += result.cycles;
            ticked = false;
            const unsigned next = first_of_the_others();
            const Picoseconds to = std::min(limit, time_[next == kNobody ? p : next]);
            if (to > scheduler.now()) {
                look_ = look_ || to - scheduler.now() >= scheduler.until_next_event();
                scheduler.advance(to - scheduler.now());
            }
            continue;
        }
        // The others sleep, or are as far ahead as they may be. What is due on the clock until then may change that.
        const Picoseconds room = waits_for_it ? limit - std::min(limit, now) : UINT64_MAX;
        const Picoseconds next = scheduler.until_next_event();
        if (p == kNobody && frame_open_) {
            if (!waits_for_it) {
                finish_frame();
                continue;
            }
            if (room) {
                look_ = true;
                const Picoseconds step = std::min({next, room, kFrameStep});
                run_syscon(now + step);
                scheduler.advance(step);
                continue;
            }
        } else if (next != UINT64_MAX && next <= room) {
            if (!waits_for_it) {
                if (std::exchange(ticked, true) && ++done >= max_instructions)
                    return end(End::Budget);
                work_.sleeps++;
                work_.slept += next;
            }
            look_ = true;
            scheduler.advance(next);
            continue;
        } else if (!waits_for_it) {
            if (time_[kOwn] > now)  // core 1 was the last, and nothing was due until it slept
                scheduler.advance(time_[kOwn] - now);
            return end(End::Asleep);
        }
        two.wait(true);
    }
}

}  // namespace vitaemu

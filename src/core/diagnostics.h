// Where a run explains itself: traces, and the report of why it stopped.
//
// Nothing here formats a value read from or written to a masked range, and payloads
// are reported by length only. Callers of event() must pass text built from names,
// addresses and sizes, never data bytes.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/bus.h"

namespace vitaemu {

enum class Channel { Mmio, Uart, Mailbox, Emmc, Syscon, Event, Arm, Irq, Cp, Net };
inline constexpr int kChannels = 10;

struct MmioRecord {
    std::uint32_t pc = 0;
    Addr addr = 0;
    unsigned size = 0;
    bool write = false;
    std::uint32_t value = 0;  // 0 when masked
    bool masked = false;
    bool control_bus = false;    // addr is a control-bus register number, not a memory address
    std::uint8_t processor = 0;  // whose it was: Diagnostics::select_processor
};

struct StopReport {
    std::string kind;  // "unmapped access", "unknown instruction", "stuck wait", "guest failure"
    std::uint32_t pc = 0;
    std::string detail;
    std::vector<MmioRecord> recent;  // the last device accesses, oldest first
};

class Diagnostics : public BusObserver {
public:
    void enable(Channel channel, bool on);
    void set_sink(std::function<void(const std::string& line)> sink);  // default: discard
    // Values of accesses in this range are never kept or formatted.
    void mask_range(Addr base, Addr size);

    void on_access(std::uint32_t pc, Addr addr, unsigned size, bool write, std::uint32_t value) override;
    // An access to a processor's control bus (a space of its own, beside memory).
    // `pending`: the register reports on something still running (a timer counting),
    // so reading it again and again is not a wait that never ends.
    void on_control_bus(std::uint32_t pc, std::uint32_t reg, bool write, std::uint32_t value, bool pending = false);
    // Whether any byte of [addr, addr + size) is in a masked range.
    bool masked(Addr addr, unsigned size = 1) const;
    // The CPU loop reports progress here.
    void note_instructions(std::uint64_t count) {
        Window& w = windows_[selected_];
        if (w.addresses == 0) {
            w.instructions = w.excused = 0;  // nothing is being polled: a computation, not a wait
        } else {
            waited(w, count);
        }
    }
    // So many can be reported before that may stop the run, whatever is read in between.
    std::uint64_t instructions_before_stop() const {
        const Window& w = windows_[selected_];
        const std::uint64_t waited = w.excused + w.instructions;
        return w.instructions >= stuck_window_ || waited >= kPatience * stuck_window_
                   ? 0
                   : std::min(stuck_window_ - w.instructions, kPatience * stuck_window_ - waited);
    }
    void event(Channel channel, const std::string& text);
    void payload(Channel channel, const std::string& what, std::size_t length);

    // The first stop is kept; later ones are ignored.
    void stop(std::string kind, std::uint32_t pc, std::string detail);
    // For devices, which do not know where the processor is: the processor says so
    // with set_pc before each access at the latest, and this form uses that.
    void set_pc(std::uint32_t pc) { pc_ = pc; }
    std::uint32_t pc() const { return pc_; }
    // In a machine with several processors the detail begins with the name of the one
    // that was running (name_processor).
    void stop(std::string kind, std::string detail);
    // For the next machine that reports here: no accesses, waits or processors from before. The
    // sink, the channels, the masks, and a stop, if there was one, stay.
    void begin_anew();
    bool stopped() const { return stopped_.load(std::memory_order_relaxed); }
    // Whether event() has somebody to tell: for callers whose text takes long to make.
    bool wants(Channel channel) const { return sink_ && enabled_[static_cast<int>(channel)]; }
    const StopReport& report() const { return report_; }

    // A wait that never ends: for this many instructions the program kept reading at
    // most two addresses and wrote nothing. Reads that stop for a quarter of the window
    // mean it went on to compute; a register reported as pending is not a stuck wait.
    void set_stuck_window(std::uint64_t instructions) { stuck_window_ = instructions; }

    // Several processors can report to one Diagnostics. Each has a stuck-wait window of
    // its own: what one reads, writes or computes says nothing about the other's wait.
    // The machine says whose turn it is before it runs that processor; accesses and
    // instructions reported from then on are that processor's. 0 is the processor of a
    // machine with only one, and the one selected to begin with. std::out_of_range for
    // an index of kProcessors or more.
    static constexpr unsigned kProcessors = 19;  // the Cmep, four ARM cores, the syscon, Venezia's eight, the VIP's
                                                 // two, the PSP's, the motion chip's, the radio chip's
    static constexpr std::uint64_t kPollGap = 256;
    static constexpr unsigned kPatience = 4;
    void select_processor(unsigned index) {
        if (index >= kProcessors)
            throw std::out_of_range("Diagnostics::select_processor");
        selected_ = index;
    }
    unsigned selected_processor() const { return selected_; }
    // Leaves this processor's accesses out of the trace and out of the last accesses of a
    // report that is not its own. More than one can be apart.
    void set_apart(unsigned index) { windows_.at(index).apart = true; }
    // What a report calls it ("core 0"); nothing by default.
    void name_processor(unsigned index, std::string name) { windows_.at(index).name = std::move(name); }
    // Whether a processor is running: out of reset and not asleep. None is to begin
    // with, which is right for a machine with one processor. A wait is only called
    // stuck while no other running processor is busy: one that computes or works with
    // devices may be about to end it. A running processor is busy unless it is in a
    // wait of its own, and it is in one only while it keeps reading and does nothing
    // else between two looks at it: kPollGap of its instructions after its last device
    // read it counts as computing, whatever it read before. The excuse is good for
    // kPatience stuck windows of the one that waits: after that its wait is reported all
    // the same, with the name of the busy one, which may be busy with something that has
    // nothing to do with it. (A poll loop reads every few instructions. One that idles
    // longer than that between two reads looks busy to the others, which costs the report
    // of a wait that involves both; its own wait is still found by the rules above.)
    void set_processor_running(unsigned index, bool running) {
        if (index >= kProcessors)
            throw std::out_of_range("Diagnostics::set_processor_running");
        set_processors_running(1u << index, running ? ~0u : 0);
    }
    // The same for several, a bit for each: those in `which` are as `running` says.
    void set_processors_running(std::uint32_t which, std::uint32_t running) {
        running_ = (running_ & ~which) | (running & which);
    }

    static std::string format(const MmioRecord& record);
    // The same with the processor's name in front, if it has one: "core 2: ...".
    std::string describe(const MmioRecord& record) const;

private:
    struct Window;
    void record(const MmioRecord& record);
    void note(const MmioRecord& record);  // into the recent list and the trace, nothing more
    void restart_window();
    void waited(Window& w, std::uint64_t count);  // note_instructions, while something is polled

    bool enabled_[kChannels] = {};
    std::function<void(const std::string&)> sink_;
    std::vector<std::pair<Addr, Addr>> masks_;
    // Where on_access last met no mask, up to the nearest ones: a program stays with a device for a while.
    std::uint64_t clear_from_ = 0, clear_to_ = 0;
    // The last sixteen.
    struct Recent {
        std::array<MmioRecord, 16> records;
        std::uint64_t count = 0;  // ever; the next one goes to count % 16
        MmioRecord& next() { return records[count++ % records.size()]; }
        std::vector<MmioRecord> list() const;  // oldest first
    };
    Recent recent_;
    std::atomic<bool> stopped_{false};  // a core can have a thread of its own
    StopReport report_;

    // One processor's wait, as far as it has been watched.
    struct Window {
        std::string name;
        bool apart = false;
        Recent recent;                         // its own, if it is apart
        std::uint64_t instructions = 0;        // in this wait, with nobody busy to excuse it
        std::uint64_t excused = 0;             // in this wait, before that
        unsigned excuse = 0;                   // the busy one, while excused is not 0
        std::uint64_t seen[kProcessors] = {};  // the others' restarts when it last looked
        std::uint64_t all_seen = 0;            // and the sum of all of them
        unsigned addresses = 0;                // 0, 1 or 2
        std::uint64_t key[2] = {};             // address, with bit 32 set for a control-bus register
        std::uint32_t value[2] = {};           // what each last read as
        std::uint32_t pc = 0;
    };
    std::uint64_t stuck_window_ = 50'000'000;
    std::array<Window, kProcessors> windows_;
    // What every processor looks at in all the others, at each turn, so it is kept together.
    std::uint32_t running_ = 0;                   // a bit for each
    std::uint32_t reading_ = 0;                   // a bit for each that has addresses in its window
    std::uint64_t since_read_[kProcessors] = {};  // instructions since the last read in the window
    std::uint64_t restarts_[kProcessors] = {};    // how often it has made progress, ever
    std::uint64_t all_restarts_ = 0;              // the sum of them
    unsigned selected_ = 0;
    bool window_has_device() const;
    const Window* busy_other();  // some other processor that is busy, or none
    std::uint32_t pc_ = 0;
};

}  // namespace vitaemu

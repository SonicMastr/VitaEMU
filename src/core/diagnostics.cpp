#include "core/diagnostics.h"

#include <algorithm>
#include <bit>
#include <cstdio>

namespace vitaemu {

static_assert(kChannels == static_cast<int>(Channel::Net) + 1);  // Net is the last one

namespace {

std::string hex8(std::uint32_t v) {
    char buf[12];
    std::snprintf(buf, sizeof buf, "%08x", v);
    return buf;
}

}  // namespace

void Diagnostics::enable(Channel channel, bool on) { enabled_[static_cast<int>(channel)] = on; }

void Diagnostics::set_sink(std::function<void(const std::string&)> sink) { sink_ = std::move(sink); }

void Diagnostics::mask_range(Addr base, Addr size) { masks_.emplace_back(base, size); }

void Diagnostics::begin_anew() {
    recent_ = {};
    windows_ = {};
    running_ = reading_ = 0;
    std::ranges::fill(since_read_, 0);
    std::ranges::fill(restarts_, 0);
    all_restarts_ = 0;
    selected_ = 0;
    pc_ = 0;
}

std::vector<MmioRecord> Diagnostics::Recent::list() const {
    std::vector<MmioRecord> out;
    for (std::uint64_t n = count - std::min<std::uint64_t>(count, records.size()); n < count; n++)
        out.push_back(records[n % records.size()]);
    return out;
}

bool Diagnostics::masked(Addr addr, unsigned size) const {
    const std::uint64_t first = addr, end = first + (size ? size : 1);
    for (const auto& [base, length] : masks_)
        if (first < std::uint64_t{base} + length && end > base)
            return true;
    return false;
}

std::string Diagnostics::format(const MmioRecord& r) {
    char head[64];
    if (r.control_bus)
        std::snprintf(head, sizeof head, "%08x %c%u control bus %04x ", r.pc, r.write ? 'W' : 'R', r.size * 8, r.addr);
    else
        std::snprintf(head, sizeof head, "%08x %c%u %08x ", r.pc, r.write ? 'W' : 'R', r.size * 8, r.addr);
    if (r.masked)
        return std::string(head) + "<masked>";
    char value[12];
    std::snprintf(value, sizeof value, "%0*x", static_cast<int>(r.size * 2), r.value);
    return std::string(head) + value;
}

std::string Diagnostics::describe(const MmioRecord& r) const {
    const std::string& name = windows_.at(r.processor).name;
    return name.empty() ? format(r) : name + ": " + format(r);
}

void Diagnostics::restart_window() {
    Window& w = windows_[selected_];
    restarts_[selected_]++;
    all_restarts_++;
    w.instructions = 0;
    w.excused = 0;
    w.addresses = 0;
    reading_ &= ~(1u << selected_);
    since_read_[selected_] = 0;
}

void Diagnostics::on_access(std::uint32_t pc, Addr addr, unsigned size, bool write, std::uint32_t value) {
    MmioRecord r;
    r.pc = pc;
    r.addr = addr;
    r.size = size;
    r.write = write;
    r.masked = masked(addr, size);
    r.value = r.masked ? 0 : value;
    record(r);
}

void Diagnostics::on_control_bus(std::uint32_t pc, std::uint32_t reg, bool write, std::uint32_t value, bool pending) {
    MmioRecord r;
    r.pc = pc;
    r.addr = reg;
    r.size = 4;
    r.write = write;
    r.value = value;
    r.control_bus = true;
    // A timer delay between two polls of a device is part of the wait on that device:
    // while one is being polled, the timer's registers neither count as progress nor
    // as something else being read. They do not keep the wait alive either: when the
    // device itself is no longer read, the window restarts (note_instructions), so one
    // look at a device followed by a long delay is not a stuck wait.
    const bool timer = reg >= 0x400 && reg <= 0x405;
    if (timer && window_has_device()) {
        note(r);
        return;
    }
    record(r);
    if (pending)
        restart_window();
}

bool Diagnostics::window_has_device() const {
    const Window& w = windows_[selected_];
    for (unsigned i = 0; i < w.addresses && i < 2; i++)
        if (!(w.key[i] >> 32))
            return true;
    return false;
}

// Some other processor is running and is not itself in a wait: it has nothing in its
// window, what is there is a read it has since left behind, or it has made progress
// since the last time this was asked and is only just reading again.
const Diagnostics::Window* Diagnostics::busy_other() {
    Window& w = windows_[selected_];
    std::uint32_t progress = 0;
    if (w.all_seen != all_restarts_) {
        w.all_seen = all_restarts_;
        for (unsigned i = 0; i < kProcessors; i++) {
            progress |= static_cast<std::uint32_t>(restarts_[i] != w.seen[i]) << i;
            w.seen[i] = restarts_[i];
        }
    }
    for (std::uint32_t others = running_ & ~(1u << selected_); others; others &= others - 1) {
        const unsigned i = static_cast<unsigned>(std::countr_zero(others));
        if (((progress | ~reading_) >> i & 1) || since_read_[i] > kPollGap)
            return &windows_[i];
    }
    return nullptr;
}

void Diagnostics::note(const MmioRecord& record) {
    const bool apart = windows_[selected_].apart;
    // Member by member: it has just been written so, and the host waits when it then reads all of it at once.
    MmioRecord& r = (apart ? windows_[selected_].recent : recent_).next();
    r.pc = record.pc;
    r.addr = record.addr;
    r.size = record.size;
    r.write = record.write;
    r.value = record.value;
    r.masked = record.masked;
    r.control_bus = record.control_bus;
    r.processor = static_cast<std::uint8_t>(selected_);
    if (!apart && wants(Channel::Mmio))
        sink_(describe(r));
}

void Diagnostics::record(const MmioRecord& r) {
    note(r);
    Window& w = windows_[selected_];

    // Stuck-wait bookkeeping: a write, or a third address, is progress.
    if (r.write) {
        restart_window();
        return;
    }
    const std::uint64_t key = r.addr | (r.control_bus ? std::uint64_t{1} << 32 : 0);
    since_read_[selected_] = 0;
    for (unsigned i = 0; i < w.addresses && i < 2; i++)
        if (w.key[i] == key) {
            // A device register that reads differently each time is being used, not
            // waited on. (The timer's own status is expected to change.)
            if (!r.control_bus && w.value[i] != r.value) {
                restart_window();
                w.pc = r.pc;
                w.key[0] = key;
                w.value[0] = r.value;
                w.addresses = 1;
                reading_ |= 1u << selected_;
            }
            return;
        }
    if (w.addresses >= 2) {
        restart_window();
        return;
    }
    if (w.addresses == 0)
        w.pc = r.pc;
    w.value[w.addresses] = r.value;
    w.key[w.addresses++] = key;
    reading_ |= 1u << selected_;
}

void Diagnostics::note_instructions(std::uint64_t count) {
    Window& w = windows_[selected_];
    if (w.addresses == 0) {
        w.instructions = w.excused = 0;  // nothing is being polled: a computation, not a wait
        return;
    }
    since_read_[selected_] += count;
    if (since_read_[selected_] > stuck_window_ / 4) {
        restart_window();  // the reads stopped: it is computing, not waiting
        return;
    }
    if (const Window* const busy = busy_other()) {
        w.excuse = static_cast<unsigned>(busy - windows_.data());
        // Whatever it waits for may be on its way, for a while.
        w.excused += w.instructions + count;
        w.instructions = 0;
    } else {
        w.instructions += count;
    }
    const std::uint64_t waited = w.excused + w.instructions;
    if (stopped_ || (w.instructions < stuck_window_ && waited < kPatience * stuck_window_))
        return;
    const auto name = [](std::uint64_t key) {
        char buf[40];
        if (key >> 32)
            std::snprintf(buf, sizeof buf, "control bus register %04x", static_cast<unsigned>(key & 0xFFFF));
        else
            std::snprintf(buf, sizeof buf, "%08x", static_cast<unsigned>(key));
        return std::string(buf);
    };
    std::string detail = (w.name.empty() ? std::string() : w.name + ": ") + "the program has only been reading " + name(w.key[0]);
    if (w.addresses == 2)
        detail += " and " + name(w.key[1]);
    detail += " for " + std::to_string(waited) + " instructions; whatever it is waiting for never happens";
    if (w.instructions < stuck_window_) {
        const std::string& busy = windows_[w.excuse].name;
        detail += "; " + (busy.empty() ? "another processor" : busy) + " was busy all along";
    }
    stop("stuck wait", w.pc, detail);
}

void Diagnostics::event(Channel channel, const std::string& text) {
    if (wants(channel))
        sink_(text);
}

void Diagnostics::payload(Channel channel, const std::string& what, std::size_t length) {
    event(channel, what + ": " + std::to_string(length) + " bytes");
}

void Diagnostics::stop(std::string kind, std::string detail) {
    const std::string& name = windows_[selected_].name;
    stop(std::move(kind), pc_, name.empty() ? std::move(detail) : name + ": " + detail);
}

void Diagnostics::stop(std::string kind, std::uint32_t pc, std::string detail) {
    if (stopped_)
        return;
    stopped_ = true;
    report_.kind = std::move(kind);
    report_.pc = pc;
    report_.detail = std::move(detail);
    report_.recent = (windows_[selected_].apart ? windows_[selected_].recent : recent_).list();
}

}  // namespace vitaemu

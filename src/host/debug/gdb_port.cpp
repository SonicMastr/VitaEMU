#include "host/debug/gdb_port.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <format>
#include <stdexcept>
#include <thread>

#include "machine/vita_machine.h"

namespace vitaemu {

namespace {

constexpr Picoseconds kLook = 1'000'000'000;  // 1 ms
constexpr std::uint32_t kPage = 0x1000;
constexpr std::uint32_t kThumb = 0x20, kMode = 0x1F, kUser = 0x10;
constexpr std::uint32_t kUserMemory = 0x4000'0000;  // from here on it is the process's

std::uint32_t sysreg(const ArmCore& c, unsigned crn, unsigned op2) { return c.sysreg(15, 0, crn, 0, op2, c.secure()); }

const char* state_text(std::uint32_t state) {
    switch (state) {
    case 1: return "running";
    case 2: return "ready";
    case 4: return "about to run";
    case 8: return "waiting";
    case 16: return "at rest";
    case 32: return "deleted";
    case 64: return "dead";
    default: return "stopped";
    }
}

struct Said {
    const char* text;
    GdbStop::Why why;
};

Said said_of(ArmCore::Fault::Why why) {
    using Fault = ArmCore::Fault::Why;
    switch (why) {
    case Fault::Undefined: return {"undefined instruction", GdbStop::Why::Undefined};
    case Fault::Fetch: return {"it went where there is no code", GdbStop::Why::Crash};
    case Fault::Bkpt: return {"bkpt", GdbStop::Why::Trap};
    case Fault::Data: break;
    }
    return {"it touched what is not there", GdbStop::Why::Crash};
}

std::string_view word_of(std::string_view& line) {
    line = line.substr(std::min(line.find_first_not_of(' '), line.size()));
    const std::string_view first = line.substr(0, line.find(' '));
    line = line.substr(first.size());
    line = line.substr(std::min(line.find_first_not_of(' '), line.size()));
    return first;
}

}  // namespace

GdbPort::GdbPort(std::uint16_t port, std::function<void(const std::string&)> say)
    : say_(std::move(say)), programs_([this](std::uint32_t physical) { return memory(physical); }) {
    if (!listener_.listen_loopback(port)) {
        throw std::runtime_error("port " + std::to_string(port) +
                                 " of 127.0.0.1 cannot be opened: something else has it");
    }
}

void GdbPort::attached(VitaMachine& machine) {
    machine_ = &machine;
    passes_ = {};
    for (unsigned n = 0; n < 4; n++) {
        machine.core(n).on_stop = [this, n](const ArmStopped& s) { return asked(n, s); };
        machine.core(n).on_fault = [this, n](const ArmCore::Fault& f) { crashed(n, f); };
    }
    machine.on_pause = [this] { hold(); };
    machine.keep_one_thread(pc_.has_value());
    if (pc_)
        place_stops();
    arm();
    if (each_)
        sample();
}

void GdbPort::detached() {
    if (!machine_)
        return;
    for (std::uint64_t* const timer : {&timer_, &sampler_}) {
        if (*timer)
            machine_->scheduler.cancel(*timer);
        *timer = 0;
    }
    for (unsigned n = 0; n < 4; n++) {
        machine_->core(n).on_stop = nullptr;
        machine_->core(n).on_fault = nullptr;
    }
    machine_->on_pause = nullptr;
    machine_ = nullptr;
    programs_.forget();
    process_ = 0;
    crash_.reset();
    once_.reset();
}

void GdbPort::arm() {
    timer_ = machine_->scheduler.schedule(kLook, [this] {
        look();
        serve();
        arm();
    });
}

// Which programs there are: a process shows itself when it is on a core.
void GdbPort::look() {
    if (!machine_->arm_released())
        return;
    machine_->stand_still();
    for (unsigned n = 0; n < 4; n++) {
        const ArmCore& c = machine_->core(n);
        if (c.secure())
            continue;
        const auto thread = programs_.look(
            {sysreg(c, 2, 0), sysreg(c, 2, 1), c.sysreg(15, 0, 13, 0, 1, false), c.sysreg(15, 0, 13, 0, 4, false)});
        if (awaited_.empty() || !thread || thread->process == process_ || !pc_)
            continue;
        if (title(thread->process).find(awaited_) != std::string::npos) {
            awaited_.clear();
            choose(thread->process);
            stopped_core_ = n;
            told({GdbStop::Why::Trap, thread->id});
        }
    }
}

std::uint32_t GdbPort::thread_on(unsigned core) {
    const ArmCore& c = machine_->core(core);
    if (!c.secure()) {
        const auto thread = programs_.look(
            {sysreg(c, 2, 0), sysreg(c, 2, 1), c.sysreg(15, 0, 13, 0, 1, false), c.sysreg(15, 0, 13, 0, 4, false)});
        if (thread && thread->process == process_)
            return thread->id;
    }
    return core + 1;
}

std::optional<unsigned> GdbPort::core_of(std::uint32_t thread) {
    if (thread >= 1 && thread <= 4)
        return thread - 1;
    for (unsigned n = 0; n < 4; n++) {
        if (thread_on(n) == thread)
            return n;
    }
    return std::nullopt;
}

std::optional<ProgramThread> GdbPort::find(std::uint32_t thread) {
    for (ProgramThread& t : programs_.threads(process_)) {
        if (t.id == thread)
            return t;
    }
    return std::nullopt;
}

bool GdbPort::lives(unsigned core) const {
    return (machine_->core(core).cpsr() & kMode) == kUser || core == stopped_core_;
}

// From inside a core's run.
bool GdbPort::asked(unsigned core, const ArmStopped& s) {
    if (!pc_ || std::exchange(passes_[core], std::nullopt) == s.pc)
        return false;
    const ArmCore& c = machine_->core(core);
    // The same addresses are something else in another process.
    if (s.address >= kUserMemory && process_ && (sysreg(c, 2, 1) & ~0x7Fu) != programs_.table(process_))
        return false;
    using Why = GdbStop::Why;
    const std::uint32_t thread = thread_on(core);
    Why why = Why::Place;
    if (s.why != ArmStopped::Why::Place) {
        why = s.why == ArmStopped::Why::Read ? Why::Read : Why::Write;
    } else if (!places_.contains(s.pc)) {
        if (!once_ || once_->at != s.pc || once_->thread != thread)
            return false;
        why = Why::Step;
    }
    stopped_core_ = core;
    told({why, thread, s.address});
    return true;
}

// From inside a core's run, before the kernel has seen it: what a program does wrong. The kernel's own aborts are
// part of its work.
void GdbPort::crashed(unsigned core, const ArmCore::Fault& f) {
    ArmCore& c = machine_->core(core);
    if ((c.cpsr() & kMode) != kUser || c.secure())
        return;
    if (!crashes_held_) {
        crashes_passed_++;
        return;
    }
    using Fault = ArmCore::Fault::Why;
    const auto process = programs_.process_of(sysreg(c, 2, 1));
    if (f.why == Fault::Undefined) {
        // The first floating-point instruction of a thread is one that the kernel waits for.
        const Bytes code = programs_.read(f.pc, 4, sysreg(c, 2, 1) & ~0x7Fu);
        if (code.size() == 4) {
            const std::uint32_t arm = rd32(code, 0);
            const std::uint32_t it = c.cpsr() & kThumb ? arm << 16 | arm >> 16 : arm;
            const bool coprocessor = (it >> 25 & 7) == 6 || (it >> 24 & 15) == 14;
            const bool vector = c.cpsr() & kThumb ? (it >> 24 & 0xEF) == 0xEF || (it >> 24) == 0xF9
                                                  : (it >> 25) == 0x79 || (it >> 24) == 0xF4;
            if ((coprocessor && (it >> 9 & 7) == 5) || vector)
                return;
        }
    }
    GdbRegisters at;
    for (unsigned n = 0; n < 15; n++)
        at.r[n] = c.reg(n);
    at.r[15] = f.pc;
    at.cpsr = c.cpsr();
    for (unsigned n = 0; n < 32; n++)
        at.d[n] = c.wide_reg(n);
    at.fpscr = c.fpscr();
    const std::uint32_t debugged = std::exchange(process_, process.value_or(process_));
    const std::uint32_t thread = thread_on(core);
    const auto [text, why] = said_of(f.why);
    say_(crash_text(thread, at, text, f.address));
    process_ = debugged;
    if (!pc_ || (process_ && process != process_))
        return;
    process_ = process.value_or(process_);
    crash_ = Crash{thread, at};
    stopped_core_ = core;
    told({why, thread});
    c.end_run();
}

void GdbPort::told(const GdbStop& stop) {
    if (!why_)
        why_ = stop;
    machine_->pause();
}

void GdbPort::send() {
    if (!pc_)
        return;
    std::size_t sent = 0;
    while (sent < out_.size()) {
        const std::size_t took =
            pc_->send(ByteSpan(reinterpret_cast<const std::uint8_t*>(out_.data()) + sent, out_.size() - sent));
        if (!took)
            break;
        sent += took;
    }
    out_.erase(0, sent);
}

void GdbPort::hang_up(const std::string& why) {
    pc_.reset();
    out_.clear();
    leave();
    if (machine_)
        machine_->keep_one_thread(false);
    say_("gdb: " + why);
}

bool GdbPort::serve() {
    if (!pc_) {
        pc_ = listener_.accept();
        if (!pc_)
            return false;
        machine_->keep_one_thread(true);
        server_.begin();
        choose();
        say_("gdb: somebody is there; the console is held" + (process_ ? ", in " + title(process_) : std::string()));
        told({});
    }
    Bytes in;
    const bool some = pc_->receive(in, 0x10000) != 0;
    if (some && !server_.take({reinterpret_cast<const char*>(in.data()), in.size()}, out_)) {
        send();
        hang_up("it has left, the console goes on");
        return true;
    }
    send();
    if (pc_ && pc_->state() == NetStream::State::Closed)
        hang_up("it has gone, the console goes on");
    return some;
}

void GdbPort::hold_now(const GdbStop& stop) {
    held_ = true;
    if (std::exchange(once_, std::nullopt))
        place_stops();
    server_.stopped(stop, out_);
    send();
}

// Between two turns, for as long as GDB wants it.
void GdbPort::hold() {
    GdbStop first = why_.value_or(GdbStop{});
    why_.reset();
    if (!first.thread) {  // asked for from outside: a thread of the program that is at work, if there is one
        stopped_core_ = 4;
        for (unsigned n = 0; n < 4 && first.thread <= 4; n++)
            first.thread = thread_on(n);
        if (first.thread <= 4) {
            const std::vector<ProgramThread> all = programs_.threads(process_);
            first.thread = all.empty() ? 1 : all.front().id;
        }
    }
    hold_now(first);
    while (held_ && pc_ && !(quit && quit())) {
        if (!serve())
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        if (held_ || !step_)
            continue;
        const std::uint32_t thread = *std::exchange(step_, std::nullopt);
        if (step(thread)) {
            const GdbStop next = why_.value_or(GdbStop{GdbStop::Why::Step, thread});
            why_.reset();
            hold_now(next);
        }
    }
    held_ = false;
    crash_.reset();
    for (unsigned n = 0; n < 4; n++)
        passes_[n] = machine_->core(n).pc();
}

bool GdbPort::step(std::uint32_t thread) {
    const auto stop_once = [&](std::uint32_t at) {
        once_ = Once{at & ~1u, thread};
        place_stops();
        return false;
    };
    const auto core = core_of(thread);
    if (!core || !lives(*core)) {  // in the kernel: until it comes back
        const auto t = find(thread);
        const auto pc = t && t->saved ? programs_.word(t->saved + Programs::frame_register(15)) : std::nullopt;
        return pc ? stop_once(*pc) : true;
    }
    ArmCore& c = machine_->core(*core);
    const std::uint32_t pc = c.pc();
    if ((c.cpsr() & kMode) == kUser) {
        const Bytes code = read(pc, 4);
        const bool thumb = c.cpsr() & kThumb;
        if (code.size() >= 2 && thumb && rd16(code, 0) >> 8 == 0xDF)
            return stop_once(pc + 2);
        if (code.size() == 4 && !thumb && (code[3] & 0xF) == 0xF && code[3] >> 4 != 0xF)
            return stop_once(pc + 4);
    }
    passes_[*core] = pc;
    stopped_core_ = *core;
    machine_->step(*core);
    passes_[*core].reset();
    return true;
}

void GdbPort::go(std::optional<std::uint32_t> step) {
    step_ = step;
    held_ = false;
}

void GdbPort::stop() {
    if (!held_)
        told({});
}

void GdbPort::leave() {
    places_.clear();
    watched_.clear();
    once_.reset();
    awaited_.clear();
    place_stops();
    step_.reset();
    held_ = false;
}

void GdbPort::place_stops() {
    if (!machine_)
        return;
    std::vector<std::uint32_t> all(places_.begin(), places_.end());
    if (once_)
        all.push_back(once_->at);
    for (unsigned n = 0; n < 4; n++) {  // one can have translated code of its own
        machine_->core(n).set_stops(all);
        machine_->core(n).watch_memory(watched_);
    }
}

bool GdbPort::stop_at(std::uint32_t address, bool on) {
    address &= ~1u;
    if (on ? places_.insert(address).second : places_.erase(address) != 0)
        place_stops();
    return true;
}

bool GdbPort::watch(std::uint32_t address, std::uint32_t size, Watch what, bool on) {
    if (!size || address + (size - 1) < address)
        return false;
    const ArmWatched it{address, size, what != Watch::Write, what != Watch::Read};
    const auto at = std::ranges::find(watched_, it);
    if (on && at == watched_.end()) {
        watched_.push_back(it);
    } else if (!on && at != watched_.end()) {
        watched_.erase(at);
    } else {
        return true;
    }
    place_stops();
    return true;
}

std::vector<GdbTarget::Thread> GdbPort::threads() {
    std::vector<Thread> all;
    std::vector<ProgramThread> found = programs_.threads(process_);
    programs_.name(found);
    for (const ProgramThread& t : found) {
        std::string state = std::format("{}, priority {}", state_text(t.state), t.priority);
        if (const auto core = core_of(t.id))
            state += std::format(", core {}{}", *core, lives(*core) ? "" : ", in the kernel");
        all.push_back({t.id, t.name, state});
    }
    // A core that was stopped in none of them, or all if there is no program.
    for (unsigned n = 0; n < 4; n++) {
        if (all.empty() || !process_ || (n == stopped_core_ && thread_on(n) == n + 1))
            all.push_back({n + 1, std::format("core {}", n), machine_->core(n).halted() ? "asleep" : "awake"});
        if (all.size() == 1 && all[0].id == n + 1)
            stopped_core_ = n;
    }
    return all;
}

std::optional<GdbRegisters> GdbPort::registers(std::uint32_t thread) {
    if (crash_ && crash_->thread == thread)
        return crash_->at;
    GdbRegisters all;
    const auto core = core_of(thread);
    if (core && (thread <= 4 || lives(*core))) {
        const ArmCore& c = machine_->core(*core);
        for (unsigned n = 0; n < 16; n++)
            all.r[n] = c.reg(n);
        all.cpsr = c.cpsr();
        for (unsigned n = 0; n < 32; n++)
            all.d[n] = c.wide_reg(n);
        all.fpscr = c.fpscr();
        return all;
    }
    // What the kernel keeps of a thread that is in it
    const auto t = find(thread);
    if (!t)
        return std::nullopt;
    all.wide = false;
    if (const auto saved = programs_.registers(*t)) {
        std::copy_n(saved->begin(), 16, all.r.begin());
        all.cpsr = saved->back();
    }
    return all;
}

bool GdbPort::set_registers(std::uint32_t thread, const GdbRegisters& all) {
    if (crash_ && crash_->thread == thread)
        return false;  // the kernel has it already
    const auto core = core_of(thread);
    if (core && (thread <= 4 || lives(*core))) {
        ArmCore& c = machine_->core(*core);
        if (all.cpsr != c.cpsr())
            c.set_cpsr(all.cpsr);
        for (unsigned n = 0; n < 15; n++) {
            if (all.r[n] != c.reg(n))
                c.set_reg(n, all.r[n]);
        }
        if (all.r[15] != c.pc())
            c.set_reg(15, (all.r[15] & ~1u) | (all.cpsr >> 5 & 1));
        for (unsigned n = 0; n < 32; n++)
            c.set_wide_reg(n, all.d[n]);
        c.set_fpscr(all.fpscr);
        return true;
    }
    const auto t = find(thread);
    if (!t || !t->saved)
        return false;
    Bytes saved = programs_.read(t->saved, Programs::kFrame, 0);
    if (saved.size() != Programs::kFrame)
        return false;
    for (unsigned n = 0; n < 17; n++) {
        const std::uint32_t value = n < 16 ? all.r[n] : all.cpsr;
        for (unsigned k = 0; k < 4; k++)
            saved[Programs::frame_register(n) + k] = static_cast<std::uint8_t>(value >> 8 * k);
    }
    return write(t->saved, saved);
}

// The page of memory at a physical address; null for a device, which reading might change, and for keys.
std::uint8_t* GdbPort::memory(std::uint32_t physical) const {
    const std::uint32_t page = physical & ~(kPage - 1);
    if (!machine_ || machine_->cmep.diag.masked(page, kPage))
        return nullptr;
    return machine_->arm_bus.ram(page, kPage);
}

Bytes GdbPort::read(std::uint32_t address, std::uint32_t size) {
    if (process_)
        return programs_.read(address, size, programs_.table(process_));
    Bytes out;  // as the core has it that is looked at
    const ArmCore& c = machine_->core(stopped_core_ % 4);
    while (out.size() < size) {
        const std::uint32_t at = address + static_cast<std::uint32_t>(out.size());
        const auto physical = c.physical(at);
        const std::uint8_t* const page = physical ? memory(*physical) : nullptr;
        if (!page)
            break;
        const std::uint32_t from = at % kPage;
        const std::uint32_t some = std::min(kPage - from, size - static_cast<std::uint32_t>(out.size()));
        out.insert(out.end(), page + from, page + from + some);
    }
    return out;
}

bool GdbPort::write(std::uint32_t address, ByteSpan data) {
    while (!data.empty()) {
        const auto physical = process_ ? programs_.physical(address, programs_.table(process_))
                                       : machine_->core(stopped_core_ % 4).physical(address);
        std::uint8_t* const page = physical ? memory(*physical) : nullptr;
        if (!page)
            return false;
        const std::uint32_t from = address % kPage;
        const std::size_t some = std::min<std::size_t>(kPage - from, data.size());
        std::copy_n(data.begin(), some, page + from);
        data = data.subspan(some);
        address += static_cast<std::uint32_t>(some);
    }
    for (unsigned n = 0; n < 4; n++)
        machine_->core(n).apply({ArmMaintenance::What::Code, {}});
    return true;
}

std::vector<GdbTarget::Library> GdbPort::libraries() {
    std::vector<Library> all;
    const std::vector<ProgramModule> found = process_ ? programs_.modules(process_) : std::vector<ProgramModule>();
    for (std::size_t n = 1; n < found.size(); n++) {
        Library l{found[n].path.empty() ? found[n].name : found[n].path, {}};
        for (const auto& s : found[n].segments)
            l.segments.push_back(s.from);
        all.push_back(std::move(l));
    }
    return all;
}

std::vector<std::uint32_t> GdbPort::program() {
    std::vector<std::uint32_t> all;
    if (const auto found = process_ ? programs_.modules(process_) : std::vector<ProgramModule>(); !found.empty()) {
        for (const auto& s : found.front().segments)
            all.push_back(s.from);
    }
    return all;
}

std::string GdbPort::title(std::uint32_t process) const {
    const std::vector<ProgramModule> all = programs_.modules(process);
    return all.empty() ? std::string() : all.front().path + " (" + all.front().name + ")";
}

void GdbPort::choose(std::uint32_t process) {
    process_ = process;
    crash_.reset();
}

bool GdbPort::choose() {
    std::uint32_t shell = 0;
    for (const std::uint32_t process : programs_.processes()) {
        const std::string is = title(process);
        if (is.empty() || programs_.threads(process).empty())
            continue;
        if (is.starts_with("vs0:") || is.starts_with("os0:")) {
            if (is.find("/shell") != std::string::npos)
                shell = process;
            continue;
        }
        choose(process);
        return true;
    }
    choose(shell);
    return shell != 0;
}

std::string GdbPort::place(std::uint32_t address, const std::vector<ProgramModule>& in) {
    for (const ProgramModule& m : in) {
        for (std::size_t n = 0; n < m.segments.size(); n++) {
            const auto& s = m.segments[n];
            if (address >= s.from && address - s.from < s.size)
                return std::format("{}{}+0x{:x}", m.name, n ? std::format("[{}]", n) : "", address - s.from);
        }
    }
    return "";
}

// What on the stack looks like the way back: behind a call, in the code of a module. Without the program's own
// tables that is all there is, and some of it may be left over from before.
std::string GdbPort::calls(const GdbRegisters& at, const std::vector<ProgramModule>& in,
                           std::uint32_t stack_end) const {
    std::string out;
    const std::uint32_t table = programs_.table(process_);
    const std::uint32_t size = stack_end > at.r[13] ? std::min(stack_end - at.r[13], 0x4000u) : 0x1000;
    const Bytes stack = programs_.read(at.r[13] & ~3u, size, table);
    unsigned found = 0;
    for (std::size_t n = 0; n + 4 <= stack.size() && found < 24; n += 4) {
        const std::uint32_t to = rd32(stack, n);
        const bool thumb = to & 1;
        const std::uint32_t back = to & ~1u;
        const std::string where = place(back, in);
        if (where.empty() || where.find('[') != std::string::npos || (!thumb && to % 4))
            continue;
        const Bytes code = programs_.read(back - 4, 4, table);
        if (code.size() != 4)
            continue;
        const std::uint32_t word = rd32(code, 0);
        const bool call =
            thumb ? ((word & 0xF800) == 0xF000 && (word >> 30) == 3) ||  // bl, blx
                        (word >> 16 & 0xFF87) == 0x4780                  // blx rm
                  : (word >> 24 & 0xF) == 0xB || (word >> 25) == 0x7D || (word & 0x0FFF'FFF0) == 0x012F'FF30;
        if (call) {
            out += std::format("    {:08x}  {}\n", back, where);
            found++;
        }
    }
    return out;
}

std::string GdbPort::crash_text(std::uint32_t thread, const GdbRegisters& at, const char* why, std::uint32_t address) {
    const std::vector<ProgramModule> in = programs_.modules(process_);
    std::string out = "crash: " + title(process_) + ": " + why;
    if (address)
        out += std::format(" at {:08x}", address);
    std::uint32_t end = 0;
    std::vector<ProgramThread> all = programs_.threads(process_);
    programs_.name(all);
    for (const ProgramThread& t : all) {
        if (t.id == thread) {
            out += std::format(", thread {:x} \"{}\"", thread, t.name);
            end = t.stack + t.stack_size;
        }
    }
    out += std::format("\n    pc {:08x}  {}\n    lr {:08x}  {}\n", at.r[15], place(at.r[15], in), at.r[14],
                       place(at.r[14] & ~1u, in));
    for (unsigned n = 0; n < 14; n++) {
        const std::string name = n == 13 ? "sp" : "r" + std::to_string(n);
        out += std::format("{}{:>4} {:08x}", n % 7 ? " " : "    ", name, at.r[n]) + (n % 7 == 6 ? "\n" : "");
    }
    return out + "  what may be its callers:\n" + calls(at, in, end);
}

// All cores each so often, by the machine's own clock: the console does not notice, and two runs that are alike
// give the same.
void GdbPort::sample() {
    sampler_ = machine_->scheduler.schedule(*each_, [this] {
        machine_->stand_still();
        sampled_++;
        for (unsigned n = 0; n < 4; n++) {
            const ArmCore& c = machine_->core(n);
            if (c.secure() || c.halted())
                continue;
            const auto t = programs_.look(
                {sysreg(c, 2, 0), sysreg(c, 2, 1), c.sysreg(15, 0, 13, 0, 1, false), c.sysreg(15, 0, 13, 0, 4, false)});
            samples_[{t ? t->process : 0, t ? t->id : n + 1, c.pc()}]++;
        }
        sample();
    });
}

std::string GdbPort::profile(std::string_view rest) {
    const std::string_view what = word_of(rest);
    if (what == "on") {
        std::uint64_t us = 0;
        for (const char c : word_of(rest))
            us = c >= '0' && c <= '9' && us < 1'000'000 ? us * 10 + static_cast<std::uint64_t>(c - '0') : 0;
        samples_.clear();
        sampled_ = 0;
        each_ = (us ? us : 100) * 1'000'000;
        if (!sampler_)
            sample();
        return std::format("a sample of each core every {} us of the console's time\n", *each_ / 1'000'000);
    }
    if (what != "off" || !each_)
        return "monitor profile on [<microseconds>], and then off [<file>]\n";
    machine_->scheduler.cancel(sampler_);
    sampler_ = 0;
    each_.reset();
    std::map<std::uint32_t, std::vector<ProgramModule>> modules;
    std::map<std::uint32_t, std::string> names;
    std::map<std::uint32_t, std::uint64_t> threads;
    std::vector<std::pair<std::uint64_t, Sample>> all;
    for (const auto& [where, count] : samples_) {
        all.emplace_back(count, where);
        threads[where.thread] += count;
        if (where.process && !modules.contains(where.process)) {
            modules[where.process] = programs_.modules(where.process);
            std::vector<ProgramThread> in = programs_.threads(where.process);
            programs_.name(in);
            for (const ProgramThread& t : in)
                names[t.id] = t.name;
        }
    }
    std::ranges::sort(all, [](const auto& a, const auto& b) { return a.first > b.first; });
    const auto share = [&](std::uint64_t n) {
        return 100 * static_cast<double>(n) / static_cast<double>(std::max<std::uint64_t>(sampled_, 1));
    };
    const auto line = [&](std::uint64_t count, const Sample& s) {
        std::string where = s.process ? place(s.pc, modules[s.process]) : "";
        if (where.empty())
            where = s.pc < kUserMemory ? "kernel" : "?";
        return std::format("{:8} {:6.2f} % {:x} {:08x} {}\n", count, share(count), s.thread, s.pc, where);
    };
    const std::string file(rest);
    if (!file.empty()) {
        std::FILE* const f = std::fopen(file.c_str(), "w");
        if (!f)
            return "that file cannot be written\n";
        for (const auto& [count, where] : all)
            std::fputs(line(count, where).c_str(), f);
        std::fclose(f);
    }
    std::string out = std::format("{} samples\n", sampled_);
    std::vector<std::pair<std::uint64_t, std::uint32_t>> busy;
    busy.reserve(threads.size());
    for (const auto& [thread, count] : threads)
        busy.emplace_back(count, thread);
    std::ranges::sort(busy, std::greater());
    for (const auto& [count, thread] : busy) {
        out += std::format("{:6.2f} % of a core: {:x} {}\n", share(count), thread,
                           thread <= 4 ? "core " + std::to_string(thread - 1) + " in no program" : names[thread]);
    }
    for (std::size_t n = 0; n < std::min<std::size_t>(all.size(), 20); n++)
        out += line(all[n].first, all[n].second);
    return out;
}

std::string GdbPort::command(std::string_view line) {
    std::string_view rest = line;
    const std::string_view what = word_of(rest);
    if (what == "programs") {
        std::string out;
        for (const std::uint32_t process : programs_.processes())
            out += std::format("{}{:x} {}\n", process == process_ ? "* " : "  ", process, title(process));
        return out.empty() ? "none yet\n" : out;
    }
    if (what == "program") {
        for (const std::uint32_t process : programs_.processes()) {
            if (!rest.empty() &&
                (std::format("{:x}", process) == rest || title(process).find(rest) != std::string::npos)) {
                choose(process);
                return title(process) + "\nNow \"info threads\", and \"file\" with its ELF.\n";
            }
        }
        return "no program like that: monitor programs\n";
    }
    if (what == "wait") {
        awaited_ = rest;
        return rest.empty() ? "nothing is waited for\n"
                            : "when a program with \"" + awaited_ + "\" in its path starts, the console is held\n";
    }
    if (what == "modules") {
        std::string out;
        for (const ProgramModule& m : programs_.modules(process_)) {
            for (std::size_t n = 0; n < m.segments.size(); n++) {
                out += std::format("{:08x} {:8x} {}{}\n", m.segments[n].from, m.segments[n].size, m.name,
                                   n ? "" : "  " + m.path);
            }
        }
        return out.empty() ? "none\n" : out;
    }
    if (what == "where") {
        std::string out;
        const std::vector<ProgramModule> in = programs_.modules(process_);
        for (const Thread& t : threads()) {
            const GdbRegisters at = registers(t.id).value_or(GdbRegisters{});
            out += std::format("{:x} \"{}\", {}\n    pc {:08x}  {}\n    lr {:08x}  {}\n", t.id, t.name, t.state,
                               at.r[15], place(at.r[15], in), at.r[14], place(at.r[14] & ~1u, in));
            const auto of = find(t.id);
            if (!rest.empty())
                out += calls(at, in, of ? of->stack + of->stack_size : 0);
        }
        return out;
    }
    if (what == "profile")
        return profile(rest);
    if (what == "crashes") {
        if (rest == "on" || rest == "off")
            crashes_held_ = rest == "on";
        return std::format("crashes hold the console: {}; {} passed over\n", crashes_held_ ? "yes" : "no",
                           crashes_passed_);
    }
    if (what == "caches") {
        if (rest == "on")
            machine_->time_arm_caches();
        return machine_->arm_caches() ? "the cores wait for their caches\n"
                                      : "the cores do not wait: monitor caches on\n";
    }
    if (what == "cores") {
        std::string out;
        for (unsigned n = 0; n < 4; n++) {
            const ArmCore& c = machine_->core(n);
            out += std::format(
                "core {}: pc {:08x} cpsr {:08x} ttbr0 {:08x} ttbr1 {:08x} context {:08x} thread {:08x} {:x}{}\n", n,
                c.pc(), c.cpsr(), sysreg(c, 2, 0), sysreg(c, 2, 1), sysreg(c, 13, 1), sysreg(c, 13, 4), thread_on(n),
                c.halted() ? " asleep" : "");
        }
        return out;
    }
    return "monitor programs            what runs; * is the one that is debugged\n"
           "monitor program <text>      another one, by its number or a part of its path\n"
           "monitor wait <text>         hold the console when such a program starts\n"
           "monitor modules             where the program's modules are\n"
           "monitor where [calls]       what each thread is doing\n"
           "monitor profile on [<us>]   see where the cores spend their time\n"
           "monitor profile off [<file>]\n"
           "monitor crashes on|off      whether they hold the console; off for a program that catches its own\n"
           "monitor caches on           from now on as with --arm-caches\n"
           "monitor cores               the four cores\n";
}

}  // namespace vitaemu

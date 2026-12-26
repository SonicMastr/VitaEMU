#include "hw/gpu/sgx.h"

#include <cstdio>
#include <string>

#include "hw/gpu/transfer.h"

namespace vitaemu {

namespace {
// Banks of 0x4000 bytes: every core at once, what the cores share, then each core's own.
constexpr Addr kBankSize = 0x4000, kFirstCore = 2;
constexpr Addr kClocks = 0x008, kClockStatus = 0x010, kClearStatus2 = 0x114, kStatus2 = 0x118, kEnable2 = 0x110;
constexpr Addr kStatus = 0x12C, kEnable = 0x130, kClear = 0x134;
constexpr std::uint32_t kTold = 0x4000, kMaster = 0x80000000;  // of the status: the microkernel's own event
constexpr Addr kTasks0 = 0xB10, kTasks1 = 0xB1C, kTimer = 0x144;
constexpr Addr kEventProgram = 0xA68, kStart = 0x8AC0, kKick = 0x8AC8;
constexpr Addr kBank0 = 0xC78, kDirectory0 = 0xC84, kDirectory1 = 0xC38, kCodeBase = 0xA0C;
constexpr Addr kSharedClocks = 0x4008, kSharedClocks2 = 0x4024;
// The control block, and what it points at.
constexpr Addr kHost = 0x04, kRing = 0x08, kCommands = 0xB4;
constexpr Addr kInitStatus = 0x00, kPowerStatus = 0x04, kCleanupStatus = 0x08;
constexpr std::uint32_t kPower = 0x08A, kHold = 0x0A1, kForget = 0x113;  // commands
constexpr std::uint32_t kOff = 0x2C, kIdle = 0x04;  // of the power status: idle is done; off is done as well, and there is no work

std::string hex(std::uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%x", static_cast<unsigned>(v));
    return text;
}

// The registers that keep what is written, by bank; the first bank's are written for every
// core. What they set up is for the cores that do not run.
constexpr Addr kEveryCore[] = {0x000, 0x004, 0x01C, 0x040, 0x078, 0x110, 0x130, 0x13C, 0x800, 0x804, 0x814, 0x818, 0xA00, 0xA0C, 0xA10, 0xA14, 0xA18,
                               0xA1C, 0xA20, 0xA24, 0xA28, 0xA2C, 0xA30, 0xA34, 0xA38, 0xA3C, 0xA40, 0xA44, 0xA48, 0xA58, 0xA68, 0xA6C, 0xA70, 0xA74,
                               0xA7C, 0xA80, 0xAB8, 0xABC, 0xAC4, 0xB30, 0xBB4, 0xC00, 0xC38, 0xC3C, 0xC40, 0xC44, 0xC48, 0xC4C, 0xC50, 0xC74, 0xC78,
                               0xC84, 0xE80};
constexpr Addr kShared[] = {0x4000, 0x4004, 0x4020, 0x4080, 0x4144, 0x414C, 0x4808, 0x4A58, 0x4C00, 0x4D00, 0x4D04};
constexpr Addr kEachCore[] = {0x090, 0x094, 0x098, 0x09C, 0xA58, 0xA68, 0xA6C, 0xA70, 0xBA0};
}  // namespace

Sgx::Sgx(Bus& bus, Diagnostics& diag, Scheduler& scheduler, std::function<Picoseconds()> now)
    : bus_(bus), diag_(diag), scheduler_(scheduler), now_(now), parts_(scheduler, std::move(now)), queues_(bus), renderer_(bus) {
    queues_.on_done = [this] { tell_host(); };
    queues_.on_start = [this](GpuPart part, std::uint64_t clocks, std::function<void()> end) {
        parts_.begin(part, clocks, [this, end = std::move(end)] {
            attempt([&] {
                end();
                if (waiting_)
                    commands();
                queues_.run();
            });
            update();
        });
    };
    queues_.on_geometry = [this](GpuMemory& memory, const GpuQueues::Geometry& command) { return renderer_.geometry(memory.directory(), command, code_bases()); };
    queues_.on_scene = [this](GpuMemory& memory, const GpuQueues::Geometry& command) { return renderer_.scene(memory.directory(), command, code_bases()); };
    queues_.on_transfer = [this](GpuMemory& memory, const std::vector<std::uint32_t>& words) {
        GpuView view(bus_, memory.directory());
        return transfer(view, words);
    };
    reset();
}

void Sgx::run_microkernel(bool itself) {
    units_.reset();
    if (!itself)
        return;
    units_ = std::make_unique<GpuUnits>(bus_, scheduler_, parts_, renderer_, now_);
    units_->on_later = [this](const std::function<void()>& work) {
        attempt(work);
        update();
    };
}

void Sgx::set_clock(std::uint64_t hz) {
    parts_.set_clock(hz);
    if (units_)
        units_->set_clock(hz);
}

void Sgx::reset() {
    regs_.clear();
    for (const Addr at : kEveryCore)
        regs_[at] = 0;
    for (const Addr at : kShared)
        regs_[at] = 0;
    for (Addr core = kFirstCore; core < kFirstCore + 4; core++)
        for (const Addr at : kEachCore)
            regs_[core * kBankSize + at] = 0;
    regs_[kStatus] = regs_[kStatus2] = 0;
    parts_.reset();
    queues_.reset();
    renderer_.reset();
    running_ = waiting_ = false;
    control_ = 0;
    if (units_)
        units_->reset();
}

std::uint32_t& Sgx::reg(Addr offset) {
    const auto found = regs_.find(offset);
    if (found == regs_.end())
        throw UnmappedOffset(name(), offset);
    return found->second;
}

std::uint32_t Sgx::read(Addr offset, unsigned size) {
    if (size != 4)
        throw UnmappedOffset(name(), offset);
    if (units_)
        return units_->read(offset);
    const Addr bank = offset / kBankSize;
    // No clock is on while nothing is being done, and the driver does not ask at another time.
    if (offset == kSharedClocks || offset == kSharedClocks2 || (bank >= kFirstCore && bank < kFirstCore + 4 && (offset % kBankSize == kClockStatus || offset % kBankSize == kClocks)))
        return 0;
    // What the microkernel last did, which the driver watches to tell that it is alive: it
    // looks at least at its timer, a thousand times a second.
    if (offset == kTasks0)
        return running_ ? static_cast<std::uint32_t>(now_() / 1'000'000'000) : 0;
    if (offset == kTasks1)
        return 0;
    if (offset == kTimer)
        return static_cast<std::uint32_t>(now_() / 100'000);  // STANDINS row 103
    return reg(offset);
}

void Sgx::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size != 4)
        throw UnmappedOffset(name(), offset);
    if (units_) {
        attempt([&] { units_->write(offset, value); });
        return update();
    }
    switch (offset) {
    case kClear:
        reg(kStatus) &= ~(value & ~kMaster);
        break;
    case kClearStatus2:
        reg(kStatus2) &= ~value;
        break;
    case kStart:
        if (value & 1)
            start();
        break;
    case kKick:
        if (value & 1)
            kick();
        break;
    default:
        reg(offset) = value;
        break;
    }
    update();
}

void Sgx::update() {
    if (on_interrupt)
        on_interrupt(units_ ? units_->interrupt() : (reg(kStatus) & reg(kEnable)) || (reg(kStatus2) & reg(kEnable2)));
}

void Sgx::tell_host() { reg(kStatus) |= kTold; }

GpuMemory Sgx::microkernel_memory() {
    const unsigned directory = reg(kBank0) & 15;
    return {bus_, reg(directory ? kDirectory1 + 4 * (directory - 1) : kDirectory0)};
}

CodeBases Sgx::code_bases() {
    CodeBases bases;  // each with what kind of task uses it, above the address
    for (Addr n = 0; n < bases.size(); n++)
        bases[n] = (reg(kCodeBase + 4 * n) & 0x03FF'FFFF) << 6;
    return bases;
}

void Sgx::start() {
    // The first event runs the program of the events, and what that program gives to its
    // task is where the control block is.
    try {
        GpuMemory memory = microkernel_memory();
        control_ = memory.word(reg(kEventProgram) + 0x10);
        memory.set_word(memory.word(control_ + kHost) + kInitStatus, 1);
    } catch (const GpuFault& fault) {
        diag_.stop("gpu", std::string("its microkernel does not start: ") + fault.what());
        return;
    }
    running_ = true;
    diag_.event(Channel::Event, "gpu: started; a model answers for its microkernel");
}

void Sgx::frame() {
    try {
        renderer_.frame();
    } catch (const std::runtime_error& failure) {
        diag_.stop("gpu", failure.what());
    }
}

void Sgx::finish() {
    try {
        renderer_.finish();
    } catch (const std::runtime_error& failure) {
        diag_.stop("gpu", failure.what());
    }
}

template <typename Work>
void Sgx::attempt(Work&& work) {
    try {
        work();
    } catch (const GpuUnknown& unknown) {
        diag_.stop("gpu", unknown.what());
    } catch (const GpuFault& fault) {
        diag_.stop("gpu", fault.what());
    }
}

void Sgx::kick() {
    if (!running_) {
        diag_.stop("gpu", "a command, and its microkernel has not started");
        return;
    }
    attempt([this] { commands(); });
}

void Sgx::commands() {
    GpuMemory memory = microkernel_memory();
    const std::uint32_t ring = memory.word(control_ + kRing), list = memory.word(control_ + kCommands);
    for (std::uint32_t next = memory.word(ring + 4) & 0xFF; next != (memory.word(ring) & 0xFF); next = (next + 1) & 0xFF) {
        std::array<std::uint32_t, 8> words{};
        for (unsigned n = 0; n < words.size(); n++)
            words[n] = memory.word(list + 32 * next + 4 * n);
        // Power, a context's hold and what is forgotten: what has begun ends first, and nothing
        // else begins.
        waiting_ = (words[0] == kPower || words[0] == kHold || words[0] == kForget) && queues_.busy();
        queues_.hold(waiting_);
        if (waiting_)
            return;
        command(words[0], words);
        if (diag_.stopped())
            return;
        memory.set_word(ring + 4, (next + 1) & 0xFF);
    }
}

void Sgx::command(std::uint32_t function, const std::array<std::uint32_t, 8>& words) {
    // The driver names a command by where its code is in the microkernel.
    GpuMemory memory = microkernel_memory();
    const std::uint32_t host = memory.word(control_ + kHost);
    switch (function) {
    case kPower:  // power: off, idle or on again
        if (words[3] == 1)
            running_ = false;
        if (words[3] != 3)
            memory.set_word(host + kPowerStatus, memory.word(host + kPowerStatus) | (words[3] == 1 ? kOff : kIdle));
        break;
    case kHold: {  // a context may not go on, or may again
        const std::uint32_t flags = memory.word(words[2]);
        memory.set_word(words[2], words[3] == 2 ? flags & ~0x10u : flags | 0x10u);
        break;
    }
    case kForget:  // forget a context or a render target: none is ever kept
        memory.set_word(host + kCleanupStatus, memory.word(host + kCleanupStatus) | 1);
        break;
    case 0x130:  // look at the queues again
        queues_.run();
        break;
    case 0x0F6:
        queues_.geometry(memory, words[3]);
        queues_.run();
        break;
    case 0x0C1:
        queues_.transfer(memory, words[3]);
        queues_.run();
        break;
    case 0x151:
        misc_info(words[3]);
        break;
    default:
        diag_.stop("gpu", "command " + hex(function) + ": the model of its microkernel has no answer to it");
        break;
    }
}

void Sgx::misc_info(std::uint32_t at) {
    // What the microkernel was built for and, if asked for, how long its structures are.
    static constexpr std::uint32_t kFeatures[] = {0x20106, 0x0, 0x10711, 0x13A5, 0x21F, 0x20106, 0x30322518};
    static constexpr std::uint32_t kSizes[] = {0xE8, 0x70, 0x2A4, 0x1E0, 0x4C0, 0xDC, 0x104, 0x3C, 0x6C, 0x220, 0x84, 0x9C, 0xB4, 0x84, 0x20};
    GpuMemory memory = microkernel_memory();
    for (unsigned n = 0; n < std::size(kFeatures); n++)
        memory.set_word(at + 4 + 4 * n, kFeatures[n]);
    const std::uint32_t flags = memory.word(at);
    if (flags & 2)
        for (unsigned n = 0; n < std::size(kSizes); n++)
            memory.set_word(at + 0x24 + 4 * n, kSizes[n]);
    memory.set_word(at, flags | 1);
}

}  // namespace vitaemu

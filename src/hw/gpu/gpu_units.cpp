#include "hw/gpu/gpu_units.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <tuple>
#include <utility>

#include "hw/gpu/texture.h"  // GpuUnknown
#include "hw/gpu/transfer.h"

namespace vitaemu {

namespace {
// Banks of 0x4000 bytes: every core at once, what the cores share, then each core's own.
constexpr Addr kBankSize = 0x4000, kFirstCore = 2, kSize = 0x20000;
constexpr unsigned kCores = 4;
constexpr Addr kClocks = 0x008, kClockStatus = 0x010, kSharedClocks = 0x4008, kSharedClocks2 = 0x4024;

// What has happened, by a bit each, and where a bit is taken back. Two for the driver, which each have
// a mask for the interrupt; the others are only looked at.
constexpr Addr kStatus = 0x12C, kEnable = 0x130, kClear = 0x134, kStatus2 = 0x118, kEnable2 = 0x110, kClear2 = 0x114;
constexpr Addr kSharedStatus = 0x412C, kSharedClear = 0x4134;
constexpr Addr kCacheStatus = 0x138, kCacheClear = 0x140, kSharedCacheStatus = 0x4D10, kSharedCacheClear = 0x4D14;
constexpr Addr kSharedTilerStatus = 0x436C, kSharedTilerClear = 0x4370;

constexpr Addr kTimer = 0x144, kTasks = 0xB10, kStart = 0x8AC0, kKick = 0x8AC8, kCountdown = 0x8ACC;
constexpr Addr kEventProgram = 0x8A68, kEventRows = 0x8A6C, kSupervisor = 0x8BA0, kLoopback = 0xB04;
constexpr Addr kBanks = 0xC78, kDirectory0 = 0xC84, kDirectory1 = 0xC38, kInvalidate = 0xC34, kCodeBase = 0xA0C;
constexpr std::uint32_t kCounts = 1u << 24;  // of the countdown

// Events, in the first word of the PDS, and in the second
constexpr std::uint32_t kTimerEvent = 0x2, kHostEvent = 0x40;

// What a request is answered with: a bit in a status register, once it is done, which is at once here.
struct Answer {
    Addr asked;
    std::uint32_t with;
    Addr status;
    std::uint32_t bit;
};
constexpr Answer kAnswers[] = {
    {0x380, 1, kStatus2, 0x20},  // the region headers are ready
    // The state of the geometry memory stored, cleared, loaded; the same for the control stream, and
    // for the transformation of vertices
    {0x694, 1, kStatus, 0x10}, {0x694, 2, kStatus, 0x40}, {0x694, 4, kStatus, 0x20},
    {0x698, 1, kStatus, 0x80}, {0x698, 2, kStatus, 0x200}, {0x698, 4, kStatus, 0x100},
    {0x24C, 4, kStatus, 0x8'0000}, {0x24C, 1, kStatus, 0x10'0000}, {0x24C, 2, kStatus, 0x20'0000},
    // Where the tail of each tile's list is, written back or forgotten; and a context's memory given back
    {0x224, 0x4000'0000, kStatus, 0x400}, {0x224, 0x8000'0000, kStatus, 0x800}, {0x6A0, 1, kStatus, 0x100'0000},
    // Caches: of what was fetched for textures, for the shaders' memory
    {0x810, 1, kStatus2, 0x80}, {0x808, 1, kStatus, 0x400'0000},
    // Those of the data masters: programs' code, constants, and what is kept of either for pixels
    {0xAE0, 1, kCacheStatus, 1}, {0xAD0, 1, kCacheStatus, 2}, {0xAD4, 1, kCacheStatus, 4},
    // The counters of the control stream's batches
    {0x435C, 1, 0x4360, 1}, {0x4368, 1, kSharedTilerStatus, 1},
};
// What needs no answer: resets, caches that are forgotten at once, counters, and geometry memory's way back
constexpr Addr kRevision = 0x024;  // of the chip, which the driver compares with what the microkernel is made for
constexpr Addr kNoMatter[] = {0x040, 0x080, 0x320, 0x43C, 0x658, 0x65C, 0x69C, 0xA08, 0xE80, 0x4320};

// The unit that hands out geometry memory: the lists of free pages, for what is being made and what
// is being drawn, come from the first registers and are read back from the others. The renderer
// keeps geometry for itself, so no page is ever taken. STANDINS row 103.
constexpr Addr kListLoads[2] = {0x684, 0x680}, kListAt[2] = {0x61C, 0x604}, kListBefore[2] = {0x648, 0x64C}, kListTaken[2] = {0x638, 0x660};
constexpr Addr kListNow[2] = {0x700, 0x70C}, kListNowBefore[2] = {0x710, 0x71C}, kListPages[2] = {0x724, 0x728}, kListAllPages[2] = {0x72C, 0x730};

constexpr Addr kGeometryStarts = 0x200, kPictureStarts = 0x428, kCopies = 0x4180, kStateStarts = 0x24C;
constexpr std::uint32_t kGeometryDone = 0x2000, kGeometryEvent = 0x10, kPictureDone = 0x4'0000 | 1, kPictureEvent = 0x4 | 0x8;
constexpr std::uint32_t kCopyDone = 0x800'0000, kCopyEvent = 0x1000;

// The words of a geometry command that the registers have, for the renderer
constexpr struct {
    unsigned word;
    Addr offset;
} kGeometry[] = {{19, 0x821C}, {142, 0x204}, {147, 0x218}, {148, 0x238}, {149, 0x23C}, {158, 0x240}, {159, 0x244}, {160, 0x248}, {161, 0xA04}, {165, 0x250}};
constexpr unsigned kFlags = 1, kPrimitiveControl = 7, kTilerControl = 147;
constexpr Addr kMasters = 0xA74;
// A command has two values for these: for geometry that starts, with one bit more, and for what is taken
// up again. And what the microkernel adds to the tiler's: how it starts.
constexpr std::uint32_t kMastersOfPrimitives = 0x3400'0000, kTilerStarts = 0x0130'0000;

// And those of a picture's details, in their order
constexpr Addr kDetails[] = {
    0x084C0, 0x0C4C0, 0x104C0, 0x144C0, 0x0CAC, 0x0CB0, 0x0400, 0x0414, 0x042C, 0x0424, 0x044C, 0x0408, 0x4510, 0x4514, 0x4518, 0x451C,
    0x00528, 0x00520, 0x00524, 0x00148, 0x0418, 0x041C, 0x0420, 0x850C, 0xC50C, 0x1050C, 0x1450C, 0x0480, 0x0484, 0x0488, 0x048C, 0x0490,
    0x004B8, 0x004BC, 0x004C4, 0x004CC, 0x04C8, 0x04DC, 0x0800, 0x0A5C, 0x0A60, 0x0A64, 0x0A84, 0x0A88, 0x0A8C, 0x0A90, 0x0A94, 0x0A98,
    0x00B20, 0x00B24, 0x00B28, 0x00A9C, 0x081C, 0x0820, 0x0824, 0x0828, 0x0834, 0x0838, 0x083C, 0x0840, 0x082C, 0x0844, 0x0830, 0x0848};
constexpr Addr kPictureOf = 0x408, kBackground = 0x4C4;

// The registers that keep what is written: ranges, each from the first to the last
constexpr Addr kKept[][2] = {
    {0x000, 0x004}, {0x01C, 0x01C}, {0x020, 0x024}, {0x078, 0x078}, {0x090, 0x09C}, {kEnable2, kEnable2}, {kEnable, kEnable}, {0x13C, 0x13C},
    {0x148, 0x148}, {0x204, 0x220}, {0x228, 0x248}, {0x250, 0x250}, {0x388, 0x388}, {0x400, 0x424}, {0x42C, 0x42C}, {0x44C, 0x44C}, {0x480, 0x490},
    {0x4B8, 0x4DC}, {0x50C, 0x50C}, {0x520, 0x528}, {0x600, 0x604}, {0x614, 0x63C}, {0x648, 0x64C}, {0x660, 0x664}, {0x700, 0x750}, {0x800, 0x804},
    {0x814, 0x848}, {0xA00, 0xA04}, {0xA0C, 0xA48}, {0xA58, 0xA74}, {0xA7C, 0xA80}, {0xA84, 0xAA0}, {0xAB8, 0xABC}, {0xAC4, 0xAC4}, {0xB20, 0xB30},
    {0xBB4, 0xBB4}, {0xC00, 0xC04}, {kDirectory1, 0xC50}, {0xC74, 0xC78}, {kDirectory0, kDirectory0}, {0xC90, 0xC90}, {0xCAC, 0xCB0},
    {0x4000, 0x4004}, {0x4020, 0x4020}, {0x4080, 0x4080}, {0x4144, 0x4144}, {0x414C, 0x414C}, {0x4324, 0x4324}, {0x4360, 0x4360}, {0x4408, 0x4408},
    {0x4510, 0x451C}, {0x4670, 0x4670}, {0x4754, 0x4754}, {0x4800, 0x4830}, {0x4A58, 0x4A58}, {0x4C00, 0x4C00}, {0x4D00, 0x4D04},
};
constexpr Addr kKeptByCores[][2] = {{0x090, 0x09C}, {0x21C, 0x23C}, {0x274, 0x274}, {0x310, 0x310}, {0x4C0, 0x4C0}, {0x50C, 0x50C}, {0x634, 0x634},
                                    {0xA44, 0xA44}, {0xA58, 0xA58}, {0xA68, 0xA70}, {0xAE8, 0xAE8}, {0xB44, 0xB44}, {0xB7C, 0xB7C}, {0xBA0, 0xBA0}};

// What changes while a part works, by which the microkernel tells that it still does: within the
// first bank or one of a core's. The counters of a core's tasks say above whether all have ended,
// which the microkernel waits for once it holds a part back: here it always is so.
constexpr Addr kCounters = 0xB08, kLastCounter = 0xB98;
constexpr std::uint32_t kAllEnded = 0x1'0000;
constexpr struct {
    Addr first, last;
    GpuPart part;
} kProgress[] = {{0x900, 0x90C, GpuPart::Geometry}, {0x910, 0x924, GpuPart::Pixels}, {0xB08, 0xB08, GpuPart::Pixels}, {0xB0C, 0xB0C, GpuPart::Geometry},
                 {0xB14, 0xB14, GpuPart::Pixels}, {0xB18, 0xB18, GpuPart::Geometry}, {0xB88, 0xB88, GpuPart::Pixels}, {0xB8C, 0xB8C, GpuPart::Geometry},
                 {0xB94, 0xB94, GpuPart::Pixels}, {0xB98, 0xB98, GpuPart::Geometry}, {0x4E4, 0x4E4, GpuPart::Pixels}, {0x2A00, 0x2A00, GpuPart::Geometry}};
constexpr struct {
    Addr offset;
    GpuPart part;
} kSharedProgress[] = {{0x4334, GpuPart::Geometry}, {0x417C, GpuPart::Transfers}};
// Two bits for each of a core's 16 tasks, in several units: it does nothing. In the first of them
// the one that looks finds itself at work.
constexpr Addr kWhatRuns = 0xAA4, kTasksAtRest[] = {0xAA8, 0xB80, 0xB84};
constexpr std::uint32_t kAtRest = 0xAAAA'AAAA, kFirstRuns = 1;

std::string hex(std::uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%x", static_cast<unsigned>(v));
    return text;
}
}  // namespace

GpuUnits::GpuUnits(Bus& bus, Scheduler& scheduler, GpuParts& parts, Renderer& renderer, std::function<Picoseconds()> now)
    : bus_(bus), scheduler_(scheduler), parts_(parts), renderer_(renderer), now_(std::move(now)), regs_(kSize / 4), known_(kSize / 4) {
    const auto keep = [this](Addr first, Addr last) {
        for (Addr at = first; at <= last; at += 4)
            known_[at / 4] = true;
    };
    for (const auto& [first, last] : kKept)
        keep(first, last);
    for (const auto& [first, last] : kKeptByCores)
        for (Addr core = kFirstCore; core < kFirstCore + kCores; core++)
            keep(core * kBankSize + first, core * kBankSize + last);
    for (const Addr status : {kStatus, kStatus2, kSharedStatus, kCacheStatus, kSharedCacheStatus, kSharedTilerStatus})
        known_[status / 4] = true;
    reset();
}

void GpuUnits::reset() {
    std::fill(regs_.begin(), regs_.end(), 0);
    if (timer_)
        scheduler_.cancel(std::exchange(timer_, 0));
    core_.reset();
    forget_pages();
    pending_ = {};
    copy_.clear();
    running_ = inside_ = fresh_ = false;
    reg(0x4754) = 7;  // the unit for geometry memory has nothing to do
    reg(kRevision) = 0x20106;
    events_ = instructions_ = 0;
}

void GpuUnits::set_clock(std::uint64_t hz) { hz_ = hz; }

std::uint32_t GpuUnits::read(Addr offset) const {
    const Addr bank = offset / kBankSize, in_bank = offset % kBankSize;
    // No clock is on while nothing is being done, and the driver does not ask at another time.
    if (offset == kSharedClocks || offset == kSharedClocks2 || (bank >= kFirstCore && bank < kFirstCore + kCores && (in_bank == kClockStatus || in_bank == kClocks)))
        return 0;
    if (offset == kTasks)  // how many tasks there were; none is left
        return 0x1'0000 | (events_ & 0xFFFF);
    if (offset == kTasks + 0xC)
        return 0;
    if (offset == kTimer)
        return static_cast<std::uint32_t>(now_() / 100'000);  // STANDINS row 103
    if (offset >= kSize || !known_[offset / 4])
        throw UnmappedOffset("gpu", offset);
    return reg(offset);
}

void GpuUnits::write(Addr offset, std::uint32_t value) {
    switch (offset) {
    case kClear:
        reg(kStatus) &= ~(value & 0x7FFF'FFFF);
        return;
    case kClear2:
        reg(kStatus2) &= ~value;
        return;
    case kStart:
        if (value & 1) {
            running_ = true;
            raise(0, 0);
        }
        return;
    case kKick:
        if (value & 1)
            raise(0, kHostEvent);
        return;
    default:
        if (offset >= kSize || !known_[offset / 4])
            throw UnmappedOffset("gpu", offset);
        reg(offset) = value;
    }
}

bool GpuUnits::interrupt() const { return (reg(kStatus) & reg(kEnable)) || (reg(kStatus2) & reg(kEnable2)); }

Addr GpuUnits::directory(unsigned which) const { return reg(which ? kDirectory1 + 4 * (which - 1) : kDirectory0); }

GpuView& GpuUnits::view() {
    const Addr now = directory(reg(kBanks) & 15);
    if (!view_ || view_->directory() != now) {
        code_ = nullptr;
        const auto known = std::ranges::find_if(views_, [&](const auto& view) { return view->directory() == now; });
        view_ = (known != views_.end() ? *known : views_.emplace_back(std::make_unique<GpuView>(bus_, now))).get();
    }
    return *view_;
}

void GpuUnits::forget_pages() {
    views_.clear();
    view_ = nullptr;
    code_ = nullptr;
}

std::uint32_t GpuUnits::word(std::uint32_t at) { return view().word(at); }
std::uint64_t GpuUnits::instruction(std::uint32_t at) {
    GpuView& memory = view();
    if (!code_ || at / GpuView::kPage != code_page_) {
        code_ = memory.page(at);
        code_page_ = at / GpuView::kPage;
    }
    std::uint64_t both;
    std::memcpy(&both, code_ + at % GpuView::kPage, sizeof both);
    return both;
}
void GpuUnits::set_word(std::uint32_t at, std::uint32_t value) {
    // A page may be a device's: the driver of a kit in development mode maps the performance monitor.
    GpuMemory memory(bus_, view().directory());
    const std::optional<Addr> where = memory.physical(at);
    if (!where || bus_.ram(*where, sizeof value))
        memory.set_word(at, value);
    else if (!bus_.write(*where, sizeof value, value))
        throw GpuUnknown("the microkernel writes " + hex(at) + ", and nothing at " + hex(*where) + " takes it");
}

void GpuUnits::raise(std::uint32_t first, std::uint32_t second) {
    pending_[0] |= first;
    pending_[1] |= second;
    if (!running_)
        throw GpuUnknown("an event, and the GPU's microkernel has not started");
    if (!inside_)
        deliver();
}

void GpuUnits::deliver() {
    struct Inside {
        bool& on;
        explicit Inside(bool& flag) : on(flag) { on = true; }
        ~Inside() { on = false; }
    } const inside(inside_);
    do {
        core_.set_code(code_bases(), reg(kSupervisor));
        core_.event(reg(kEventProgram), reg(kEventRows), std::exchange(pending_, {}));
        events_++;
        instructions_ += core_.run();
        if (!copy_.empty())
            copy();
    } while (pending_[0] | pending_[1]);
}

CodeBases GpuUnits::code_bases() const {
    CodeBases bases;  // each with what kind of task uses it, above the address
    for (Addr n = 0; n < bases.size(); n++)
        bases[n] = (reg(kCodeBase + 4 * n) & 0x03FF'FFFF) << 6;
    return bases;
}

std::uint32_t GpuUnits::read_register(std::uint32_t offset) {
    if (offset == kLoopback)
        return 1;  // a task can be started
    const auto progress = [&](GpuPart part) { return parts_.busy(part) ? static_cast<std::uint32_t>(now_() / 1'000'000) : 0; };
    for (const auto& [at, part] : kSharedProgress)
        if (offset == at)
            return progress(part);
    const Addr bank = offset / kBankSize, in_bank = offset % kBankSize;
    const bool of_core = bank >= kFirstCore && bank < kFirstCore + kCores;
    if (!bank || of_core)
        for (const auto& [first, last, part] : kProgress)
            if (in_bank >= first && in_bank <= last)
                return in_bank < kCounters || in_bank > kLastCounter ? progress(part) : (progress(part) & 0xFFFF) | kAllEnded;
    if (of_core && in_bank == kWhatRuns)
        return kAtRest | (bank == kFirstCore ? kFirstRuns : 0);
    if (of_core && std::ranges::find(kTasksAtRest, in_bank) != std::end(kTasksAtRest))
        return kAtRest;
    try {
        return read(offset);
    } catch (const UnmappedOffset&) {
        throw GpuUnknown("the microkernel reads register " + hex(offset));
    }
}

void GpuUnits::write_register(std::uint32_t offset, std::uint32_t value) {
    static constexpr Addr kCleared[][2] = {{kClear, kStatus}, {kClear2, kStatus2}, {kSharedClear, kSharedStatus}, {kCacheClear, kCacheStatus},
                                           {kSharedCacheClear, kSharedCacheStatus}, {kSharedTilerClear, kSharedTilerStatus}};
    for (const auto& [clear, status] : kCleared)
        if (offset == clear) {
            reg(status) &= ~value;
            return;
        }
    if (offset == kStatus || offset == kStatus2) {  // for the driver to see
        reg(offset) |= value;
        return;
    }
    if (work(offset, value))
        return;
    if (offset >= kSize || !known_[offset / 4])
        throw GpuUnknown("the microkernel sets register " + hex(offset) + " to " + hex(value));
    reg(offset) = value;
}

bool GpuUnits::work(std::uint32_t offset, std::uint32_t value) {
    if (offset == kStateStarts && value == 1)
        fresh_ = true;
    for (const Answer& answer : kAnswers)
        if (offset == answer.asked && value == answer.with) {
            reg(answer.status) |= answer.bit;
            return true;
        }
    for (const Addr at : kNoMatter)
        if (offset == at)
            return true;
    for (unsigned n = 0; n < 2; n++)
        if (offset == kListLoads[n] && value == 1) {
            const std::uint32_t taken = reg(kListTaken[n]);
            reg(kListNow[n]) = reg(kListAt[n]);
            reg(kListNowBefore[n]) = reg(kListBefore[n]) >> 16;
            // How many pages, for this scene and for all: above, or below for a picture
            reg(kListPages[n]) = n ? taken & 0xFFFF : taken << 16;
            reg(kListAllPages[n]) = n ? taken >> 16 : taken & 0xFFFF'0000;
            reg(kStatus2) |= n + 1;
            return true;
        }
    switch (offset) {
    case kGeometryStarts:
        draw_geometry();
        return true;
    case kPictureStarts:
        draw_picture();
        return true;
    case kCopies:
        copy_.push_back(value);
        return true;
    // Both kinds of the shared cache's work are one bit each, whatever it is that is written back or forgotten
    case 0x4D2C:
        reg(kSharedCacheStatus) |= 2;
        return true;
    case 0x4D28:
        reg(kSharedCacheStatus) |= 1;
        return true;
    case 0x435C:  // with the second bit: a count is taken up again
        reg(0x4360) |= value & 3;
        return true;
    case kInvalidate:
        forget_pages();
        return true;
    case kCountdown:
        set_timer(value);
        return true;
    default:
        return false;
    }
}

void GpuUnits::begin(GpuPart part, std::uint64_t clocks, Addr status, std::uint32_t bits, std::uint32_t event) {
    parts_.begin(part, clocks, [this, status, bits, event] {
        on_later([&] {
            reg(status) |= bits;
            raise(event, 0);
        });
    });
}

void GpuUnits::draw_geometry() {
    Renderer::Command command{};
    for (const auto& [word, offset] : kGeometry)
        command[word] = reg(offset);
    command[kFlags] = std::exchange(fresh_, false);
    command[kPrimitiveControl] = reg(kMasters) & kMastersOfPrimitives;
    command[kTilerControl] &= ~kTilerStarts;
    begin(GpuPart::Geometry, renderer_.geometry(directory(reg(kBanks) >> 4 & 15), command, code_bases()), kStatus, kGeometryDone, kGeometryEvent);
}

void GpuUnits::draw_picture() {
    Renderer::Details details{};
    static_assert(std::size(kDetails) == std::tuple_size_v<Renderer::Details>);
    for (unsigned n = 0; n < details.size(); n++)
        details[n] = reg(kDetails[n]);
    // What is where nothing is drawn has the form of any other object
    const Addr from = directory(reg(kBanks) >> 12 & 15);
    const auto background = GpuView(bus_, from).words<3>(reg(kBackground) << 4);
    begin(GpuPart::Pixels, renderer_.scene(from, reg(kPictureOf), background, details, code_bases()), kStatus, kPictureDone, kPictureEvent);
}

void GpuUnits::copy() {
    GpuView memory(bus_, directory(reg(kBanks) >> 16 & 15));
    begin(GpuPart::Transfers, transfer(memory, std::exchange(copy_, {})), kSharedStatus, kCopyDone, kCopyEvent);
}

void GpuUnits::set_timer(std::uint32_t value) {
    if (timer_)
        scheduler_.cancel(std::exchange(timer_, 0));
    reg(kCountdown) = value;
    if (value & kCounts)
        timer_ = scheduler_.schedule((value & (kCounts - 1)) * (1'000'000'000'000 / hz_), [this] { timer(); });
}

void GpuUnits::timer() {
    timer_ = 0;
    set_timer(reg(kCountdown));
    on_later([this] { raise(kTimerEvent, 0); });
}

}  // namespace vitaemu

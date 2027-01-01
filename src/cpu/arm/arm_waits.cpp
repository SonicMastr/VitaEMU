#include "cpu/arm/arm_waits.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace vitaemu {

namespace {

constexpr std::uint32_t kPage = 0x1000;
constexpr unsigned kLooked = 6;     // instructions, with the first
constexpr std::uint64_t kFew = 32;  // times: what ran less often is only in the mean of all
constexpr std::array<char, 8> kMagic{'V', 'E', 'W', 'A', 'I', 'T', 'S', '1'};

std::uint64_t mix(std::uint64_t h, std::uint64_t v) {
    h = (h ^ v) * 0x9E37'79B9'7F4A'7C15;
    return h ^ h >> 29;
}

// Without what depends on where the program and what it calls are
std::uint32_t bare_arm(std::uint32_t code) {
    if ((code & 0x0FB0'0000) == 0x0300'0000)  // movw, movt
        return code & 0xFFF0'F000;
    if ((code & 0x0F00'0000) == 0x0B00'0000 || (code & 0xFE00'0000) == 0xFA00'0000)  // bl, blx
        return code & 0xFF00'0000;
    return code;
}
std::uint32_t bare_thumb(std::uint32_t code) {
    if ((code & 0xFB70'8000) == 0xF240'0000)  // movw, movt
        return code & 0xFBF0'8F00;
    if ((code & 0xF800'C000) == 0xF000'C000 || (code & 0xF800'D000) == 0xF000'9000)  // bl, blx, b.w
        return code & 0xF800'D000;
    return code;
}

std::uint32_t half(const std::uint8_t* at) { return at[0] | std::uint32_t{at[1]} << 8; }

template <typename T>
void put(std::ostream& out, const T& value) {
    out.write(reinterpret_cast<const char*>(&value), sizeof value);
}
template <typename T>
T get(std::istream& in) {
    T value{};
    in.read(reinterpret_cast<char*>(&value), sizeof value);
    return value;
}

}  // namespace

std::uint64_t ArmWaits::key(const ArmInstruction& at) {
    const bool thumb = at.written != ArmCode::Arm;
    std::uint64_t h = mix(at.privileged ? 0x51 : 0x15, thumb);
    h = mix(h, thumb ? bare_thumb(at.code) : bare_arm(at.code));
    if (!at.page)
        return h;
    std::uint32_t next = at.address % kPage + (at.written == ArmCode::Thumb16 ? 2 : 4);
    for (unsigned n = 1; n < kLooked; n++) {
        if (next + (thumb ? 2 : 4) > kPage)
            break;
        std::uint32_t code = half(at.page + next);
        if (thumb && code < 0xE800) {
            next += 2;
        } else {
            if (next + 4 > kPage)
                break;
            const std::uint32_t other = half(at.page + next + 2);
            code = thumb ? bare_thumb(code << 16 | other) : bare_arm(other << 16 | code);
            next += 4;
        }
        h = mix(h, code);
    }
    return h;
}

std::uint64_t* ArmWaits::begin(const ArmInstruction& first) {
    // The same place with the same code is the same block, however often it is translated.
    std::uint64_t h = mix(key(first), first.address);
    h = mix(h, reinterpret_cast<std::uintptr_t>(first.page));
    open_ = &blocks_[h];
    open_->privileged = first.privileged;
    at_ = 0;
    return &open_->runs;
}

void ArmWaits::add(const ArmInstruction& at) {
    if (!open_)
        return;
    const std::uint64_t k = key(at);
    if (at_ < open_->keys.size())
        open_->keys[at_] = k;
    else
        open_->keys.push_back(k);
    at_++;
}

void ArmWaits::waited(std::uint64_t* block, std::uint64_t parts) {
    static_assert(offsetof(Block, runs) == 0);
    if (block)
        reinterpret_cast<Block*>(block)->waited += parts;
}

void ArmWaits::learn() {
    for (auto& [where, b] : blocks_) {
        const std::uint64_t runs = std::exchange(b.runs, 0), parts = std::exchange(b.waited, 0);
        const std::uint64_t count = b.keys.size();
        if (!runs || !count)
            continue;
        all_[b.privileged].ran += runs * count;
        all_[b.privileged].waited += parts;
        for (std::uint64_t n = 0; n < count; n++) {
            Mean& mean = known_[b.keys[n]];
            mean.ran += runs;
            mean.waited += parts * (n + 1) / count - parts * n / count;
        }
    }
}

unsigned ArmWaits::share(const ArmInstruction& at) const {
    const auto it = known_.find(key(at));
    const Mean& mean = it != known_.end() ? it->second : all_[at.privileged];
    if (!mean.ran)
        return 0;
    // In 256ths of a part. What is left over is given to one instruction in so many, as they lie side by side.
    const std::uint64_t fine = mean.waited * 256 / mean.ran;
    std::uint32_t place = at.address >> 1 & 0xFF, turned = 0;
    for (unsigned n = 0; n < 8; n++, place >>= 1)
        turned = turned << 1 | (place & 1);
    return static_cast<unsigned>(std::min<std::uint64_t>((fine + turned) / 256, 2000));
}

void ArmWaits::load(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in)
        throw std::runtime_error(file.string() + " cannot be read");
    if (get<std::array<char, 8>>(in) != kMagic)
        throw std::runtime_error(file.string() + " is no file of waits");
    std::array<Mean, 2> all{};
    for (Mean& m : all)
        m = {get<std::uint64_t>(in), get<std::uint64_t>(in)};
    const auto count = get<std::uint64_t>(in);
    std::unordered_map<std::uint64_t, Mean> known;
    for (std::uint64_t n = 0; n < count && in; n++) {
        const auto k = get<std::uint64_t>(in);
        const auto ran = get<std::uint64_t>(in);
        known[k] = {ran, get<std::uint64_t>(in)};
    }
    if (!in)
        throw std::runtime_error(file.string() + " is cut short");
    known_ = std::move(known);
    std::ranges::copy(all, all_);
}

void ArmWaits::save(const std::filesystem::path& file) const {
    std::vector<std::pair<std::uint64_t, Mean>> kept;
    for (const auto& [k, mean] : known_) {
        if (mean.ran >= kFew)
            kept.emplace_back(k, mean);
    }
    std::ranges::sort(kept, {}, [](const auto& one) { return one.first; });
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    put(out, kMagic);
    for (const Mean& m : all_) {
        put(out, m.ran);
        put(out, m.waited);
    }
    put(out, std::uint64_t{kept.size()});
    for (const auto& [k, mean] : kept) {
        put(out, k);
        put(out, mean.ran);
        put(out, mean.waited);
    }
    if (!out.flush())
        throw std::runtime_error(file.string() + " cannot be written");
}

}  // namespace vitaemu

#include "hw/board/sd_card.h"

#include <string>
#include <utility>


namespace vitaemu {
namespace {

constexpr std::size_t kBlockBits = 8 * kSectorSize;
constexpr std::uint32_t kReadyForData = 0x100, kApplication = 0x20, kOutOfRange = 0x8000'0000, kSpoilt = 0x0080'0000;
constexpr unsigned kWarmUp = 74, kBetween = 8;  // clocks: before the first command, and before a block

void put(std::vector<std::uint8_t>& bits, std::uint64_t value, unsigned count) {
    while (count--)
        bits.push_back(value >> count & 1);
}

std::vector<std::uint8_t> bits_of(ByteSpan bytes) {
    std::vector<std::uint8_t> bits;
    bits.reserve(8 * bytes.size() + 32);
    for (const std::uint8_t b : bytes)
        put(bits, b, 8);
    return bits;
}

// The last byte of a card's identity and description is their checksum and a 1.
void close(std::array<std::uint8_t, 16>& reg) {
    reg[15] = static_cast<std::uint8_t>(SdCard::crc7(bits_of(ByteSpan(reg.data(), 15))) << 1 | 1);
}

}  // namespace

std::uint8_t SdCard::crc7(const std::vector<std::uint8_t>& bits) {
    unsigned r = 0;
    for (const std::uint8_t b : bits)
        r = ((r << 1) ^ (((r >> 6) ^ b) & 1 ? 0x09 : 0)) & 0x7F;
    return static_cast<std::uint8_t>(r);
}

std::uint16_t SdCard::crc16(const std::vector<std::uint8_t>& bits) {
    unsigned r = 0;
    for (const std::uint8_t b : bits)
        r = ((r << 1) ^ (((r >> 15) ^ b) & 1 ? 0x1021 : 0)) & 0xFFFF;
    return static_cast<std::uint16_t>(r);
}

SdCard::SdCard(std::shared_ptr<BlockDevice> storage, Diagnostics& diag) : storage_(std::move(storage)), diag_(diag) {
    const std::uint64_t sectors = storage_->sector_count();
    if (!sectors || sectors % 1024 || sectors / 1024 > 0x40'0000)
        throw FormatError("an SD card has a size of whole 512 KB, 2 TB at most: this one has " + std::to_string(sectors) + " sectors");
    const std::uint32_t size = static_cast<std::uint32_t>(sectors / 1024 - 1);
    cid_ = {0x00, 'V', 'E', 'V', 'S', 'D', '0', '0', 0x10, 0, 0, 0, 1, 0x01, 0x8C, 0};  // nobody's: manufacturer 0
    csd_ = {0x40, 0x0E, 0x00, 0x32, 0x5B, 0x59, 0x00, static_cast<std::uint8_t>(size >> 16), static_cast<std::uint8_t>(size >> 8),
            static_cast<std::uint8_t>(size), 0x7F, 0x80, 0x0A, 0x40, 0x00, 0};
    close(cid_);
    close(csd_);
}

void SdCard::not_modelled(const char* what) { diag_.stop("sd card", std::string(what) + " is not modelled"); }

void SdCard::set_power(bool on) {
    power_ = on;
    clocks_ = 0;
    out_ = {};
    state_ = State::Idle;
    rca_ = 0;
    errors_ = shown_ = lasting_ = 0;
    application_ = second_version_ = more_ = busy_ = armed_ = false;
    ready_at_ = 0;
    in_count_ = 0;
    answer_.clear();
    send_.clear();
    block_.clear();
}

void SdCard::clock(std::uint8_t levels, Picoseconds now) {
    if (!power_)
        return;
    clocks_++;
    heard_.clocks++;
    const bool listens = armed_;  // not to the "busy" that it ends with this clock
    work_on(now);
    const bool cmd = levels >> kCmd & 1;
    if (answer_.empty()) {
        if (in_count_ || !cmd) {
            in_ = in_ << 1 | (cmd ? 1 : 0);
            if (++in_count_ == 48) {
                in_count_ = 0;
                frame(in_ & 0xFFFF'FFFF'FFFF, levels >> kDat3 & 1, now);
            }
        }
    }
    if (listens && armed_)
        receive(levels >> kDat0 & 1, now);
    out_ = {};
    drive_command();
    drive_data(now);
}

void SdCard::work_on(Picoseconds now) {
    if (busy_ && now >= busy_until_) {
        busy_ = false;
        if (state_ == State::Programming)
            state_ = State::Transfer;
        else if (state_ == State::Receiving)
            armed_ = true;
    }
}

// The commands.

void SdCard::frame(std::uint64_t bits, unsigned dat3, Picoseconds now) {
    if (clocks_ < kWarmUp || !(bits >> 46 & 1))
        return;  // too early, or another card's answer
    Bits sent;
    put(sent, bits >> 8, 40);
    if (!(bits & 1) || crc7(sent) != (bits >> 1 & 0x7F)) {
        heard_.spoilt++;
        errors_ |= kSpoilt;
        return;
    }
    heard_.commands++;
    shown_ = std::exchange(errors_, 0);
    command(bits >> 40 & 0x3F, static_cast<std::uint32_t>(bits >> 8), dat3, now);
}

void SdCard::answer(unsigned index, std::uint32_t word, bool checked) {
    answer_.clear();
    put(answer_, checked ? index : 0x3F, 8);
    put(answer_, word, 32);
    put(answer_, checked ? crc7(answer_) : 0x7F, 7);
    answer_.push_back(1);
    answer_at_ = 0;
    answer_wait_ = answers_after;
    heard_.answers++;
}

void SdCard::answer_status(unsigned index) {
    answer(index, std::exchange(lasting_, 0) | shown_ | static_cast<unsigned>(state_) << 9 | (busy_ ? 0 : kReadyForData) | (application_ ? kApplication : 0));
}

void SdCard::answer_wide(const std::array<std::uint8_t, 16>& reg) {
    answer_.assign({0, 0, 1, 1, 1, 1, 1, 1});
    for (const std::uint8_t b : reg)
        put(answer_, b, 8);
    answer_at_ = 0;
    answer_wait_ = answers_after;
    heard_.answers++;
}

void SdCard::data(const Bytes& bytes) {
    Bits bits = bits_of(bytes);
    const std::uint16_t sum = crc16(bits);
    send_.assign(1, 0);
    send_.insert(send_.end(), bits.begin(), bits.end());
    put(send_, sum, 16);
    send_.push_back(1);
    send_at_ = 0;
}

void SdCard::command(unsigned index, std::uint32_t argument, unsigned dat3, Picoseconds now) {
    const bool application = std::exchange(application_, false), mine = argument >> 16 == rca_;
    const auto in = [&](State s) { return state_ == s; };
    if (index == 0) {
        if (!dat3)
            return not_modelled("SPI mode, which command 0 with DAT3 low asks for,");
        const std::uint64_t clocks = clocks_;
        set_power(true);
        clocks_ = clocks;
        return;
    }
    if (application) {
        switch (index) {
        case 41:
            if (!in(State::Idle))
                return illegal();
            if (!ready_at_)
                ready_at_ = now + kStart;
            // Without command 8, or if the host does not know large cards, it is never ready.
            if (now >= ready_at_ && second_version_ && argument >> 30 & 1 && argument & 0xFF8000) {
                state_ = State::Ready;
                return answer(index, 0xC0FF'8000, false);
            }
            return answer(index, 0x00FF'8000, false);
        case 6:
            if (argument & 3)
                return not_modelled("a bus of four lines");
            [[fallthrough]];
        case 23:
        case 42:
            if (!in(State::Transfer))
                return illegal();
            application_ = true;
            answer_status(index);
            application_ = false;
            return;
        case 13:
        case 51:
        case 22:
            return not_modelled("reading a card's status, configuration or count of written sectors");
        default: break;  // the ordinary command of that number
        }
    }
    switch (index) {
    case 8:
        if (!in(State::Idle))
            return illegal();
        if ((argument >> 8 & 0xF) != 1)
            return;
        second_version_ = true;
        return answer(index, argument & 0xFFF);
    case 55:
        if (in(State::Ready) || in(State::Identification))
            return illegal();
        if (!mine)
            return;
        application_ = true;
        return answer_status(index);
    case 2:
        if (!in(State::Ready))
            return illegal();
        state_ = State::Identification;
        return answer_wide(cid_);
    case 3: {
        if (!in(State::Identification) && !in(State::Standby))
            return illegal();
        rca_ = rca_ ? static_cast<std::uint16_t>(rca_ * 5 + 1) : kAddress;
        if (!rca_)
            rca_ = kAddress;
        const std::uint32_t at = static_cast<unsigned>(state_) << 9;
        state_ = State::Standby;
        return answer(index, std::uint32_t{rca_} << 16 | (shown_ >> 8 & 0xC000) | at | kReadyForData);
    }
    case 7:
        if (in(State::Standby) && mine) {
            answer_status(index);
            state_ = State::Transfer;
        } else if (in(State::Transfer) && !mine) {
            state_ = State::Standby;
        } else if (!in(State::Standby)) {
            illegal();
        }
        return;
    case 9:
    case 10:
        if (!in(State::Standby))
            return illegal();
        if (mine)
            answer_wide(index == 9 ? csd_ : cid_);
        return;
    case 12:
        if (!in(State::Sending) && !in(State::Receiving))
            return illegal();
        answer_status(index);
        state_ = busy_ ? State::Programming : State::Transfer;
        armed_ = more_ = false;
        if (!busy_)
            send_.clear();
        return;
    case 13:
        if (static_cast<unsigned>(state_) < static_cast<unsigned>(State::Standby))
            return illegal();
        if (mine)
            answer_status(index);
        return;
    case 16:
        if (!in(State::Transfer))
            return illegal();
        return answer_status(index);  // of no effect on a card of this size
    case 17:
    case 18:
    case 24:
    case 25:
        if (!in(State::Transfer))
            return illegal();
        if (argument >= storage_->sector_count()) {
            shown_ |= kOutOfRange;
            return answer_status(index);
        }
        answer_status(index);
        sector_ = argument;
        more_ = index & 1 ? index == 25 : index == 18;
        if (index < 20) {
            state_ = State::Sending;
            send_.clear();
            send_from_ = now + kAccess;
            send_wait_ = kBetween;
        } else {
            state_ = State::Receiving;
            block_.clear();
        }
        return;
    default: return illegal();
    }
}

// The lines.

void SdCard::drive_command() {
    if (answer_.empty())
        return;
    if (answer_wait_) {
        answer_wait_--;
        return;
    }
    if (answer_at_ == answer_.size()) {
        answer_.clear();
        armed_ = state_ == State::Receiving && !busy_;
        return;
    }
    out_.driven |= 1 << kCmd;
    out_.high |= answer_[answer_at_++] << kCmd;
}

void SdCard::drive_data(Picoseconds now) {
    if (send_.empty()) {
        if (state_ != State::Sending || !answer_.empty() || now < send_from_)
            return;
        if (send_wait_) {
            send_wait_--;
            return;
        }
        Bytes sector(kSectorSize);
        storage_->read(sector_, 1, sector);
        data(sector);
        heard_.sectors_read++;
    }
    if (send_wait_) {
        send_wait_--;
        return;
    }
    if (send_at_ < send_.size()) {
        out_.driven |= 1 << kDat0;
        out_.high |= send_[send_at_++] << kDat0;
        return;
    }
    if (busy_) {
        out_.driven |= 1 << kDat0;
        return;
    }
    send_.clear();
    if (state_ != State::Sending)
        return;
    if (more_ && ++sector_ < storage_->sector_count()) {
        send_from_ = now + kGap;
        send_wait_ = kBetween;
    } else if (!more_) {
        state_ = State::Transfer;
    } else {
        lasting_ |= kOutOfRange;
        send_from_ = UINT64_MAX;
    }
}

void SdCard::receive(bool level, Picoseconds now) {
    if (block_.empty() && level)
        return;
    block_.push_back(level);
    if (block_.size() < 1 + kBlockBits + 16 + 1)
        return;
    const Bits sector(block_.begin() + 1, block_.begin() + 1 + kBlockBits);
    unsigned sum = 0;
    for (std::size_t i = 0; i < 16; i++)
        sum = sum << 1 | block_[1 + kBlockBits + i];
    const bool good = block_.back() && sum == crc16(sector) && sector_ < storage_->sector_count();
    block_.clear();
    armed_ = false;
    send_ = good ? Bits{0, 0, 1, 0, 1} : Bits{0, 1, 0, 1, 1};
    send_at_ = 0;
    send_wait_ = 2;
    if (good) {
        Bytes bytes(kSectorSize);
        for (std::size_t i = 0; i < kBlockBits; i++)
            bytes[i / 8] = static_cast<std::uint8_t>(bytes[i / 8] << 1 | sector[i]);
        storage_->write(sector_++, 1, bytes);
        heard_.sectors_written++;
    }
    busy_ = true;
    busy_until_ = now + (good ? kProgram : 0);
    if (!more_)
        state_ = State::Programming;
}

}  // namespace vitaemu

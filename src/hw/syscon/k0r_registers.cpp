#include "hw/syscon/k0r_registers.h"

#include <stdexcept>

namespace vitaemu {

struct K0rRegisters::Area : Device {
    K0rRegisters& registers;
    std::uint32_t base;
    Area(K0rRegisters& r, std::uint32_t b) : registers(r), base(b) {}
    const char* name() const override { return "syscon registers"; }
    std::uint32_t read(Addr offset, unsigned size) override {
        std::uint32_t value = 0;
        if (!registers.read(base + offset, size, value))
            throw UnmappedOffset(name(), offset);
        return value;
    }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        if (!registers.write(base + offset, size, value))
            throw UnmappedOffset(name(), offset);
    }
};

K0rRegisters::K0rRegisters(Diagnostics& diagnostics) : diag_(diagnostics), slots_(0x1100) {}
K0rRegisters::~K0rRegisters() = default;

std::size_t K0rRegisters::slot(std::uint32_t address) {
    if (address >= 0xF0000 && address < 0xF1000)
        return address - 0xF0000;
    if (address >= 0xFFF00 && address < 0x100000)
        return 0x1000 + (address - 0xFFF00);
    throw std::logic_error("no register of the syscon can be there");
}

K0rRegisters::Entry* K0rRegisters::find(std::uint32_t address) const { return slots_[slot(address)].get(); }

K0rRegisters::Entry& K0rRegisters::at(std::uint32_t address) const {
    Entry* entry = find(address);
    if (!entry)
        throw std::logic_error("no such register of the syscon");
    return *entry;
}

void K0rRegisters::add(std::uint32_t address, K0rRegister reg) {
    if (reg.size != 1 && (reg.size != 2 || address & 1))
        throw std::logic_error("a register of the syscon is a byte or an even word");
    const std::size_t first = slot(address);
    for (unsigned i = 0; i < reg.size; ++i)
        if (slots_[first + i])
            throw std::logic_error("two registers of the syscon at one address");
    auto entry = std::make_shared<Entry>();
    entry->address = address;
    entry->stored = reg.reset;
    entry->reg = std::move(reg);
    for (unsigned i = 0; i < entry->reg.size; ++i)
        slots_[first + i] = entry;
}

std::uint16_t K0rRegisters::value(std::uint32_t address) const { return at(address).stored; }
const std::uint16_t& K0rRegisters::stored(std::uint32_t address) const { return at(address).stored; }
void K0rRegisters::set(std::uint32_t address, std::uint16_t value) { at(address).stored = value; }

void K0rRegisters::state(State& s) {
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        Entry* const entry = slots_[i].get();
        if (!entry || (i && slots_[i - 1].get() == entry))
            continue;
        std::uint32_t address = entry->address;
        s.value(address);
        if (address != entry->address)
            throw FormatError("a kept state of a syscon with other registers");
        s.value(entry->stored);
    }
}

void K0rRegisters::map(Bus& bus) {
    bus.map_device(0xF0000, 0x1000, std::make_shared<Area>(*this, 0xF0000));
    bus.map_device(0xFFF00, 0x100, std::make_shared<Area>(*this, 0xFFF00));
}

void K0rRegisters::unsupported(std::uint32_t address, const std::string& why) {
    diag_.stop("unsupported register use", std::string(at(address).reg.name) + ": " + why);
}

bool K0rRegisters::read(std::uint32_t address, unsigned size, std::uint32_t& value) {
    Entry* entry = find(address);
    if (entry && size == 1 && address == entry->address && entry->reg.read_low) {
        value = entry->reg.read_low();
        return true;
    }
    if (!entry || !entry->reg.readable || size > entry->reg.size || (size == 2 && address != entry->address) ||
        (entry->reg.whole && size != entry->reg.size))
        return false;
    const std::uint16_t word = entry->reg.read ? entry->reg.read() : entry->stored;
    value = size == entry->reg.size ? word : word >> 8 * (address - entry->address) & 0xFF;
    return true;
}

bool K0rRegisters::write(std::uint32_t address, unsigned size, std::uint32_t value) {
    Entry* entry = find(address);
    if (entry && size == 1 && address == entry->address && entry->reg.write_low) {
        entry->reg.write_low(static_cast<std::uint8_t>(value));
        return true;
    }
    if (!entry || size > entry->reg.size || (size == 2 && address != entry->address) || (entry->reg.whole && size != entry->reg.size))
        return false;
    const std::uint16_t old = entry->stored;
    if (size == entry->reg.size) {
        entry->stored = static_cast<std::uint16_t>(value);
    } else {
        const unsigned shift = 8 * (address - entry->address);
        entry->stored = static_cast<std::uint16_t>((old & ~(0xFF << shift)) | (value & 0xFF) << shift);
    }
    if (entry->reg.write)
        entry->reg.write(entry->stored, old);
    return true;
}

}  // namespace vitaemu

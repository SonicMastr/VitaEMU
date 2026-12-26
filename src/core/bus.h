// One address space: RAM regions and devices.
#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <vector>

#include "common/bytes.h"
#include "core/device.h"

namespace vitaemu {

enum class Access { Read, Write, Execute };

// An access nothing answers: an unmapped address, one that straddles two mappings, or
// a device offset the device does not model.
struct BusFault {
    Addr addr = 0;
    unsigned size = 0;
    Access access = Access::Read;
};

// Zero-filled storage that can be mapped at several addresses and into several spaces.
// The host gives a page when it is first touched. The constructor throws
// std::runtime_error if the host cannot promise that much, std::logic_error for a size
// of 0.
class Ram {
public:
    enum class Kind { Plain, Gated };  // Gated: its pages can be closed (core/ram_gate.h)
    explicit Ram(std::size_t size, Kind kind = Kind::Plain);
    ~Ram();
    Ram(const Ram&) = delete;
    Ram& operator=(const Ram&) = delete;
    std::span<std::uint8_t> bytes() { return {data_, size_}; }
    ByteSpan bytes() const { return {data_, size_}; }

private:
    std::uint8_t* data_;
    std::size_t size_;
    bool gated_ = false;
};

// Sees every device access that succeeded. pc is whatever set_pc last gave the bus.
class BusObserver {
public:
    virtual ~BusObserver() = default;
    virtual void on_access(std::uint32_t pc, Addr addr, unsigned size, bool write, std::uint32_t value) = 0;
};

class Bus {
public:
    // Both throw std::logic_error for an empty range, one that wraps past 4 GiB, one
    // that overlaps an existing mapping, or a RAM window outside the RAM.
    void map_ram(Addr base, std::shared_ptr<Ram> ram, std::size_t ram_offset, std::size_t size, const char* name);
    void map_device(Addr base, Addr size, std::shared_ptr<Device> device);

    // size is 1, 2 or 4. On failure these return false, fill *fault (if given) and
    // leave value alone: there is no default value for an unanswered read.
    bool read(Addr addr, unsigned size, std::uint32_t& value, BusFault* fault = nullptr);
    bool write(Addr addr, unsigned size, std::uint32_t value, BusFault* fault = nullptr);

    // RAM only, within one mapping: for loaders and for devices that do DMA.
    bool read_block(Addr addr, std::span<std::uint8_t> out) const;
    bool write_block(Addr addr, ByteSpan data);
    // Whether [addr, addr + size) lies within one mapping (RAM or a single device): for a DMA
    // engine that must know a destination is wholly writable before it writes any of it.
    bool maps(Addr addr, std::uint64_t size) const;
    // The bytes themselves, for what reads or writes too much to copy it; nullptr if the
    // range is not RAM within one mapping.
    std::uint8_t* ram(Addr addr, std::size_t size);
    // The same to look at, for as long as the caller keeps it, even once this bus is gone.
    std::shared_ptr<const std::uint8_t> kept_ram(Addr addr, std::size_t size) const;

    // The whole RAM mapping that an address is in, for a processor that fetches from it:
    // asking for every instruction takes longer than running it. Empty if it is not RAM.
    // Good until the next map_ram or map_device, which changes mappings().
    struct Window {
        Addr base = 0;
        std::uint64_t size = 0;
        std::uint8_t* bytes = nullptr;
        bool has(Addr addr, unsigned length) const { return addr >= base && std::uint64_t{addr} - base + length <= size; }
    };
    Window window(Addr addr) const;
    std::size_t mappings() const { return regions_.size(); }

    const char* region_name(Addr addr) const;  // "unmapped" if none

    void set_observer(BusObserver* observer) { observer_ = observer; }
    void set_pc(std::uint32_t pc) { pc_ = pc; }  // the CPU says where it is, for the observer

private:
    struct Region {
        Addr base = 0;
        std::uint64_t size = 0;
        std::shared_ptr<Ram> ram;
        std::size_t ram_offset = 0;
        std::shared_ptr<Device> device;
        const char* name = "";
    };
    const Region* find(Addr addr, std::uint64_t size) const;
    void insert(Region region);

    std::vector<Region> regions_;  // sorted by base
    // The one found last: most accesses go where the one before went. Used as an atomic, because the
    // threads that draw for the GPU ask too; any index does, as what it names is checked.
    mutable std::size_t last_ = 0;
    BusObserver* observer_ = nullptr;
    std::uint32_t pc_ = 0;
};

}  // namespace vitaemu

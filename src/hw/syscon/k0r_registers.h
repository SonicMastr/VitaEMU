// The registers of the syscon's chip, one table for all its devices. A device adds its
// own; an address nobody added does not exist, and an access to it stops the run.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "core/state.h"

namespace vitaemu {

struct K0rRegister {
    const char* name = "";  // kept as it is given: a literal
    unsigned size = 1;      // 2: a word, of which either byte can be accessed alone
    std::uint16_t reset = 0;
    std::function<std::uint16_t()> read;  // what a read gives; by default what is stored
    // Called once for each write, after the value is stored.
    std::function<void(std::uint16_t value, std::uint16_t old)> write;
    bool readable = true;  // false: nobody has seen it read, and a read stops the run
    bool whole = false;    // only whole words: an access to one of its bytes stops the run
    // For a `whole` word whose low byte is something else when it is accessed alone.
    std::function<std::uint8_t()> read_low;
    std::function<void(std::uint8_t value)> write_low;
};

class K0rRegisters {
public:
    explicit K0rRegisters(Diagnostics& diagnostics);
    ~K0rRegisters();

    // Throws std::logic_error for an address that is taken or outside 0xF0000-0xF0FFF
    // and 0xFFF00-0xFFFFF, and for a word at an odd one.
    void add(std::uint32_t address, K0rRegister reg);
    std::uint16_t value(std::uint32_t address) const;  // what is stored; std::logic_error if there is none
    // The same, to be kept and looked at again: as good as this object.
    const std::uint16_t& stored(std::uint32_t address) const;
    void set(std::uint32_t address, std::uint16_t value);  // stores it and calls nobody
    void state(State& s);  // what is stored in all of them
    void map(Bus& bus);  // both areas; this object must outlive the bus

    // Stops the run: "unsupported register use", "<name>: <why>". `why` never holds a value.
    void unsupported(std::uint32_t address, const std::string& why);

private:
    struct Area;
    struct Entry {
        K0rRegister reg;
        std::uint32_t address = 0;
        std::uint16_t stored = 0;
    };
    static std::size_t slot(std::uint32_t address);  // std::logic_error outside both areas
    Entry* find(std::uint32_t address) const;
    Entry& at(std::uint32_t address) const;
    bool read(std::uint32_t address, unsigned size, std::uint32_t& value);
    bool write(std::uint32_t address, unsigned size, std::uint32_t value);

    Diagnostics& diag_;
    std::vector<std::shared_ptr<Entry>> slots_;  // by byte
};

}  // namespace vitaemu

// The two chips on the syscon's I2C bus: the power controller at 0xD0, and at 0xA4 the
// charger with the battery's gauge. A register or order they do not have stops the run.
// docs/hardware/board-power.md.
#pragma once

#include <array>
#include <cstdint>
#include <functional>

#include "core/state.h"
#include "hw/board/battery.h"
#include "hw/soc/i2c.h"  // I2cDevice

namespace vitaemu {

// Registers of 16 bits, the high byte first. One write may set several: number, two bytes,
// number, two bytes.
class PowerController : public I2cDevice {
public:
    void start(bool read) override;
    void write(std::uint8_t byte) override;
    std::uint8_t read() override;
    void stop() override;

    std::uint16_t value(std::uint8_t number) const;  // what a register holds
    std::function<void()> on_change;                 // a register was written
    void state(State& s);

private:
    std::array<std::uint16_t, 256> registers_{};
    std::uint8_t number_ = 0;
    unsigned count_ = 0;  // bytes of this write, or read
    bool reading_ = false;
};

// The charger's registers are two bytes each, in the bus's order. The gauge is a TI
// bq27520 as far as the syscon asks: values of 16 bits, the low byte first.
class BatteryChip : public I2cDevice {
public:
    void start(bool read) override;
    void write(std::uint8_t byte) override;
    std::uint8_t read() override;
    void stop() override;

    // `counted`: its current says whether it is charging; else it is as soon as it may.
    void set_battery(const Battery& battery, bool counted = false) { battery_ = battery, counted_ = counted; }
    const Battery& battery() const { return battery_; }
    ChargeLimits limits() const;  // as the syscon has set them
    bool charging() const;
    bool light() const;           // the charging light
    std::function<void()> on_change;  // a register was written
    void state(State& s);

private:
    std::uint16_t word(std::uint8_t number) const;
    void take_write();

    Battery battery_;
    bool counted_ = false;
    std::array<std::array<std::uint8_t, 2>, 6> charger_{};  // registers 0xA3 to 0xA8
    std::array<bool, 6> set_{};                              // written at least once
    std::uint16_t order_ = 0;                                // the gauge's last control order
    std::array<std::uint8_t, 3> bytes_{};                    // of the write under way
    std::uint8_t number_ = 0;
    unsigned written_ = 0, read_ = 0;
};

}  // namespace vitaemu

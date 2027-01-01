// The Bluetooth half of the console's radio chip: commands, events and data as the standard's host interface (HCI) has
// them, after the four bytes that the chip's bus wants before each. At most one keyboard is in reach.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>

#include "common/bytes.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "hw/board/bluetooth_keyboard.h"

namespace vitaemu {

class BluetoothHalf {
public:
    using Mac = std::array<std::uint8_t, 6>;
    BluetoothHalf(Diagnostics& diag, Scheduler& scheduler, const Mac& mac);
    ~BluetoothHalf() = default;
    BluetoothHalf(const BluetoothHalf&) = delete;
    BluetoothHalf(BluetoothHalf&&) = delete;
    BluetoothHalf& operator=(const BluetoothHalf&) = delete;
    BluetoothHalf& operator=(BluetoothHalf&&) = delete;

    std::function<void(Bytes)> on_say;   // to the kernel, with those four bytes
    std::function<void()> on_alarm_set;  // an event was scheduled

    void reset();
    void take(ByteSpan data);  // from the kernel
    void add_keyboard();
    void set_keys(const Controls::Keys& keys);

private:
    void command(ByteSpan data);
    void data(ByteSpan data);
    void event(std::uint8_t kind, std::initializer_list<unsigned> head, const Bytes& rest = {}, bool makers = false);
    void begun(ByteSpan command, std::uint8_t result = 0);  // the answer to one that takes a while
    void link(bool up, bool calls = false);
    bool of_keyboard(ByteSpan command) const;  // whether it is the one that the command names

    Diagnostics& diag_;
    Scheduler& scheduler_;
    Mac mac_;
    unsigned inquiry_ = 0;  // the last search; its end comes only if there is no other since
    std::uint8_t scans_ = 0;
    std::unique_ptr<BluetoothKeyboard> keyboard_;
    bool linked_ = false, calling_ = false;
    Bytes packet_;  // of the console's, that came in parts
};

}  // namespace vitaemu

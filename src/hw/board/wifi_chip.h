// The console's chip for Wi-Fi and Bluetooth, made up: its own program is not run. What the kernel sends it is taken
// and thrown away, and this answers in its place. RadioChip (hw/radio/radio_chip.h) is the one that runs it.
// A stand-in (docs/STANDINS.md), only there when asked for. The registers and messages are those that Linux's driver
// for the family (mwifiex, SD8787) names; what the console's own driver looks at beyond that is said where it matters.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>

#include "common/bytes.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "hw/board/bluetooth_half.h"
#include "hw/board/radio_card.h"
#include "hw/usb/net_link.h"

namespace vitaemu {

class WifiChip final : public RadioCard {
public:
    using Mac = std::array<std::uint8_t, 6>;
    // `network` is behind the one access point in reach; none: there is no access point. It is open without a password.
    WifiChip(Diagnostics& diag, Scheduler& scheduler, const Mac& mac, NetLink* network, NetLink::Turn turn,
             const std::string& password = {});
    ~WifiChip() override { leave(); }
    WifiChip(const WifiChip&) = delete;
    WifiChip(WifiChip&&) = delete;
    WifiChip& operator=(const WifiChip&) = delete;
    WifiChip& operator=(WifiChip&&) = delete;

    std::function<void()> on_alarm_set;  // an event was scheduled

    BluetoothHalf bluetooth;

private:
    void functions_reset() override;
    std::uint8_t read_register(unsigned function, std::uint32_t at) override;
    void write_register(unsigned function, std::uint32_t at, std::uint8_t value) override;
    Bytes read_port(unsigned function, std::uint32_t at, std::size_t size) override;
    void write_port(unsigned function, std::uint32_t at, ByteSpan data) override;
    bool asks(unsigned function) const override;

    void packet(ByteSpan data);
    void load(ByteSpan data);
    void order(ByteSpan data);  // a command of the kernel's to the Wi-Fi half
    // What follows the header; none: this chip cannot do it, and says so. One that it does not know stops the run.
    std::optional<Bytes> answer_to(unsigned id, ByteSpan body);
    void from_network(ByteSpan frame);
    void leave();                              // the access point
    void send(unsigned function, Bytes data);  // to the kernel, in a while
    void show(unsigned function);              // the next of those waits in the port

    Scheduler& scheduler_;
    std::array<std::array<std::uint8_t, 0x100>, kFunctions> regs_{};
    // The program's upload: a header of 16 bytes, then as many as that says
    std::uint32_t kind_ = 0, left_ = 0;
    std::size_t taken_ = 0;
    bool runs_ = false;
    std::array<std::deque<Bytes>, kFunctions> out_;
    std::array<bool, kFunctions> shown_{};
    unsigned data_port_ = 1;  // of 1 to 15 in turn, the next frame's
    Mac mac_;
    NetLink* network_;
    NetLink::Turn turn_;
    // What the access point's password makes, none if it is open, and what the kernel gave the chip
    Bytes master_, given_;
    bool joined_ = false;
};

}  // namespace vitaemu

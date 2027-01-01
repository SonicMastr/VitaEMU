// The console's chip for Wi-Fi and Bluetooth, Marvell's 88W878S, as an SDIO card on the third SD controller. Its own
// program is not run: what the kernel sends it is taken and thrown away, and this answers in its place.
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
#include "hw/emmc/sdif_card.h"
#include "hw/usb/net_link.h"

namespace vitaemu {

class WifiChip final : public SdifCard {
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

    // From the syscon. Without it nothing answers, as before the first time.
    void set_power(bool on);

    std::function<void(bool)> on_interrupt;  // the card's own, to the controller
    std::function<void()> on_alarm_set;      // an event was scheduled

    bool command(unsigned index, std::uint32_t argument, Reply& reply) override;
    void take(ByteSpan data) override;

    BluetoothHalf bluetooth;

private:
    static constexpr unsigned kFunctions = 4;  // the card's own registers, Wi-Fi, Bluetooth, and its second radio
    static constexpr std::uint32_t kPort = 0x1'0000;

    void reset();
    std::uint8_t read(unsigned function, std::uint32_t at);
    void write(unsigned function, std::uint32_t at, std::uint8_t value);
    Bytes read_many(std::uint32_t argument, std::size_t size);
    std::size_t size_of(std::uint32_t argument) const;
    void to_port(unsigned function, std::uint32_t at, ByteSpan data);
    void packet(ByteSpan data);
    void load(ByteSpan data);
    void order(ByteSpan data);  // a command of the kernel's to the Wi-Fi half
    // What follows the header; none: this chip cannot do it, and says so. One that it does not know stops the run.
    std::optional<Bytes> answer_to(unsigned id, ByteSpan body);
    void from_network(ByteSpan frame);
    void leave();                              // the access point
    void send(unsigned function, Bytes data);  // to the kernel, in a while
    void show(unsigned function);              // the next of those waits in the port
    void line();
    // `text` makes what is traced, and is called only if somebody reads it.
    template <class Text>
    void note(const Text& text) const {
        if (diag_.wants(Channel::Emmc))
            diag_.event(Channel::Emmc, std::string("wifi: ") + text());
    }

    Diagnostics& diag_;
    Scheduler& scheduler_;
    std::uint32_t writes_ = 0;  // the command whose data are to come
    std::array<std::uint8_t, 0x200> common_{};
    std::array<std::array<std::uint8_t, 0x100>, kFunctions> regs_{};
    bool powered_ = false, awake_ = false, selected_ = false;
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
    bool level_ = false;
};

}  // namespace vitaemu

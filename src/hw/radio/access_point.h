// The access point of the one network in reach (hw/board/wifi_network.h), frame by frame: it calls into the air what
// there is, answers who asks, lets the console in and passes on what comes from it and for it. While the console says
// that it sleeps, its frames wait here. What it leaves out: docs/STANDINS.md, 441.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>

#include "common/bytes.h"
#include "hw/radio/air_frame.h"
#include "hw/radio/ccmp.h"
#include "hw/radio/radio_wires.h"
#include "hw/radio/wpa2.h"
#include "hw/usb/net_link.h"

namespace vitaemu {

class AccessPoint final {
public:
    // `network` is behind it. With a password it has WPA2. `hears`: whether the console's chip says that a frame has
    // arrived.
    AccessPoint(RadioWires& wires, NetLink& network, const std::string& password,
                std::function<bool(const AirFrame& frame)> hears);
    ~AccessPoint() { let_go(); }
    AccessPoint(const AccessPoint&) = delete;
    AccessPoint(AccessPoint&&) = delete;
    AccessPoint& operator=(const AccessPoint&) = delete;
    AccessPoint& operator=(AccessPoint&&) = delete;

    // One of the console's has come to its end. Whether it is for this access point, and has arrived.
    bool take(const AirFrame& frame);

private:
    enum class Station : std::uint8_t { Unknown, Known, Asked, Member };  // asked: for the password

    // What comes with a password
    struct Keys {
        Wpa2Exchange exchange;
        CcmpKey group;
        std::optional<CcmpKey> own;  // the console's
        unsigned asked = 0;
        std::uint64_t question = 0;  // until it is asked again, or 0
    };

    void answer(const AirFrame& frame);
    void authenticate(const AirFrame& frame);
    void associate(const AirFrame& frame);
    void ask(Keys& keys);
    void answered(Keys& keys, ByteSpan message);
    void let_in();
    void let_go();
    void from_console(AirFrame frame);
    void from_network(ByteSpan data);
    void wakes();  // the console does, and gets what waits

    void beacon();
    Bytes description(bool in_beacon) const;  // of the network
    std::uint16_t abilities() const;
    Bytes made_up(std::string_view name, std::size_t size) const;  // what only this access point can know
    AirFrame frame(AirKind kind, const AirAddress& to, const Bytes& body);
    void send(AirFrame frame);
    void begin();
    void sent();

    RadioWires& wires_;
    NetLink& network_;
    std::function<bool(const AirFrame& frame)> hears_;
    Bytes master_;  // the password's key; empty: there is none
    Picoseconds began_;
    Station station_ = Station::Unknown;
    AirAddress console_{};
    bool sleeps_ = false;
    std::optional<Keys> keys_;
    std::uint16_t number_ = 0;     // the next frame's
    std::deque<AirFrame> out_;     // the first one is on its way
    unsigned tries_ = 0;           // for that one
    unsigned lost_ = 0;            // one after another
    std::deque<AirFrame> waits_;   // for the console to wake up
    std::deque<AirFrame> groups_;  // for the next beacon, which sleepers listen to
};

}  // namespace vitaemu

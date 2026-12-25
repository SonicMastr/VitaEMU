// Venezia's macroblock unit: it takes an H.264 slice apart for the firmware's decoder, a run
// of macroblocks at a time (docs/hardware/venezia-video.md).
#pragma once

#include <array>
#include <functional>
#include <vector>

#include "core/bus.h"
#include "core/device.h"
#include "hw/venezia/avc_slice.h"
#include "hw/venezia/m4v_unit.h"
#include "hw/venezia/avc_writer.h"

namespace vitaemu {

class VideoUnit : public Device {
public:
    // `bus` is the cores', where it reads streams and writes tables.
    VideoUnit(Bus& bus, std::function<void(bool level)> interrupt) : bus_(bus), interrupt_(std::move(interrupt)) {}
    const char* name() const override { return "venezia's macroblock unit"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    static constexpr unsigned kRegisters = 0x100;

    void forget();
    void load(Addr descriptor);
    void run(std::uint32_t count);
    void run_m4v(std::uint32_t count);
    AvcSlice::Tables tables(unsigned row);
    void done();
    // The same registers as the encoder has them (video_unit_encode.cpp).
    bool encodes() const;
    bool encode_command(std::uint32_t value);
    void encode_load(Addr descriptor);
    void encode_run(std::uint32_t count);

    Bus& bus_;
    std::function<void(bool)> interrupt_;
    std::array<std::uint32_t, kRegisters> reg_ = {};
    std::vector<std::uint8_t> stream_;
    AvcSlice slice_;
    M4vUnit m4v_;
    bool begins_ = false;  // a slice, with the next skip
    AvcWriter writer_;
    Addr out_at_ = 0;
    std::uint32_t out_size_ = 0, started_with_ = 0;
};

}  // namespace vitaemu

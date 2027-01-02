// The console's chip for Wi-Fi and Bluetooth, Marvell's 88W878S, as the third SD controller sees it: an SDIO card of
// three functions. Here is what every such card has (commands, its own registers, what it says it is, its interrupt);
// what the functions do is for the chip behind it, made up (WifiChip) or modelled (RadioChip).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include "common/bytes.h"
#include "core/diagnostics.h"
#include "hw/emmc/sdif_card.h"

namespace vitaemu {

class RadioCard : public SdifCard {
public:
    ~RadioCard() override = default;
    RadioCard(const RadioCard&) = delete;
    RadioCard(RadioCard&&) = delete;
    RadioCard& operator=(const RadioCard&) = delete;
    RadioCard& operator=(RadioCard&&) = delete;

    // From the syscon. Without it nothing answers, as before the first time.
    virtual void set_power(bool on);
    bool command(unsigned index, std::uint32_t argument, Reply& reply) override;
    void take(ByteSpan data) override;

    std::function<void(bool)> on_interrupt;  // the card's own, to the controller

protected:
    static constexpr unsigned kFunctions = 4;  // the card's own registers, Wi-Fi, Bluetooth, and its second radio
    static constexpr std::uint32_t kPort = 0x1'0000;  // where a function's registers end, and its packets go

    explicit RadioCard(Diagnostics& diagnostics) : diag_(diagnostics) {}

    void reset();  // as power does it, and the kernel
    void line();   // after anything that `asks` may look at
    bool powered() const { return powered_; }

    virtual void functions_reset() = 0;
    virtual std::uint8_t describe(unsigned function, std::uint32_t at) const;     // in the SDIO standard's words
    virtual std::uint8_t read_register(unsigned function, std::uint32_t at) = 0;  // of 1 to 3, below kPort
    virtual void write_register(unsigned function, std::uint32_t at, std::uint8_t value) = 0;
    virtual Bytes read_port(unsigned function, std::uint32_t at, std::size_t size) = 0;
    virtual void write_port(unsigned function, std::uint32_t at, ByteSpan data) = 0;
    virtual bool asks(unsigned function) const = 0;  // for the kernel's attention

    // `text` makes what is traced, and is called only if somebody reads it.
    template <class Text>
    void note(const Text& text) const {
        if (diag_.wants(Channel::Emmc))
            diag_.event(Channel::Emmc, std::string("wifi: ") + text());
    }

    Diagnostics& diag_;

private:
    std::uint8_t read(unsigned function, std::uint32_t at);
    void write(unsigned function, std::uint32_t at, std::uint8_t value);
    std::size_t size_of(std::uint32_t argument) const;

    std::array<std::uint8_t, 0x100> common_{};
    std::array<std::uint16_t, kFunctions> blocks_{};  // bytes of a block, 0 of them for the card itself
    std::uint32_t writes_ = 0;                        // the command whose data are to come
    bool powered_ = false, awake_ = false, selected_ = false, level_ = false;
};

}  // namespace vitaemu

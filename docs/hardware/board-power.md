# Power chips and battery

The syscon ([ernie.md](ernie.md)) has two chips on its own I2C bus. Its 3.65 firmware decides
what is modelled: what it sends is what they take, and anything else stops the run. The names of
the registers and of their bits come from a reconstruction of the firmware's sources, the
gauge's commands from their match with TI's bq27520. None of this was measured on a console.

## The bus

`K0rI2c` is the syscon's IICA as a master: start, repeated start, stop, a byte sent (interrupt
after nine clocks), a byte received (after eight, then the ninth with or without an
acknowledge). An address without a chip is not acknowledged.

## Power controller, `0xD0`

Registers of 16 bits, the high byte first; one write may set several.

| Register | Holds |
|---|---|
| `0x0F`, `0x81`-`0x84` | the levels of its regulators |
| `0x60` | the power LED's brightness |
| `0xA0`-`0xA4` | what is switched on, a bit for each rail or device |
| `0xA5`-`0xA7`, `0xAA`, `0xAB` | the LEDs and more switches. `0xAA` bit 15 is the memory card slot |
| `0xD0` | its revision, read only |

Nothing follows from a value: no part of the console loses its power because a bit here is clear.
The two exceptions are the motion sensors and the memory card slot.

## Charger and gauge, `0xA4`

The firmware's settings put the charger's registers from `0xA0` and the gauge's commands below,
at one address.

Charger, two bytes each:

| Register | Holds |
|---|---|
| `0xA0` | version `80 31`. The firmware looks after the charge only with `80` first |
| `0xA1` | status. First byte: bit 0 charger, bit 1 battery, bit 2 charging. Second: bit 4 charging, bit 5 the charger's charge on, bit 7 the USB cable's |
| `0xA2` | the USB side. Second byte: bits 2-3 the type, 1 for a PC, bit 6 its voltage is there, bit 7 it may charge. 0 without a cable |
| `0xA3` | control. First byte: bit 7 no charge from the USB cable, bit 6 none from the charger, bit 2 the light follows the charge, bit 0 the light on. Second byte bit 7: no charge at all |
| `0xA4`-`0xA6` | currents, 100 mA a step in the upper half of the first byte: into the battery, from the charger, from the USB cable |
| `0xA7`, `0xA8` | settings, kept as written |

Gauge, 16 bits, the low byte first: `0x06` temperature and `0x20` its own (0.1 K), `0x08` mV, `0x10`
remaining mAh, `0x12` full, `0x3C` design, `0x14` mA (signed), `0x16` minutes to empty, `0x28` health,
`0x2A` cycles, `0x2C` percent. `0x00` takes the orders 1 (device `0x0520`), 2 (firmware), 3
(hardware), `0x11` (hibernate) and `0x41` (reset). `0x3E`, `0x3F`, `0x40` read one word of the maker's
block in data flash, the data's version.

## The battery

`Battery` (`src/hw/board/battery.h`) is what the chips report: by default 80 %, 3950 mV, 250 mA out,
25 C, no charger. `ErnieConfig::battery` sets it at the start, `ErnieBoard::set_battery` later; the
firmware sees a change within 6 s. This one stays as it is.

`BatteryCell` is one that empties and charges, a step each second on the syscon's clock. It takes the other's place
with `--battery <percent>`, or from the first `battery <percent>` or `charger in` of an input script on. The console
takes 250 mA while it is on. The charger, or the USB cable (100 mA, 500 once the console has agreed with the PC),
gives what the syscon allows, and what is left over goes into the battery. Percent, mAh, voltage, current and
temperature follow (`docs/STANDINS.md` 280-286). The kernel's power status (`0x0800`) then says:

| | First byte | Second |
|---|---|---|
| Battery only | `0x40` | 0 |
| Charger, charging | `0xE6` | 0 |
| Charger, full | `0x64` | 0 |
| USB cable, charging | `0xD2` | 1 |

Bit 1 is the one the shell's charging icon goes by.

What the 3.65 firmware and the shell do as it empties, by themselves:

| Battery | What happens |
|---|---|
| Any | the icon has four steps; it follows a jump by an input script late, as the shell looks seldom |
| About 15 % | a first bit in the sleep factor (`0x0003`); no message on the home screen |
| About 11 % | two more bits: the shell shows a crossed-out empty battery, and 15 s later the console goes to sleep |
| 88 to 93 mAh (4 %) | the syscon closes the link, puts the SoC into reset and takes the board's power away, without the shell |

Without power the syscon looks at the battery only every half minute. The button does nothing below about 12 %; with
the charger in, 5 % was enough. The charging light came on 6 s after the charger went in while the console slept, and the
firmware put it out at the wake, though the shell then showed the charging icon. Tested by `battery_cell`, `power_chips` and `ernie_real_charge`.

## Switching off by hand

The power button held for 3 s brings the shell's page with "Cancel" and "Power Off". "Power Off" makes the kernel
send `0x00C0` with 0; the button then starts the console from the beginning.

The syscon's commands for it (`0x0800` power status, `0x0900`, `0x0901`, `0x0980`-`0x098C`) answer
from these.

## The modem's line

P12.6, the 3G modem's status, reads low: no modem is powered. With it high the firmware waits 9 s at a
switch-off before the power button counts again, and with the chips answering, a cold reset leaves
P9.5 low.

## Times, with the button held from the start

Board power (P9.5) at 2190 ms, link (P5.6) at 2215 ms, the SoC's reset (P1.7) at 2237 ms; without the
chips they were 1741, 1745 and 1769 ms. Off (`0x00C0`) puts the SoC into reset after 15 ms and P9.5
goes low after 426 ms; the button then switches it on in 1.6 s.

## Sleep

A short press on the power button darkens the panel; about 15 s later the kernel's idle timer puts the console to sleep. It
stores its state and sends the syscon `0x00C0`, whose first byte says what is wanted: 0 off, 1 sleep, `0x11` sleep and
wake at once.

| | Off | Sleep |
|---|---|---|
| SoC's reset (P1.7) | low | low |
| P9.1, P9.2, P1.5 | low | high: the memories keep their power |
| Board power (P9.5) | low | low |
| Time from the button to the SoC | 1620 ms | 64 ms; 508 ms by itself for `0x11` |
| Wake-up reason (command `0x0010`), second byte `0xFF` | `0x14` | `0x80`; `0x8A` for `0x11` |

DRAM, CDRAM and the second bank of secure RAM keep what they hold. Everything else on the SoC begins anew: the emulator
builds a new machine around the three memories and the syscon that never stopped. How the loader goes on:
[second-loader.md](../boot/second-loader.md#waking-up).
The 64 ms are the syscon alone in a test. In whole runs of the 3.65 console the SoC starts 2.5 s after the button; why is not
known. The lock page is back within half a second of that.
Tested by `ernie_real_sleep` and `ernie_machine_sleep`.

## Between two runs

With `--resume <file>` the emulator can be closed while the console sleeps, and the next run wakes it. The file holds
what has its power then: DRAM, the second bank of secure RAM, CDRAM (only pages that are not empty; 50 MB for a
console on its home screen), the whole state of the syscon with the two chips and the battery on its bus, and the time.
The motion chip has none and begins anew. At the end is a SHA-256 over all of it.

A sleeping system relies on its storage. So the file names the console, the size and time of the storage's and the
card's files, and what is plugged in; if anything differs, or the file is damaged, the console starts instead. The file
is deleted before the console wakes. One run at a time can have a console with `--keep-writes`: another waits for its end.

At the start the emulator lets the syscon run for a second, presses its button, and then puts the time that went by on
its clock. When the window is closed it presses the button for 0.2 s and waits until the console sleeps. The firmware does
not always hear it, seen with 3.65:

| When the button is pressed | What happens |
|---|---|
| in the first 0.4 s after the SoC went into reset | the syscon does not take it, nor a button that is held from then on |
| less than 3 s after a wake | the shell passes over it |
| during a start, before the shell is ready (19 s) | the console sleeps, but on waking the drivers for Bluetooth and the cameras report "busy" without end, and it never sleeps again |
| while it goes to sleep | it wakes |

So the button waits until 5 s after a wake, and a console that started less than 24 s ago is not put to sleep: the run just
ends. Its next start is a full one.

A wake in a new process and one in the same process write the same lines, and the ARM cores run the same number of
instructions to 0.03 %. The lock page is there after 3 s of the machine's time, which take about 2 s on a fast PC; a start
takes 19 s, which take about 25. Tested by `ernie_real_state`, `sleeping_console_file` and `console_sleeps_between_runs`.

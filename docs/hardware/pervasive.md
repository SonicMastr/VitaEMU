# Pervasive

The SoC's block of clock, reset and gate registers, at `0xE3100000`. This page lists
what the boot code is known to use and how `src/hw/soc/pervasive.cpp` models it. Names
are the ones in psp2's register header where it has one.

Every register below is 32 bits and plain storage: it reads back what was written and
has no other effect in the emulator, except where noted. An offset that is not listed
does not exist: touching it stops the run, so a register nobody has looked at cannot
be mistaken for one that reads zero.

| Offset | Name | Use by the boot code |
|---|---|---|
| `0x0000` | revision | Read-only. Must be at least `0x42` in its low 24 bits; bit 31 selects how bits 29:28 give the DDR channel count; `0x30` and `0x32` skip a write to the eMMC engine. The emulator returns `0x00000042` |
| `0x0004` | cache status | Read-only. Bit 1 says the level 2 cache is defective; the ARM boot loader reads the word beside the revision and only prints a line if the bit is set. The emulator returns 0 unless the device is built with another value (`docs/STANDINS.md`, 54) |
| `0x0030`, `0x0050`, `0x0180` | unnamed | written during ARM start and early boot |
| `0x0044` | DDR isolation | DDR bring-up |
| `0x0110`, `0x0114` | SDIF settings | NSKBL writes `0x200` to both after `0xA9`; what they set is not known |
| `0x0124` | SDIF voltage | bit 0 set before the eMMC is used |
| `0x0194` | game card | cleared after an SNVS command |
| `0x1000` | reset: ARM | `0x0001000F` holds the cores in reset. A write is shown as the event `arm reset` |
| `0x10A0`, `0x10A4`, `0x10A8` | reset: SDIF 0, 1, 2 | 0 to release |
| `0x1100` | reset: GPIO | 0 to release |
| `0x1104` | reset: SPI 0 | 0 to release |
| `0x1120`-`0x113C` | reset: UART 0-7 | |
| `0x1160` | reset: DDR | |
| `0x1184` | unnamed | ARM clock sequence |
| `0x1190` | reset: Bigmac | pulsed (1, then 0) during the SDIF reset; no effect here |
| `0x2000` | gate: ARM | |
| `0x20A0`, `0x20A4`, `0x20A8` | gate: SDIF 0, 1, 2 | 1 to clock |
| `0x2100` | gate: GPIO | 1 to clock |
| `0x2104` | gate: SPI 0 | 1 to clock |
| `0x2120`-`0x213C` | gate: UART 0-7 | |
| `0x2160` | gate: DDR | |
| `0x2180` | unnamed | ARM clock sequence |
| `0x3000` | ARM clock | 1: 41, 3: 83, 4: 111, 5: 166, 6: 222, 7 and 10: 333, 8 and 14: 444, 9 and 15: 500, 12: 125, 13: 250 MHz (henkaku wiki, and `second_loader`'s own table). The kernel starts with 7, and goes by 5 and 13 to 14. 0, 2, 11 and more than 15 stop the run |
| `0x3004` | its divider, d | the cores run at (16 − d)/16 of that. 8, half, when the console has nothing to do. Over 15 stops the run |
| `0x3040` | Cmep clock | The low digit selects the frequency the MeP timer counts at: 4 is 56 MHz, 6 is 111 MHz. Any other value stops the run |
| `0x3050` | bus clock | |
| `0x3090` | DRAM clock | |
| `0x5000`-`0x501C` | UART clock generators | |
| `0x10C00` | unnamed | ARM clock sequence |

The ARM boot loader, before progress code `0x83`, uses only registers already in the
table, plus `0x0004`: the GPIO gate (`0x2100`: read, OR in 1, read back) and, for
each UART it starts, the reset word (`0x1120 + 4n`: set, later cleared and read
back), the gate (`0x2120 + 4n`: set, read back) and the clock generator
(`0x5000 + 4n` = `0x1001A`). Its source has seven UARTs (n = 0 to 6); the eighth word of
each kind in the table was there before and is kept. Tested by `pervasive_arm_side`.

The loader waits for most writes by reading the register back until it shows the
value written; there is no timeout, so storage is the least that lets it continue and
is what a working console shows.

## Registers with behaviour of their own (added for second_loader)

| Offset | Behaviour |
|---|---|
| `0x00C0` | bus status. Bit 0 reads 1 until 1 is written to it, then 0: a handshake in the ARM clock sequence. Bits 3 and 4: see below. Writing a one clears that bit |
| `0x1004`, `0x2004` | DSP reset and gate: storage |
| `0x4000`-`0x4014`, `0x40A4`-`0x40AC` | voltage calibration words, read-only. They read 0 here ("not calibrated") |

## What SKBL uses between 0x83 and 0x88

Every offset, its order and what is written come from a trace of the 3.65 loader; what
the registers are for is psp2's account or not known. Tested by
`pervasive_bus_operations` and `pervasive_skbl_registers`.

| Offset | Behaviour |
|---|---|
| `0x003C`, `0x0040`, `0x0048`, `0x00B0`, `0x00B4`, `0x02F8` | storage |
| `0x3010` | the GPU's clock: upper half its cores, lower half what they share. 0, 1, 2, 3, 5 and 7 are 41, 55, 83, 111, 166 and 222 MHz. Other values, and halves that differ, stop the run. The kernel writes `0x30003` when there is work and 0 at rest |
| `0x3094`, `0x30C0`, `0x30C4`, `0x10FC0` | storage; the `0x3000` ones are clock settings |
| `0x1000` + `0x24 0x28 0x40 0x48 0x154 0x158 0x164 0x170 0x174` | resets: storage |
| `0x2000` + the same | gates: storage. SKBL sets each and reads it back |
| `0x1050`-`0x1068`, `0x2050`-`0x2068` | resets and gates of the seven DMA controllers, after `0x88`: storage |
| `0x02F0`, `0x0300`, `0x0304`, `0x0308` | read 0; a write stops the run (`docs/STANDINS.md`, 68) |
| `0x0054`, `0x0058`, `0x005C`, `0x0060` | writing 1 starts a bus operation. It is finished at once: the register reads 0, and bit 1, 2, 3 or 4 of `0x00C0` is set, which SKBL waits for and then clears by writing it back. Any other value stops the run (`docs/STANDINS.md`, 69) |

SKBL reads the reset word `0x1154` again after `0x85`: with 0 there it programs the
debug-bus firewall and sets the second DDR controller's access up. On the console with
default DIP switches it also starts that controller ([ddrc.md](ddrc.md)).

The Cmep and the ARM reach one and the same block. The model does not tell them apart:
neither side is refused a register only the other is known to use.

## What the kernel's drivers use

| Offset | Behaviour |
|---|---|
| `0x1030` | reset of Venezia: bit 0 let go starts it ([venezia.md](venezia.md)) |
| `0x1034`, `0x3030`, `0x8000`-`0xFFFF`, `0x10100`-`0x10268`, `0x10F60`-`0x10F70` | the VIP's reset, clock, locks and windows ([vip.md](vip.md)) |
| `0x6000`-`0x6FFF` | Venezia's doorbells; six words of them are the VIP's |
| `0x10300`-`0x103BC`, `0x10400`, `0x10E08`, `0x10E44` | Venezia's windows on the memory: storage |
| `0x0140`, `0x0148` | storage: a switch for each DSI head |
| `0x3020` | Venezia's clock: 1 to 7 are 41, 55, 83, 111, 166, 222 and 333 MHz, 0 is taken as none; more stops the run ([venezia.md](venezia.md)) |
| `0x3044`, `0x3060`-`0x3070`, `0x30A4`, `0x30B0`, `0x31D0`-`0x3214` | clocks of the USB ports, the memory stick controller and sound: storage |
| `0x0188` | the motion sensors' SPI, off or on: storage. The kernel reads it as its motion driver starts; with a battery to report that is before the logo |
| `0x3100`-`0x31C8` | the pixel clocks: storage |
| `0x10F30` | a bit for each USB port that is ready: once its gate (`0x2090 + 4n`) is open |
| `0x10F34` | takes a write and stays 0 |
| `0x10F40` | bit 0: a stick is in the memory card slot (`docs/hardware/msif.md`) |
| `0x10F44` | what happened there: bit 0 it went, bit 1 it came; ones written clear them. While one is set, interrupt 60 is up |
| `0x10F50` | a bit for each USB port with voltage on its cable |
| `0x10F54` | two bits a port, from bit 4n: that it came, that it went; a one clears one. While one is set and not masked, the port's interrupt (171 for port 2) is up |
| `0x10F58` | the mask: a one keeps that bit from the interrupt |
| `0x1000` + n, `0x2000` + n | resets and gates of those blocks: storage |

`docs/STANDINS.md`, 95, 109 and 181. Tested by `pervasive_live` and `pervasive_readback`.

## The PSP side's core

The words the drivers give the Allegrex its power, clock and reset with, as psp2 has them.
Tested by `vita_machine_psp`, `vita_machine_psp_words` and `vita_machine_psp_driver`.

| Offset | Behaviour |
|---|---|
| `0x1020` | its reset: bit 0 holds the core, the PSP's devices as after power-on. It reads 1 from the start |
| `0x02FC` | the flag beside it (1 while it is held, by the drivers' routine): bit 0 makes the core stand still |
| `0x2020` | its clock gate: the core runs with both of bits 0-1 |
| `0x30A0`, `0x30C0` | its core clock and bus clock: the core runs with bit 0 of both |
| `0x1024` | the SonyRegbus's reset: bit 0 puts its access words back to 4, and an access while it is held stops the run. Its gate, `0x2024`, is storage |
| `0x30C4` | the compat and GPU crossbar clock: 0 is 333 MHz, 2 is 222 MHz; another value while the core is let go stops the run |
| `0x31E0` | low byte `0x0A` or `0x0F`, and other users' bits: storage |

The rest of what the ARM has of the PSP side is in `src/hw/psp`: the SonyRegbus words at
`0xE8000000` (the Cmep has them too), the bank words of Grab's secure page at `0xE8300000`,
the port stops of its other page at `0xE8301000` (bits 6 and 7 are the PSP's, whose core waits),
the lines at `0xE5070000`, the LCD DMA at `0xE5071000` and the shared SRAM at `0xE8100000`
(the Cmep has it too). Line n from the PSP is a pulse on ARM interrupt 64 + n; from line 16 it
stops the run, since 80 to 95 are Venezia's.

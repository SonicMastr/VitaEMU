# The chip for Wi-Fi and Bluetooth

A Marvell 88W878S on the third SD controller. In it is a computer of its own, which runs a program that the console's kernel sends it at
every start. VitaEMU has two of this chip, and both are off unless asked for:

| | |
|---|---|
| `--wifi` | a chip that is made up: it takes the program, throws it away and answers in its place. It works, with an access point and a keyboard: [network.md](network.md#wi-fi) |
| `--wifi --wifi-rom <file>` | the chip itself, which runs that program. Begun: it loads and starts it, and the run stops at the first register that is not modelled. It needs a copy of the chip's own ROM, 288 KB, which no update has |

The design and the order of what comes next are in `docs/superpowers/specs/2027-01-01-radio-chip-design.md`; what is assumed is 425 to 429 in
[STANDINS](../STANDINS.md).

| Part | Where |
|---|---|
| What both have: the card that the SD controller sees | `src/hw/board/radio_card.*` |
| The one that is made up | `src/hw/board/wifi_chip.*`, `bluetooth_half.*`, `bluetooth_keyboard.*` |
| The processor, ARMv5TE, interpreted | `src/cpu/armv5` |
| The chip, with its clock and memories | `src/hw/radio/radio_chip.*` |
| Its blocks | `src/hw/radio`: `radio_interrupts`, `radio_timers`, `rom_patches`, `copy_engines`, `sdio_functions`, `program_loader` |

Below is what the blocks do as far as the program shows it. Registers are 32 bits wide if nothing is said.

## Memory

| Address | Size | |
|---|---|---|
| `0x00000000` | 1 MB of space | the program and its variables; the processor's vectors |
| `0x03F00000` | 288 KB | the ROM: operating system, tables, much of Bluetooth |
| `0x04000000` | 64 KB | data |
| `0x80000000` to `0x9001FFFF` | | registers |
| `0xC0000000` | 256 KB | packets, for the processor, the card and the radio |

## The program's way in

The kernel waits until `0x30` of function 1 has bits 0 and 3, reads at `0x40` how many bytes the chip wants, and writes as many to the port,
filled up to blocks of 256. Each part has a header of 16 bytes: kind (1 data, 4 the end), address, size, checksum. The data come next, with their own
checksum as the last four of `size`. An odd number at `0x40` asks for the same part again. The checksum is a CRC-32 (`0x04C11DB7`, the highest bit first, from
0, not turned round at the end), with its highest byte first. 3.65's file has 390 parts.

## The card's functions: `0x80000100`, `0x200`, `0x300`

Wi-Fi, Bluetooth and a second Wi-Fi radio for Bluetooth's fast transfers. Both sides see the same registers.

| Offset | |
|---|---|
| `0x02`, `0x03` | the kernel's: what may interrupt it, and what did (1 something to read, 2 it may write). Reading `0x03` clears it |
| `0x04`, `0x06` | a bit for each of 16 ports: something waits there for the kernel; it is free for a packet of the kernel's. The chip's writes of two bytes add bits, and one of 0 takes all back; a transfer takes its bit away |
| `0x08` to `0x27` | the length of what waits, two bytes for each port |
| `0x30` | the chip has something new: 1 a free port, 2 a packet, 8 it is ready at all |
| `0x34`, `0x38` | what the chip's processor wants to know of, and what was: 1 the kernel has written, 2 read. Line 8 |
| `0x40`, `0x44` | where in the chip's memory the packet at a port is, or shall go; for the ports that `0x48` and `0x49` name |
| `0x60` | two bytes that the program sets to `0xFEDC` once it runs |

An address of the port with bit `0x1000` means several ports at once: bits 4 to 11 say which, counted from the port in bits 0 to 3, each packet from the
beginning of a block. Port 0 of Wi-Fi has orders and events, the others frames.

## Interrupts: `0x80002800`

`0x00` what is pending and enabled, `0x08` enables, `0x0C` disables, `0x100` the lines as they are, `0x108` which of them are fast interrupts. Lines 4 to 7 are
the timers, 8 the card, 10 and 17 the radio's, 15 and 16 the copy engines, 23 a fatal error.

## Timers: `0x80003000`

Four, each counting down. `0x00` to `0x0C` where they begin, `0x10` four bits for each (0 again and again, 1 runs, 3 divided), `0x14` to `0x20` where they
are, `0x24` which are through (writing a 0 clears), `0x28` which may interrupt, `0x2C` the divider of timer 0 and `0x30` that of the others, less 1.

## Patches of the ROM: `0x80003800`

Four words of the ROM that the processor fetches as something else: addresses at `0x00` (bits 31 and 30 switch one on), words at `0x80`. `0xB8` is the switch for
all. The program puts a SWI there, and its handler reads at `0xB0` which of the four it came from. What is read as data is not changed.

## Copy engines: `0x8000E800`

Two. Length `0x00`, source `0x10`, destination `0x20`, control `0x40`, each with the second engine's 4 further on. In the control register: bits 2 to 3 and 4
to 5 the ways of source and destination (0 upwards, 1 downwards), 6 to 8 how much at a time (5 one byte, 7 32), bit 12 starts it, bit 20 ends it. Downwards, the
addresses are those of the last piece. When it is through, the length is 0.

## What was seen

With 3.65's kernel on a console from a shop: it finds the chip, sends the 390 parts, each of which has the right checksum, and the program starts. It stops at
its first register, the one at `0x8000200C` of the block for clocks and power. That was with an empty file in the ROM's place, which is enough to get there.

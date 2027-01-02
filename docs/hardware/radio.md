# The chip for Wi-Fi and Bluetooth

A Marvell 88W878S on the third SD controller. In it is a computer of its own, which runs a program that the console's kernel sends it at
every start. VitaEMU has two of this chip, and both are off unless asked for:

| | |
|---|---|
| `--wifi` | a chip that is made up: it takes the program, throws it away and answers in its place. It works, with an access point and a keyboard: [network.md](network.md#wi-fi) |
| `--wifi --wifi-rom <file>` | the chip itself, which begins in its ROM and runs that program. The console finds the network, joins it, with a password if it has one, and uses it; Bluetooth finds nobody yet, and the run stops at the first thing that is not modelled. It needs a copy of that ROM, 288 KB, which no update has |

The design and the order of what comes next are in `docs/superpowers/specs/2027-01-01-radio-chip-design.md`; what is assumed is 425 to 429 and 431 to 442 in
[STANDINS](../STANDINS.md).

| Part | Where |
|---|---|
| What both have: the card that the SD controller sees | `src/hw/board/radio_card.*` |
| The one that is made up | `src/hw/board/wifi_chip.*`, `bluetooth_half.*`, `bluetooth_keyboard.*` |
| The processor, ARMv5TE, interpreted | `src/cpu/armv5` |
| The 8051 of its radios, interpreted | `src/cpu/mcs51` |
| The chip, with its clock and memories | `src/hw/radio/radio_chip.*` |
| Its blocks | `src/hw/radio`: `radio_interrupts`, `radio_timers`, `rom_patches`, `copy_engines`, `sdio_functions`, `radio_clocks`, `slow_clock`, `radio_serial`, `radio_units`, `radio_controller`, `radio_front_end`, `wifi_radio`, `wifi_front_end`, `bluetooth_radio`, `bluetooth_front_end`, `bluetooth_link`, `radio_baseband`, `radio_pins`, `radio_mac` |
| What is in the air: a frame, and the access point that the chip meets there | `src/hw/radio/air_frame.*`, `access_point.*` |
| The one network, which the chip that is made up has too | `src/hw/board/wifi_network.*` |

Below is what the blocks do as far as the program shows it. Registers are 32 bits wide if nothing is said. A read of the memory at `0x90014000` after a change of a clock waits for that.

## Memory

| Address | Size | |
|---|---|---|
| `0x00000000` | 1 MB of space | the program and its variables; the processor's vectors |
| `0x03F00000` | 288 KB | the ROM: operating system, tables, much of Bluetooth. Its first 64 KB are at `0xFFFF0000` too, where the processor begins |
| `0x04000000` | 64 KB | data |
| `0x80000000` to `0x9001FFFF` | | registers |
| `0xC0000000` | 256 KB | packets, for the processor, the card and the radio |

## The program's way in

The ROM looks at the straps (`0x80002000`, bits 0 to 2) for where the program comes from: 5 means the card, and then it looks for nothing else.
It writes down what the card says of itself, tries an EEPROM and a flash on the serial bus, sets the clock, and asks for the first part.
After the last part it says once more that it is ready, which the kernel waits for, and jumps to the program.

The kernel waits until `0x30` of function 1 has bits 0 and 3, reads at `0x40` how many bytes the chip wants, and writes as many to the port,
filled up to blocks of 256. Each part has a header of 16 bytes: kind (1 data, 4 the end), address, size, checksum. The data come next, with their own
checksum as the last four of `size`. The ROM works the checksums out itself. An odd number at `0x40` asks for the same part again. The checksum is a CRC-32 (`0x04C11DB7`, the highest bit first, from
0, not turned round at the end), with its highest byte first. 3.65's file has 390 parts.

## The card's own: `0x80000000`

What the card says of itself is the ROM's to write: 128 bytes each at `0x80000800` for the card (bytes 2 to 5 who made it and what it is), then for
each of its functions (a kind byte, then the same). `0x00`, `0x20`, `0x30` and `0x40` get a value each as the ROM begins; what they do is not known.

## The card's functions: `0x80000100`, `0x200`, `0x300`

Wi-Fi, Bluetooth and a second Wi-Fi radio for Bluetooth's fast transfers. Both sides see the same registers.

| Offset | |
|---|---|
| `0x02`, `0x03` | the kernel's: what may interrupt it, and what did (1 something to read, 2 it may write). Reading `0x03` clears it |
| `0x04`, `0x06` | a bit for each of 16 ports: something waits there for the kernel; it is free for a packet of the kernel's. The chip's writes only add bits, a transfer takes its bit away. Port 0 may be offered by the bits of `0x30` alone, as the ROM and Bluetooth do it |
| `0x08` to `0x27` | the length of what waits, two bytes for each port |
| `0x30` | the chip has something new: 1 a free port, 2 a packet, 8 it is ready at all |
| `0x34`, `0x38` | what the chip's processor wants to know of, and what was: 1 the kernel has written, 2 read. Line 8 |
| `0x40`, `0x44` | where in the chip's memory the packet at a port is, or shall go; for the ports that `0x48` and `0x49` name |
| `0x60` | two bytes that the program sets to `0xFEDC` once it runs |

An address of the port with bit `0x1000` means several ports at once: bits 4 to 11 say which, counted from the port in bits 0 to 3, each packet from the
beginning of a block. Port 0 of Wi-Fi has orders and events, the others frames.

## Interrupts: `0x80002800`

`0x00` what is pending and enabled, `0x08` enables, `0x0C` disables, `0x100` the lines as they are, `0x108` which of them are fast interrupts. Lines 4 to 7 are
the timers, 8 the card, 10 and 17 the radio's, 15 and 16 the copy engines, 21 Bluetooth's link controller, 23 a fatal error.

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

## Clocks and power: `0x80002000`

| Offset | |
|---|---|
| `0x00` | what the board has: bits 0 to 2 where the program comes from, bits 9 to 11 the crystal (4: 26 MHz), bit 4 a slow clock from outside |
| `0x18` | the chip's revision, in the lowest byte |
| `0x70` | bit 17: the radio's synthesizer has its frequency |
| `0x80`, `0x88`, `0x8C` | events on line 22: two registers of which may interrupt, and which came. Writing a 0 clears |
| `0x190`, `0x198`, `0x19C` | the same for the radio's on line 30 |
| `0xE4`, `0xF8` | the thermometer: bit 13 of the first starts it, bit 17 of the second says that it is through, bits 18 to 25 the value |
| `0x108` | bits 16 to 19: the processor's speed, a choice of 16 |
| `0x10C`, `0x110`; `0x17C`, `0x180`; `0x184`, `0x1A0` | what each choice means, four bits each: which clock of the multiplier, which of the second one, how far the crystal is divided |
| `0x120` | which of them it is: bits 30 and 31 are 2 for the multiplier's |

## The slow clock: `0x80002400`

32,768 Hz, which also counts while the chip sleeps: `0x34`. Bit 15 of `0x04` measures it against the crystal, for at least as many of the
crystal's cycles as `0x30` says; `0x24` and `0x2C` are then the cycles and the ticks, and bit 0 of `0x38` says so. Bit 5 of `0x08` counts
down from `0x90` and wakes the chip, by event 5 of line 22.

## The serial bus: `0x90000800`

To the radios and the analog part, which are lists of registers of a byte. `0x04` says to whom (bit 3 the Wi-Fi radio, 11 the analog part, 12 the
Bluetooth radio; bit 14 means the memory of its processor), `0x28` the register, `0x24` the value, `0x08` starts, `0x1C` says how it went
(bit 3: nobody answered). Each of the radios has an 8051, whose program comes over this bus too, from `0x8000` of the processor's memory on:
first its length, then two bytes at a time, then, at `0x8000` again, the sum of all these bytes.

## The Wi-Fi radio

Its 8051 begins at 0 with that program, and sees the radio's 512 registers as external memory at `0xF000`. The chip's processor and the 8051 talk
through them:

| Register | |
|---|---|
| `0x002` | what is switched on; bit 1 lets the 8051 begin its calibration |
| `0x007` | bits 7 and 6: what it shall do, 2 and 3 to begin with, 1 in use |
| `0x019` | bit 1: the sum of the program was wrong |
| `0x047` | by these bits the processor leads the 8051 through the calibration step by step; bit 5 asks for a measurement |
| `0x0B2` | events of the 8051, cleared by writing ones: bit 0 it has nothing left to do, bit 1 it waits for the last steps, bit 4 the frequency was lost, bits 5 and 6 it has started. `0x0B3` allows them as interrupts |
| `0x0C4` | bits 0 and 1: it waits for the first or the second step |
| `0x0C7`, `0x0C8` | a switch for each of two stages of the supply, and whether it is up |

To calibrate, the 8051 changes a register by one, lets a comparator decide whether that was too far, and goes on until the answer changes. The
comparators are bits of `0x0B7`, `0x0B8` and `0x141`; those of the eight receive and four transmit registers are shared, and the special function
registers `E8` and `C0` say whose turn it is. Two comparators of the direct current are at port 1, with the value they judge in `EE` and `ED`, 16
times the one and the other. A detector's value is in `F3`. Port 0 holds why the 8051 was interrupted, `F1` which step it is at, and as it has done
the last it sleeps.

## The Bluetooth radio

Its 8051 works the same way, with other registers. The program goes to `0x8000` and lies behind a page of 256 bytes that is there already and leads
each interrupt to the same place one page on. A table for the transmitter goes to `0xC000`. The 512 registers are at `0x3C00` of the external memory, and
768 bytes of the 8051's own at `0x2D00`.

| Register | |
|---|---|
| `0x002` | bit 1 lets the 8051 run, bit 0 holds it |
| `0x046` | bits 5 and 6: the program and the table have come; bit 7: a sum was wrong |
| `0x051` | what the calibration is doing: bit 3 it is through, bit 5 it took too long |
| `0x056` | bits 0 to 5: the 8051's state, its special function register `C1`. `0x0F` is the last, which the chip's processor waits for |
| `0x057`, `0x059` | a bit for each part of the calibration: done, and wanted |
| `0x16F`, `0x170` | a switch for each of four memories, and whether it is ready |

For each of the channels it sets the oscillator and counts (`F3`, `F4`), and keeps what it found. `F5` and `F6` measure a filter, `F2` converts a current, a
balance or the temperature, and bits 0 to 3 of `C8` are comparators for the offsets of the receiver. Setting bit 5 of port 3 with bit 0 of `EB` stops it
until something interrupts.

## The Bluetooth link controller: `0x90010000`

Registers of 16 bits, some used as bytes or as pairs, and 6,258 bytes of memory at `0x90014000` that the processor shares with it. Its clock
counts pairs of slots, 1.25 ms each, in 26 bits. Its interrupt is line 21.

| Offset | |
|---|---|
| `0x020` | bits 0 to 3: what it does with the air; 5 and 6 when it needs it, which Wi-Fi asks for |
| `0x030`, `0x038` | events, cleared by writing them back, and which of them may interrupt |
| `0x120`, `0x160` | its timers: which are in use, and which of those have counted down. The program's handler takes one out of use, so that it asks no longer |
| `0x17E` | which of its other parts ask for the interrupt |
| `0x800`, `0x820`, `0x840`, `0x860` | four links: at `0x08` and `0x0A` of each its clock, at `0x1E` where in a slot that goes on. The first is the chip's own |
| `0x880`, `0x882` | two timers, counting slots down to 0 |
| `0x8A0` | commands. The program waits two slots after each |
| `0xC40` | the radio's registers: bits 0 to 8 which, bits 11 to 13 how many less 1, bit 15 reading, bit 14 starts, bit 10 it is through. The bytes are at `0xC44` |

## The baseband: `0x90002000`

Registers of a byte, one in every word. `0x10D` asks for its clock (bit 7) and says that it runs (bit 6); `0x3B7` and `0x3B8` begin a
measurement and say that it is through.

## Pins and the chip's own measurements: `0x90000000`

What a pin is for at `0x200`, `0x204`, `0x25C` and `0x260`, its level at `0x20C` and `0x268`. At `0x400`, 32 bytes of which each can be written once:
the maker keeps there what was measured of this chip.

## What takes frames from the air: `0x8000A000`

| Offset | |
|---|---|
| `0x000` | where the rings of what shall go are |
| `0x010`, `0x014` | how far the ring is filled that says which frames went, and how far the program has read it |
| `0x018` to `0x07C` | for each of 13 rings of what shall go, how far it is filled and how far it is sent |
| `0x254`, `0x258` | a bit for each ring holds it; it is held |
| `0x310`, `0x314`, `0x318` | reads (bit 9) and writes (bit 10) a table of addresses |
| `0x3F0`, `0x3F4`, `0x390` | the ring of received data: how many buffers and, in the upper half, how far it is filled; where its descriptors are; how far it is free again |
| `0x410`, `0x414`, `0x3A0` | the same for what manages a connection |
| `0x418`, `0x41C`, `0x3A4` | for beacons and the questions of others who search |
| `0x420`, `0x424`, `0x3A8` | for control frames |
| `0x510`, `0x514` | events, cleared by writing a 0, and which of them ask for line 10. One that the program has read asks no more until it comes again: the program clears some of them long after its interrupt |
| `0x528`, `0x52C` | the chip's own address |
| `0x550`, `0x554` to `0x570` | how long the name of its network is, and the name |
| `0x600`, `0x604` | the clock that all in a network share, in microseconds |
| `0x650`, `0x658` | stops all; bits 4 and 5: it stands |

Events: 7 data, 11 what manages a connection, 26 a beacon or a question, 31 a control frame, 25 with each of them, 15 something was sent.

A ring of received frames has descriptors of 8 bytes: bit 31 it is free, bits 4 to 19 the size of its buffer, bits 21 and 0 a frame begins, bit 20 it ends;
then where the buffer is. "How far" is a descriptor's offset with a bit more, 12, that turns with every round: both the same means full. A frame
comes with 64 bytes before it, which say how it was heard: at 2 `0xBEEF`, at 7 and 11 the noise and the signal (-15 less that many dBm), at 27 the
rate. Then how long it is, a header that always has room for four addresses, 4 bytes that are not used, and the body.

A ring of what shall go has 64 addresses of requests of 76 bytes, and is at `0x000` with its number in bits 8 to 11: at 4 where the frame is,
at 10 how often it was tried again, at 28 flags (bit 8 nobody answers, bit 12 its rate is at 40), at 44 a list of rates otherwise. When the frame has gone, the
request's address is put into the ring at `0xD00`, and bit 16 of its first word says that nobody heard it. The frame has its length, the same header and its body.

To which channel the chip listens is not the MAC's to know: it is in the Wi-Fi radio's registers `0x029` to `0x02D`, as how much faster than the crystal
the oscillator swings, a whole number of 9 bits and a fraction of 21 with a sign. 1 is 19.5 MHz there.

## The engine for the keys: `0x9000A000`

| Offset | |
|---|---|
| `0x00` | bit 0 starts it and is 0 again at the end; bits 8 and 9 it is done, which is line 17 as long as they are not cleared; bit 3 the check was wrong |
| `0x04` | what it shall do, `0x410` encrypt or `0x418` decrypt, and in the upper half how long the data are, without the check |
| `0x08` to `0x14` | the key |
| `0x38`, `0x3C` | where the data are, and where the result goes |
| `0x40` to `0x6C` | the three blocks before the data that only the check covers, as 802.11 has them for CCMP; the first has the frame's number, and the engine counts with it too |
| `0x1100` | `0x8000`: this engine's turn. At `0x9000B000` begins another one, for WEP, which is not modelled |

To encrypt, the 8 bytes of the check are put behind the data. To decrypt, they have to be there, and the program has the data moved down over the
number before them. The program does the rest by itself: the exchange of four messages that leads to the keys of a connection, with
the key that the kernel gives it, and the wrapping in which the key for the group comes.

## What was seen

With 3.74's kernel on a console from a shop and the ROM of a development kit's chip: the kernel finds the chip and sends the 390 parts, each of which has the
right checksum, and the program starts. It sets clocks, interrupts, the baseband and the MAC, and sends the Wi-Fi radio's 8051 its
program, which goes through its whole calibration, and then the Bluetooth radio's, which does the same. Both halves say that they run, the
kernel asks the Wi-Fi half about ten things and gives the Bluetooth half about twenty orders, each is answered, and the chip sleeps.

With `--network` and the Wi-Fi settings opened, the kernel wakes it and has it search: it asks on each of the 11 channels for 0.1 s, hears the access point's
answer and its beacon on channel 6, and "VitaEMU" is in the list. Chosen there, the program joins it, the console gets its address by DHCP and looks up a name, and
between frames the chip says that it sleeps and fetches what has come meanwhile. Settings' connection test gives the same as with the chip that is made up.

With `--wifi-password` Settings ask for it. With the right one the console is in, and the Browser shows the test host's page; with a wrong one the access point hears answers
whose check is wrong, asks four times, sends the console away, and Settings say that the password may not be correct (`NW-3158-7`).

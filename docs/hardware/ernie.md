# Ernie (syscon)

Source: the henkaku wiki pages "Ernie" and "Ernie Secure", supplied by the user on
2026-12-21, condensed. Captured packets on those pages come from real consoles and are
not reproduced; only their shape is. Key and passphrase values are built into
second_loader and Ernie's firmware and are not recorded here.

Ernie is the system controller: power, buttons, non-volatile storage, the resume
pointer across suspend. It talks to the SoC over SPI plus a few GPIO lines.

Hardware: NEC 78K0R/Kx3 (uPD79F0109, 121 pins) on fat consoles, devkits and PS TV;
Renesas RL78/G13 (R5F1ZCRK, 384 KiB code flash at 0, 8 KiB data flash at `0xF1000`,
1 KiB erase blocks) on slim consoles. A 78K0R/Kx3-L variant with 2 KiB blocks is known
only from update packages. The firmware detects its board from the hardware info.

The 78K0R is a processor of 16 bits with 8-bit registers in four banks, 256 KiB of flash and
12 KiB of RAM. [k0r.md](k0r.md) has its rules; `src/cpu/rl78` runs it, checked on the real
firmware. The rest of the chip and what is around it is under "The board" below.

## The update package and the flash

An update holds the syscon's firmware for each board as an SPKG of type 8 (sceutils calls
them `pervasive8`). Inside, seen in all four of 3.65 and named by the wiki's "Syscon
Update" page, is a run of packets: type (1 byte), offset of the data (1), size of the data
(2, **high byte first**), then little-endian fields.

| Type | Contents | Length |
|---|---|---|
| `0x01` | `+4` firmware version, `+8` hardware info | `0x10` |
| `0x02` | `+4` 0, `+8` firmware type: 1, which the wiki gives as 78K0R/Kx3 | `0x10` |
| `0x10` | `+4` block number, `+8` data size again (`0x400`), data at `+0x10` | `0x410` |
| `0x20` | `+4` SHA-1 | `0x18`, the end |

They come in this order. Only the blocks' data is encrypted: AES-128-CBC in one chain over
all blocks in the order of the file ([key-material.md](../boot/key-material.md)). The
SHA-1 is of the same bytes decrypted. `src/firmware/syscon_update.h` reads it.

The flash of a 78K0R board is 256 KiB. On `0x00416000`, the board VitaEMU emulates:

| Flash | Contents |
|---|---|
| `0x00000`-`0x00FFF`, `0x0C000`-`0x2EFFF`, `0x3B800`-`0x3BBFF` | from the update. The vectors are at 0, the hardware info and the version at `0xF00` |
| `0x01000`-`0x0BFFF` | the resident updater. No update holds it: left erased |
| `0x2F000`-`0x3B7FF`, `0x3BC00`-`0x3BFFF` | not in the update: left erased |
| `0x3C000`-`0x3FFFF` | non-volatile storage. Not in the update either |

Erased is `0xFF` ([STANDINS](../STANDINS.md), 83).

## The board

`ErnieBoard` (`src/hw/syscon/ernie_board.h`) runs the 3.65 firmware by itself. It has the
registers that firmware touches and no others: anything else stops the run. The table of
them is in the plan of milestone 5, stage 3. What it does with them:

- **Pins.** P4.6 is the power button, low when pressed, and also INTP1. P9.5 switches the
  board's power on, P5.6 opens the link to the SoC, P1.7 lets the SoC out of reset 23 ms after. P12.6 reads low (the modem's
  line). P14.0 is the supply of the chip for Wi-Fi and Bluetooth: high on the boards of the shops' consoles. A kit's drives
  it low for the chip, and P3.1 high; which of the two is the supply there is not known. P13.1, high, lets the chip out of
  reset. It has both while the console is awake. Every other input reads high.
- **The chip's timers.** TM10 ticks every 4.000 ms (vector `0x56`) and drives everything. TM02 and
  TM03 count once, for short waits. The RTC interrupts every half second (vector `0x36`).
- **I2C.** A power controller at `0xD0`, and a charger with the battery's gauge at `0xA4`
  ([board-power.md](board-power.md)).
- **The controls** are pins that read low when pressed: P8.0 to P8.7 up, right, down, left,
  triangle, circle, cross, square; P5.0 to P5.3 select, L, R, start; P11.2 and P11.3 volume;
  P11.5 the PS button. Commands `0x0100`, `0x0101` and `0x0104` carry them to the SoC,
  asked at every picture.
- **The headphones' socket** is P14.2, low with a plug in it. The same commands carry it, turned over: bit 3 of
  their fourth byte is set while headphones are in. Command `0x0899` switches the supply for a remote in the cable (bit 11
  of the power controller's register `0xA2`).
- **The sticks** sit turned in the case: left x is ANI14 and left y ANI15, right x ANI12 and right y ANI13, and the
  voltage of ANI14 and ANI13 falls as the stick goes right or down. The chip's program turns them back: its answer is
  left x and y, right x and y, 0 left or up. It converts them only after command `0x0180` with a mode, and says `0x80`
  until then. It widens each axis's range as the stick goes further. The range to begin with is the
  factory's calibration at `0xF70` of the NVS: least and most of the four axes, 16 bits each, answered by `0x0182`.
  With none, both are `0x8000`, and a stick that was only pushed right reads as fully left when it is let go.
- **Start with the button held**, at 8 MHz: board power on at 2190 ms, link open at 2215 ms, P1.7 at
  2237 ms. A cold reset (command `0x0801`) pulls P1.7 low for 15 ms and leaves the link and the board
  on. Off (`0x00C0`, its argument the causes that may not wake it) closes the link, leaves P1.7 low
  and takes P9.5 low within half a second; then the button switches it on again. With the button up
  from the start none of these comes; it sleeps between ticks, and in 6 s runs 1.6 million instructions.
- **A PS TV** (3.74's firmware for board `0x00703030`) listens to the button from between 0.5 and 1 s on and goes on when it is
  let go: board power on 12 ms later, P1.7 92 ms after that. Held down it never does. 14 s down switches it off, as on a handheld.
- **After a cold reset** it keeps the SoC's request (INTP5) masked, counted from P1.7 rising: 35 ms on a handheld, 84 ms on a PS TV, both with
  3.74. A request that comes before is lost: unmasking clears it.
- **The watchdog** (`K0rWatchdog`, `src/hw/syscon/k0r_watchdog.h`) has a clock of its own and runs out if the program does not write
  `0xAC` to `WDTE` in time. The first option byte of the chip's flash sets it: off on a kit's board (`0x6E`), on with the longest time on those of the
  shops' consoles (`0x7F`: 2^20 counts, 4.4 s, also while the chip sleeps). Anything else written there is a reset at once.
  What happens after the reset is not modelled: the run stops and says why. The maker promises a clock of 216 to 264 kHz
  ([78K0R/KE3 manual](https://www.manualslib.com/manual/3281739/Nec-78k0r-Ke3.html?page=290), the chapters on the watchdog and the option bytes);
  here it is 240 (`docs/STANDINS.md`, 413). Tested by `k0r_watchdog_*` and `ernie_watchdog`.
- **Sleep** is `0x00C0` as well, with 1 or `0x11` in front: [board-power.md](board-power.md#sleep). Asleep, the
  emulator can write its whole state to a file: [between two runs](board-power.md#between-two-runs).

### The flash library

The firmware calls `0xEFFF8` in the mask ROM with the command in register C of bank 3 and gets the
status in B. A mailbox at `0xF0800` holds the address (3 bytes), the count, and the address of the
data in RAM. `FLPMC` has to be `0x1D`; it takes a value only after `0xA5` in `PFCMD`, as value,
complement, value.

| Command | Does | Status |
|---|---|---|
| 0, 2 | start | 0 |
| 3 | erases a block | 0 |
| 6 | verifies a block | 0 |
| 8 | blank check | 0, or `0x1B` |
| `0x17` | writes up to 64 words of 4 bytes | 0 |

With `--device-times` the calls take what NEC's application note U19484EE2V0AN00 gives as the shortest time
of the functions around them (table 7-17; 7-18 with FSEL of OSMC clear), at the firmware's 8 MHz:

| Command | Clocks and time | At 8 MHz | An interrupt waits at most |
|---|---|---|---|
| 3 | 39758 + 8068 us | 13.0 ms | 19240 clocks + 80 us |
| 6 | 71833 + 1244 us | 10.2 ms | 1397 + 30 us |
| 8 | 33892 + 17 us | 4.3 ms | 1272 + 27 us |
| `0x17` | 6921 + 388 a word, 26 us + 29 a word | 1.3 ms for 8 words | 1506 + 57 us |

700 clocks are taken off, which the function's own instructions around the call need: those are in the firmware and run
anyway. The longest times, after many tries, are 25 times those of an erase. The firmware lets interrupts in while
it writes, and what it has written in the end is the same with and without these times (`ernie_real_flash_times`).

### The NVS journal

16 blocks from `0x3C000`. The NVS is 124 records of 32 bytes: `nvs.bin`'s `0xB60` bytes, then `0x420` more.

| Blocks | Contents |
|---|---|
| 0-3, data | `0x55555500` (block 0) or `0x55555555`, a word of ones, 31 records, and 2 at `+0x3E8` |
| 4-7 | erased |
| 8-15, changes | `0xAAAAAAAA`, a word of ones, 25 entries of 40 bytes: record number, `FFFF`, 32 bytes, `0xFF00FFFF` once written. The last one counts |

With an erased area the firmware makes the same 16 blocks itself. At a first start it writes its own 64 bytes
at `0xF40` in 28 records; at a second start it writes nothing.

### The kept RAM

At `0xFD900`: `0xA55A`, a checksum (`0xFFFF` less the sum of the `0xFC` bytes from 4), the cause of the last
reset, clock and alarm, and the scratchpad from `0x0E`.

The clock is only kept if the cause says that the chip was reset, not switched on. The firmware then takes itself for
one that is off but running: a button that is down from the start does nothing, nor one that goes down in the first
0.8 s; later (0.9 s) it switches the console on. So the board presses it after 1.2 s when it is given a clock.

## In the machine

The syscon runs alone from its power-on until 100 ms after P1.7 rises, 2.34 s; that moment is 0 on the machine's clock.
After that it is brought up to a processor's time before that processor's slice and before its request line changes, so
no slice length changes what anybody sees (`VitaMachine::run_syscon`). SPI 0 gives and takes the bytes, GPIO 0 pin 3 is
the request and pin 4 the inverted P5.7. Its instructions do not count towards `--max-instructions`, and its register
accesses are not in the trace. What it writes to its NVS is lost at the end of the run.

## What is around it

- **A/D converter**, `K0rAdc`: 10 bits, 264 clocks for each conversion (342 with `--device-times`), then interrupt vector
  `0x34`, over and over. Channel 11 is the multi connector, and the sticks are four more
  (`docs/STANDINS.md`, 104). A channel with nothing on it stops the run.
- **Multiplier and divider**, `K0rMultiplier`: at once, a division then requests vector `0x5E` (105).
- **Serial channel 2**, `K0rSerial`: the touch panels ([touch.md](touch.md)).

## The link

The syscon clocks the link. The SoC raises P1.6 (INTP5) to ask for a frame and lowers it afterwards; P5.7 is low
during the frame and rises at its end. A byte takes 4 us, low bit first, and goes both ways at once.

A plain frame: 2 bytes each way (the syscon sends its status, the SoC the command), then the syscon works
the answer out and the rest passes by DMA. So the answer is in the same frame as the question. A command
with bit 7 of its low byte set is handed to a task: the frame answers `0x80` or `0x81`, "not yet", and the SoC sends the same
command again until the result is below `0x80`.

`K0rHostLink` (`src/hw/syscon/k0r_host_link.h`) has serial channel 0 of unit 0 and the two DMA channels. DMA channel 0
stores what comes, channel 1 sends; the end of each byte moves one more. Only the settings the firmware uses are
modelled. SDR00's values are never shown.

Result codes seen: `0x00` done, `0x14` a sealed request out of order, `0x3F` no such command, `0x80`-`0x82` not
yet. Before the handshake with keyset `0xB` only a short list of commands is
open. An NVS read before it closes the link: P5.6 falls after 7 ms, P1.7 after 15 ms, and P9.5 stays high. A frame
holds `0x20` bytes until command `0x0080` with `12 00` makes it `0x80`, too short for a handshake.

## Packets

Request: 2-byte command, length byte, payload, checksum. Response: 2-byte status,
length, a flags byte, payload, checksum, and one more byte of unknown meaning. The
checksum is the bitwise NOT of the sum of every byte before it, command and length
included.

A request is often sent again, and responses with flags `0x80` and an empty payload
come back before the real answer: the SoC polls (command 0) until the answer is ready.

## Commands seen during boot, in order

| Command | Name | Request | Response |
|---|---|---|---|
| 0x0001 | get Ernie version | | 4 bytes, e.g. `0x0100060D` |
| 0x0005 | get hardware info | | 4 bytes (see `../boot/kbl-param.md`) |
| 0x0002 | get timestamp | | 12 ASCII digits, the firmware build date |
| 0x0080 | unknown | `12 00` on 3.60 | none |
| 0x0010 | get wakeup factor | | 2 bytes: `14 FF` cold boot, `80 FF` resume |
| 0x00A0 | handshake, keyset 11 | 0x28 bytes | 0x28 bytes; two rounds (steps 0-3) |
| 0x088E | control voltage | `01 22` | none |
| 0x1082 | NVS read | offset (2), length (1) | the bytes. Boot reads 0x480 ×8 and, on a cold boot, 0x4A0 ×1 |
| 0x1100 | get downloader version | | 4 bytes |
| 0x00D0 | handshake, keyset 15 | 0x28 bytes | 0x28 bytes; three rounds (steps 0-5). Cold boot only |
| 0x00D2 | SNVS read/write | 0x10 encrypted bytes | 0x30 encrypted bytes; used twice at boot |
| 0x0090 | read scratchpad | offset (2), length (1) | the bytes. Boot reads 0x0C ×4 |
| 0x0800 | unknown (USB state) | | 2 bytes, e.g. `40 00` |
| 0x0100 | get controls info | | 4 bytes |
| 0x0003 | get sleep factor | | 4 bytes |
| 0x0006 | get hardware info 2 | | empty on a fat console |
| 0x088E | control voltage | `02 29` | none; the last command before the kernel starts |

The kernel's own driver then repeats 1, 2 and 0x80 and goes on with 4 and 0x103.
Other commands: 0x0091 writes the scratchpad; 0x00C0 is sent on second_loader's
failure path; 0x0888 is sent in manufacturing mode to bring up the game-card SD.

## Scratchpad (0x100 bytes, kept across suspend)

| Offset | Size | Contents |
|---|---|---|
| 0x00 | 8 | unknown |
| 0x08 | 4 | power-on time |
| 0x0C | 4 | physical address of the resume context (retail) |
| 0x10 | 5 | current tick, microseconds since year 1 divided by 2^19 |
| 0x18 | 5 | secure tick (retail) |
| 0x1D | 5 | network tick |
| 0x22 | 5 | tool secure tick (devkit) |
| 0x27 | 5 | aux tick |
| 0x2C | 5 | debug network tick |
| 0xE0 | 0x20 | CP DIP switches, on a devkit with a CP |

## NVS

Storage in Ernie's data flash, read in 0x20-byte sectors. 0xB60 bytes are reachable
from the SoC on 3.60.

| Offset | Size | Contents |
|---|---|---|
| 0x000 | 0x400 | SNVS (below) |
| 0x400 | 0x80 | QAF token |
| 0x480 | 1 | QAF token flag: 1 not set, 0 set |
| 0x481 | 1 | extra UART flag |
| 0x483 | 1 | safe mode flags; `0xFF` normal |
| 0x484 | 1 | factory diagnostic result |
| 0x486 | 1 | bit 0 clear: `ux0` is a partition of the eMMC, not a card in the slot (`vitaemu-fw console card`) |
| 0x487 | 1 | unknown, read by second_loader |
| 0x4A0 | 1 | update mode; `0xFF` none |
| 0x4A4 | 4 | system language |
| 0x4C4 | 1 | unknown, 0 by default |
| 0x4E0 | 0x20 | KibanID, a 22-character serial |
| 0x500 | 1 | wlan/bt flag |
| 0x520 | 0x80 | activation area; first 0x20: magic `act\n`, issue number, end date, start date, 16-byte CMAC |
| 0x5A0 | 0x100 | QAF token RSA signature (1.80 and later) |
| 0x760 | 0x400 | reserved for test and tool consoles |

Unlisted ranges are unused and read `0xFF`.

## Secure packets

Commands 0xA0 and 0xD0 carry a 0x28-byte packet: byte 0 `0x30`, byte 1 the step,
byte 2 zero, byte 3 the keyset, a 4-byte word, then 0x20 bytes of data, encrypted with
AES-128-ECB under a per-step key from step 2 on.

Handshake (keyset 15 for 0xD0, 11 for 0xA0):

| Step | Direction | Content |
|---|---|---|
| 0 | to Ernie | header `30 00 00 KS`, zeros |
| 1 | from Ernie | header `30 01 00 KS`, an 8-byte Ernie challenge |
| 2 | to Ernie | header `30 02 00 KS 01 00 00 00`; encrypted with the step 2 key: 8 random bytes (the Cmep challenge), the Ernie challenge, a 16-byte passphrase |
| 3 | from Ernie | header `30 03 00 KS`; under the step 3 key: the Ernie challenge, the Cmep challenge, 16 zero bytes |
| (0xD0 only) | | session key = AES-128-ECB of that 16-byte challenge pair under a master key; stored in Cmep slot 0x511 |
| 4 | to Ernie | header `30 04 00 KS`; a second passphrase under the session key |
| 5 | from Ernie | header `30 05 00 KS`; the same passphrase under the session key |

After 0xD0, slot 0x512 is set to a random 32-bit counter. Command 0xA0 stops after
step 3 and registers nothing; it brackets the decryption of ConsoleId and OpenPSID.

Command 0xD2 packets are AES-128-ECB under the session key: a 4-byte command, the
4-byte counter (plus one per packet), 6 zero bytes, optional data, and a 2-byte
checksum, which is the negated sum of the bytes before it. The two boot requests have
command bytes `00 00 20 00` (management data) and `20 00 20 00` (version sector); the
reply repeats the header and counter and carries 0x20 bytes of sector data.

Keysets: 0 enter SD boot mode; 1 unlock T2; 4, 6 and 12 jig; 11 hello (second_loader);
14 SNVS and jig, unlock T8; 15 boot and syscon-update handshake.

## SNVS

Sectors of 0x20 bytes, AES-XTS encrypted with Cmep slots 0x502 (tweak), 0x503 (key)
and 0x504 (CMAC key). second_loader derives those by AES-256-CBC encryption of a seed
under slot 0x216. Consoles whose minimum firmware is below 0.996 use fixed keys.

| Sector | Count | Contents |
|---|---|---|
| 0 | 1 | management data: magic, version, status (bit 0 manufacturing mode, bit 1 SD mode), flags (bit 0 clear: SNVS initialised; bit 1 clear: QAF initialised), 16-byte CMAC |
| 1 | 1 | versions: SLB2 bank 0, SLB2 bank 1, os0 bank 0, os0 bank 1 |
| 2 | 1 | processor versions: system software, syscon, unknown, CP |
| 3 | 2 | flags |
| 5 | 1 | SHA-256 of the active SLB2 |
| 6 | 1 | SHA-256 of the inactive SLB2 |
| 7 | 3 | unknown |
| 0xA | 1 | battery hardware and firmware info |
| 0xB | 0xA | unknown, filled with `0xDEADBEEF` |
| 0x15 | 1 | QA flag version: 0x10 bytes and a 16-byte AES-256-CMAC; `0xFF` and unencrypted when not flagged |
| 0x16 | 0xA | unknown, `0xFF` |

At boot second_loader reads sector 0 into slot 0x50B (8 bytes), then sector 1: the
two versions selected from the master block must equal the loader's own version
unless they are `0xDEADBEEF` or bit 1 of byte 4 of the management data is set. They
are then written to slots 0x50E and 0x518.

## Config storage

A second store, written by sending scripts and visible only through its effect on the
hardware info (IDU and show modes). A script is a run of blocks, each a length byte, a
flag byte and data, ending with a SHA-1 over the blocks before it.

## Version examples

Devkit on 3.60-3.68 reports syscon version 1.0.3.6; on 1.69, 0.9.2.4. second_loader
needs at least `0x80300`.

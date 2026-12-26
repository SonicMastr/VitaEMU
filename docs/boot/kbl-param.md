# KBL Param

Source: the henkaku wiki page "KBL Param", supplied by the user on 2026-12-21,
condensed. The long tables of which kernel module tests which flag are left on the
wiki; what is here is what the loaders and the emulated devices have to produce.

A 0x100- or 0x200-byte block second_loader writes at `0x1F000100` (ARM address 0x100
in the scratch buffer), read by both kernel boot loaders and the kernel.

## Layout

| Offset | Size | Field | Source |
|---|---|---|---|
| 0x00 | 2 | version, 1 | |
| 0x02 | 2 | size of the block | |
| 0x04 | 4 | current firmware version | |
| 0x08 | 4 | minimum firmware version | SMI leaf |
| 0x0C | 4 | unknown | |
| 0x10 | 4 | used for kit activation: below 0x20 the kit counts as activated; below 0x30 no default bus error handler | |
| 0x20 | 0x10 | QA flags | |
| 0x30 | 0x10 | boot flags | Ernie NVS |
| 0x40 | 0x20 | DIP switches | CP and Ernie scratchpad |
| 0x60 | 4 | DRAM base, `0x40000000` | |
| 0x64 | 4 | DRAM size, which second_loader measures from the memory part ([ddrc.md](../hardware/ddrc.md)): `0x40000000` on the emulated console, a development kit; `0x20000000` with half the memory | |
| 0x6C | 4 | boot type indicator 1 | |
| 0x70 | 0x10 | OpenPSID | idstorage |
| 0x80 | 8 | `secure_kernel.enp` address and size (optional) | |
| 0x88 | 8 | `context_auth_sm.self` address and size | |
| 0x90 | 8 | `kprx_auth_sm.self` address and size | |
| 0x98 | 8 | `prog_rvk.srvk` address and size | |
| 0xA0 | 8 | PsCode | idstorage |
| 0xA8 | 4 | stack check guard, random | |
| 0xAC | 4 | unknown, random | |
| 0xB0 | 0x10 | session ID | |
| 0xC0 | 4 | sleep factor | syscon command 3 |
| 0xC4 | 4 | wakeup factor | syscon command 0x10 |
| 0xC8 | 4 | USB state | syscon command 0x800 |
| 0xCC | 4 | boot controls info | syscon command 0x100 |
| 0xD0 | 4 | resume context address | scratchpad offset 0xC |
| 0xD4 | 4 | hardware info | syscon command 5 |
| 0xD8 | 4 | power info | |
| 0xE0 | 4 | 0 on resume | |
| 0xE8 | 0x10 | hardware info 2 | syscon command 6 |
| 0xF8 | 4 | boot loader revision | |
| 0xFC | 4 | magic `0xCBAC03AA` | |
| 0x100 | 0x20 | encrypted coredump session key (2.12 and later) | |

## Boot flags (3.60)

Byte 0 from NVS 0x4A0, byte 1 from 0x481, byte 2 zero, byte 3 from 0x483, byte 4 from
0x487, byte 5 from 0x486, the rest zero. A normal console: `FF FF 00 FF FF FF 00 ...`.

## DIP switches

Eight 32-bit words. Switch `n` is bit `n & 31` of word `n >> 5`.

Where second_loader gets them (psp2 `security/second_loader`: `boot.c`, `qaf.c`,
`kbl_param.c`):

- When the board byte of the hardware info (syscon command 5, bits 16-23) is one of
  `0x10`, `0x31`, `0x41`, `0x51`, `0x60`, `0x70`, `0x72`, `0x80`, `0x82`, `0x90` (the
  syscon model answers `0x41`), the 3.65 TOOL loader reads 32 bytes of the syscon's
  scratchpad at offset `0xE0` with one command `0x90`, straight into the eight words. The Cmep is little-endian, so word
  `w` is the four bytes at `0xE0 + 4 * w`, least significant first, and switch `n` is
  bit `n & 7` of the scratchpad byte at `0xE0 + (n >> 3)`. On any other board, or when
  the read fails, all eight words are zero.
- The words are copied whole into the block at `+0x40`. Nothing is taken from
  anywhere else, and that goes for words 0-2 as well: the CP's timestamp, version and
  board ID are there only because something outside second_loader put them in the
  scratchpad.
- Word 3 is then replaced with a number from the random number generator, on every
  cold boot. The one exception: a development board with switch 214 on and QA flag
  0xE:1 set keeps the word it read. On resume the word is the one the cold boot left.
- second_loader itself tests switches 159 and 129 (neither on: its debug UART is
  turned off), 240 and 241 (QA flags, below) and 214.

In the emulator a console's switches are bits of its `scratchpad.bin`, at those
places: `Console::set_dip_switch`, `vitaemu-fw console new --dip <n>`. Switches 96-127
are refused, because what is put there is not what the boot loaders see. Words 0-2 are
what the communication processor says: `vitaemu run` puts them there as the console is
switched on (`Console::give_cp_words`), and the tool refuses switches 0-95.

| Word | Switches | Contents |
|---|---|---|
| 0 | 0-31 | CP timestamp |
| 1 | 32-63 | CP version (low half, e.g. `0x1301` on a PDEL-1000) and CP board ID (high half: 3 on DEM-3000H, 4 on PDEL-1000); zero without a CP |
| 2 | 64-95 | CP timestamp again |
| 3 | 96-127 | ASLR seed, randomised by second_loader each boot |
| 4 | 128-159 | SDK flags |
| 5 | 160-191 | shell flags |
| 6 | 192-223 | debug control flags |
| 7 | 224-255 | system control flags |

Switches that matter early:

| Switch | Meaning |
|---|---|
| 128 | memory size: 1 console size, 0 development tool size |
| 129 | release check mode console |
| 152 | PS TV emulation |
| 159 | 1 development mode, 0 release mode |
| 196 | kernel and NSKBL logging on UART0 |
| 197 | kernel and NSKBL logging on UART1 |
| 203 | stop SKBL from reconfiguring switches |
| 204, 205 | default debug level 1, 2 |
| 206, 212 | among those SKBL sets and clears with development mode (below) |
| 210 | devkit 512 MiB DRAM budget |
| 214 | disable ASLR |
| 222, 223 | KBL memory test of the scratch buffer, of secure DRAM |
| 225 | L2 cache off |
| 228 | hardware breakpoints |
| 232, 240, 241 | QA-flag control in second_loader: 240 disables QA flags, 241 disables QA flags 0xD:1 and 0xE:1 |
| 253 | some NSKBL console logging |

Example words 6 and 7: `0x001453E7`, `0x20000010` (development mode); `0x00080002`,
`0x20000000` (release mode).

On test and tool units with CP version and board ID both zero, SKBL forces on
switches 128, 159, 192, 193, 194, 197, 198, 199, 200, 201, 204, 210, 228 and 253,
from a 0x20-byte buffer at physical 0x80 (`0x1F000080`). (psp2's SKBL `boot.c`: the
test is product code `& 0xFEFF == 1` and word 1 zero, and the defaults are ORed into
whatever the words hold.) A generated console has product code `0x0101`, but its CP has
spoken by then, so this no longer applies to it. That is SKBL's first step. In a second, on every such unit
whatever word 1 holds, unless switch 203 is on: with switch 159 on it turns on 192-194, 197-201, 204, 206, 212 and 228,
and 210 with this memory size; with 159 off it turns them all off; 253 goes on in both cases. So the debug channel over
SDIO (193, 194; [debug-sdio.md](../hardware/debug-sdio.md)) belongs to development mode, not to the absence of a CP, and
the console as generated uses it: 128 and 159 are the switches a CP is shipped with, and the second step makes of them
all that the first would have, but for 206 and 212, which it adds in both cases. A console made with `--release` has 159
off and does not use the channel. On the generated console the 3.65 SKBL prints its banner on UART 1 whether or not
switch 197 was set with `--dip`; in release mode it prints nothing (second_loader still sends its one warning line,
before it reads the switches). So who gives 203 in development mode must give 210 as well: without that memory budget the
3.65 kernel panics after `SceKernelModulemgr`, and the console starts again and again. Consoles made with `--dip 32`, before there was `--release`, are in release mode too.

## QA flags

Sixteen bytes; flag "byte B, mask M". Those the loaders test:

| Flag | Effect |
|---|---|
| 0xD:1 | kernel debug: Cmep debug in secure_kernel; lower NSKBL log level |
| 0xD:2 | system debug: secure_kernel accepts user SELFs from host0 |
| 0xE:1 | module debug: second_loader may skip the ASLR seed; kernel modules from host0 |
| 0xF:1 | secure_kernel allows a SELF attribute; QA updates |
| 0xF:2 | force update |
| 0xB:0x10 | fSELF platform requirement bypass in secure_kernel |

Token templates: none, all zero; QA team mini (devkits)
`01 00 00 00 00 00 0D 04 64 00 00 00 04 00 00 03`; QA team full
`11 00 00 00 00 00 0F 04 64 00 00 00 04 00 00 03`; system development (internal)
`33 00 00 00 00 00 07 05 73 01 00 01 06 03 03 01`.

Installing QA flags takes: the token at NVS 0x400, its signature at NVS 0x5A0 (1.80 and
later), the version in SNVS sector 0x15, switches 240 and 241 clear, NVS 0x480 set, and
the QAF bit in the SNVS management sector. `vitaemu-fw console import` takes all of it from a backup of
a kit that has them.

## Boot type indicator 1

`0x1` external boot (never set by a release loader); `0x2` SKBL loaded from the game
card SD; `0x4` manufacturing mode; `0x40` special media type; `0x10000` jig handshake
passed, skips version checks; `0x20000` resume, no boot logo; `0x40000` manufacturing
mode with the game card SD initialised; `0x80000` SD mode.

## Values from the syscon

- **Wakeup factor** (2 bytes): mask `0x7F` reason, `0x80` resume, `0xFF00` unknown.
  `0x04` reboot, `0x14` power button, `0x16` charge cable, `0x17` restart after a
  crash, `0x0F` USB wakeup. The boot trace shows `14 FF` for a cold boot.
- **Sleep factor:** `0x10` seen at a normal boot.
- **Power info:** bit 2 power button pressed, bit 3 AC connected.
- **Hardware info:** byte 0 feature bits (`0x01` SD reader, `0x02` 3G, `0x08`
  micro-USB, `0x10` memory card emulation, `0x20` has hardware info 2, `0x40` show
  mode, `0x80` IDU mode); byte 1 board minor version; byte 2 board: `0x31` IRT-001,
  `0x40` IRS-002, `0x41` IRT-002, `0x60` IRS-1001, `0x70`/`0x72` DOL-1001/1002,
  `0x80`/`0x82` USS-1001/1002. Examples: `0x00416000` PDEL-1000 devkit, `0x00406000`
  PCH-1000, `0x00805038` PCH-2000, `0x00703030` PS TV.
- **Hardware info 2** (2.10 and later): 0 on a fat console, 7 or `0x247` on slim. Bits 0 and 3
  choose the LCD driver ([display.md](../hardware/display.md#oled-or-lcd)), bit 6 says which audio codec.

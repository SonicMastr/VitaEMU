# SD host controller (SDIF 0) and the eMMC card

Sources: psp2 `security/second_loader/sdif_emmc.c`, read as specification; the SD Host
Controller and JEDEC eMMC specifications for the register and command meanings.

## Host controller, `0xE0B00000`

The Cmep and the ARM see the same controller at the same address. Its ADMA2 transfers go
through the Cmep's bus whoever starts them, so a descriptor that points at memory only
the ARM has (`0x80000000`, `0x1C000000`) stops the run before a byte is written.

The ARM has two more controllers of the kind, `0xE0C00000` (`sdif1`) and `0xE0C10000`
(`sdif2`), with nothing in them (`docs/STANDINS.md`, 79). The present state of an empty
one reads `0x00020000`, and every command ends in a command time-out.

Only what the boot loaders and the kernel drive is modelled. Any other offset, or a listed offset at
another width, stops the run.

| Offset | Width | Behaviour |
|---|---|---|
| `0x04`, `0x06` | 16 | block size (low 12 bits used), block count |
| `0x08` | 32 | argument |
| `0x0C` | 16 | transfer mode: bit 0 DMA, bit 1 block count used, bit 4 read |
| `0x0E` | 16 | command: index in bits 13:8, response type in 1:0, bit 5 data follows. Writing it runs the command at once; the data take their time (below). It reads as what was written last |
| `0x10`-`0x1C` | 32 | response. A long response sits eight bits down, without its checksum byte |
| `0x20` | 8/16/32 | PIO data; reading with nothing waiting, or writing what nobody asked for, is a fault. Never shown in traces (`<masked>`): it carries sector contents |
| `0x24` | 32 | present state: bit 17 stable, bits 16 and 18 card present, bit 11 PIO data waiting, bit 10 PIO data wanted. While data are on their way bits 1 and 2, and 9 (from the card) or 8 (to it) |
| `0x28`, `0x29`, `0x2E` | 8 | host control, power, timeout: stored |
| `0x2C` | 16 | clock: stored; bit 1 (stable) follows bit 0 |
| `0x2F` | 8 | reset: bit 0 clears every register, bits 1 and 2 drop pending data; reads 0 |
| `0x30`, `0x32` | 16 | normal and error status; writing a one clears a bit. `0x30` bit 15 reads as "any error" |
| `0x34`-`0x3A` | 16 | status and signal enables. A status bit appears only if the first allows it, and raises the interrupt (220, 221 and 222 for the three controllers) if the second does too |
| `0x58` | 32 | ADMA2 table address |
| `0xFC` | 16 | bit 0: this controller interrupts |
| `0x00`, `0x40`, `0x48` | 32 | read 0, as do `0x3C`, `0x50`, `0x52`, `0x80` (16) and `0x2A`, `0x2B`, `0x54` (8). A kit's driver prints all of these when nobody answers a command, and uses none ([430](../STANDINS.md)) |

Status raised by a command: bit 0 always; bit 1 as well for a response with busy and
for a finished DMA read; bit 5 when a PIO block waits, then bit 1 once the last byte
is read. Data for the card by PIO set bit 4 for every block. A command nobody answers sets error bit 0.

ADMA2: 8-byte descriptors (attribute, 16-bit length with 0 meaning 0x10000, 32-bit
address). Attribute must be valid with "transfer"; bit 1 ends the table. The whole
table is checked (every target must be RAM, the table must cover the data) before a
byte is moved, either way. SDMA and links are not modelled and stop.

## Time

A command without data completes at once. With `--device-times` it takes the clocks of its 48 bits and of its answer's 48 or 136,
and 8 between the two (assumed: 2 to 64 are allowed); one that nobody answers is given up after 64. At the 400 kHz at which a card
starts that is a quarter of a millisecond. The answer and its status are there then, and data begin behind it. With data, "transfer complete" (or "buffer read ready" for PIO) comes
when the data are over: for a read, the card's access time and then the longer of the card's reading and the
bus. The kernel runs the bus at 48 MHz with 8 lines, so for the eMMC it is the card. The base clock is 48 MHz
and the card's is that over twice the divider, as measured on a console (`Research/wiki/sdif-registers.wiki`). A
block is its bits over 1, 4 or 8 lines and 18 clocks more. The card's own figures come from reads timed on a
development kit (`docs/STANDINS.md`, 358).

A write takes the time of the bus and no more, which is far too little: nobody has timed one here. With `--device-times`
the card takes 12 MB a second for what is written, if that is longer than the bus, as the data sheet of a later card of the same maker and size
says (`docs/STANDINS.md`, 359).

It matters: with storage that took no time the shell started before the boot logo had faded in, and every
application was black ([display.md](display.md)). The Cmep's machine by itself has no clock, and there all is done at once.

## Card

Commands: 0, 1, 2, 3, 6, 7, 8, 9, 12, 13, 16, 17, 18 and 25 (after 23), 23, 24, 30, in the states the
eMMC standard allows. CMD5, CMD8 and CMD55 in the idle state get no answer, and the
controller reports a time-out: with them the non-secure kernel boot loader asks for an
SDIO or SD card before it tries an MMC one. Anything else, a command in the wrong state, a read past the
end, a block length other than 512, a CMD6 that is not a write of byte 175 (erase group
size), 183 (bus width) or 185 (timing): a stop naming the command.

- OCR `0xC0FF8080`: powered up on the first CMD1, sector addressing.
- CID: a made-up card ("VEMMC0").
- CSD: structure 3, version 4, 512-byte blocks, capacity field saturated.
- EXT_CSD: sector count at 212-215 from the storage's size, revision 5, card type 3
  (26 and 52 MHz); bytes 175, 183 and 185 hold what CMD6 last wrote;
  bytes 221 and 224 say how large its groups are (`docs/STANDINS.md`, 97).
- CMD30 says that no group is protected.
- The status word reports "ready for data" and the state the command found the card in.

The card reads from the installed storage. What is written stays in memory and is lost at the
end of the run: the image file never changes. Whether the real console's eMMC
contents pass through the crypto engine at `0xE0070000` is still open
(`docs/STANDINS.md`, 9 and 31).

## The game card slot

`0xE0C00000` is the slot's controller. It is empty here, and stays empty: 3.65 takes an ordinary SD card in it
only on a console in manufacturing mode. Read in the real 3.65 modules, development kit build; what is
marked (psp2) comes from there or the wiki alone and was not checked:

- **Two flags.** Byte 8 of the management data (SNVS sector 0, [snvs.md](../boot/snvs.md)): bit 0 is
  manufacturing mode, bit 1 is "SD mode". second_loader turns them into bits `0x4` (psp2) and `0x80000` of the first
  boot type indicator in the KBL parameters. With bit 0 it also starts the slot (syscon command `0x888`) and
  sets `0x40000` (psp2). Bit 1 changes only that one bit of the parameters (`second_loader_sd_mode_is_one_bit`).
- **Who asks for SD mode.** Two of the modules in the firmware's file systems. `sdif` chooses another setting for
  the pads of this slot. `exfatfs` mounts the card as `sd0:` (mount 0x100) in place of `gro0:` and `grw0:`, but it
  asks only after it has found manufacturing mode on.
- **Who takes the card.** `sdstor`, when it powers the slot, tries the card as an MMC, which is a game card, and has it
  authenticated. If it is none, it goes on to the SD identification only in manufacturing mode, or if a
  function of `sysmem` (NID `0xF804F761`) says that the console has an SD card there. In 3.65 this function is
  "return 0". Otherwise the slot is switched off again, whatever SD mode says.
- **Who sets the flags.** `pm_sm` sets bit 0, after an authentication (psp2), and clears either. It has no way to set bit 1.

So SD mode by itself gives no SD card. Manufacturing mode is no setting of the slot: ten more modules of the kernel
ask for it (module loading, the module lists at boot, updates, the registry, power, mounts, the debugger's), and
modules of the secure side do too (psp2). This project does not switch it on.

# The memory card slot: its controller (MSIF), an ordinary Memory Stick, a Vita memory card and an SD card

Sources: `msif.elf`, `sdstor.elf`, `lowio.elf` and `syscon.elf` of 3.65, read as specification; psp2
`sys/internal/driver/src/msif` and the wiki's pages on MSIF for names and for what consoles showed,
each checked against the module; for the stick what is public about Memory Stick PRO, such as the
Linux drivers for its readers.

## What the firmware does with an ordinary stick: it refuses it

The driver (`SceMsif`) finds any Memory Stick PRO, sets it to four lines and reads its attributes
(command `0x24`). Then, before it looks at a single sector of the file system, it asks for the proof
that a Vita memory card has, with command `0x48`. The commands `0x48` to `0x4B` are not among those
of an ordinary stick, which answers "command refused". The driver gives up, the storage manager
(`SceSdstor`) takes the slot's supply away, and there is no `ux0:` from it. There is no other way
through the driver for a stick without the proof: the code for sticks with FAT comes after it.

A Vita memory card proves itself with a certificate signed by Sony. There is none here, and nothing
passes that check without one. Only `--sd-card` leaves it out, below.

`vitaemu run --memory-stick <file>` puts such a stick in the slot. It is off by default. With
`--input`, `<ms> memory stick in` and `out` move it. The file is only read. It has 32 sectors or
more, in whole blocks (32 sectors up to 63,488 blocks, then 64, and so on), up to 32 GB.

What the 3.65 kernel does, in the test `kernel_refuses_memory_stick` and in runs:

| When | What it does |
|---|---|
| in the slot at the start | supply on, `0x24`, `0x48`, supply off, once. The start goes on to the shell as ever |
| put in while it runs | the same |
| taken out after that | nothing more |
| in, and out after 50 ms | the same as in; it does not wait for a stick that is gone |

The very first packet after each supply looks like an error in a trace: it is over in time, but the
driver's interrupt handler ignores the controller until its start is done, so the driver waits
in vain, notes an error, and goes on. This is the driver's own way with any card.

## What the firmware does with a Vita memory card

`--memory-card <file>`, with `--memory-stick` for what is on it, puts such a card in the slot. The
file is what was read from a real card: its media id (16 bytes), parameters (7) and capacity (1, the
exponent of 2), as the card itself sends them, then its certificate (512 bytes) if there is one. The
card and every console share a secret. It is read from `os0:sm/rmauth_sm.self` on the console's own
storage when the run begins; it is not in VitaEMU, and no trace shows it or the key made from it.

| Command | What passes |
|---|---|
| `0x48` | to the card: 8 random bytes, a generation |
| `0x49` | from it: id, parameters, capacity, 8 random bytes of its own, and a MAC over all of that |
| `0x4A` | to the card: the console's own MAC. It comes only if the card's was right |
| `0x20`, twice | the partition table, and the first sector of the exFAT volume |
| `0x4B` | from the card: the certificate, an ECDSA signature (P-224) of its media id |

Both MACs are CMACs with triple DES. The key is made from the media id by `rmauth_sm` on the Cmep,
which copies it straight into slot 28 of DMA controller 5's keys.

There are two kinds of stick to the driver. It asks only the extended kind (attribute `0x13` or
`0x14`, class 3, sizes of 32 bits) for the certificate, and only if its capacity is not 0; an ordinary
one that passed the MAC would get by without. So a card here is always the extended kind, with a
capacity that fits its file, and one without a certificate is turned away at `0x4B`.

In the test `kernel_memory_card_authenticates` the 3.65 kernel goes through all of the table and then
takes the supply away, as there is no certificate. In a run it tries several times more; an ordinary
stick it tries once. What it does after a certificate that is right has not been seen: that needs a
real card's. The card can be written to: the two programs with which the 3.65 driver writes, one for
each width of the bus, run on the model as they are in the firmware (`msif_driver_writes`).

## An SD card instead

`--sd-card <file>` makes this controller take an ordinary SD card in place of Sony's. It is optional, and
without it nothing in this section happens. Two things make it work:

- **The card.** The controller is given the SD card's sectors as a card of the extended kind, whose sizes have
  32 bits: whole blocks of 16 KB, less than 2 TB. It refuses `0x48` to `0x4B` like any card without Sony's proof.
- **The driver.** One function sends `0x48` to `0x4A` and returns the capacity from the card's identity. Both of its
  callers, the mount and the reading of the media id, take 0 for "no certificate to ask for", and go on without `0x4B`. When
  the slot gets its supply, that function is found in DRAM by the commands it sends and made to return 0 at once.
  It is the same in 3.65 and 4.00. With another firmware nothing is changed, the run says so, and the card is refused.

What the 3.65 firmware does then, seen in runs with cards of 8, 32 and 64 GB:

| When | What it does |
|---|---|
| the card is empty, or comes from a PC | offers to format it. After that it restarts, and uses the card |
| it was formatted by a console | mounts it at once: `ux0:`, with the usual directories |
| taken out while it runs | "The memory card has been removed", and a restart, even if the card is back in the slot by then |
| the console's card in its own eMMC is on | turns that one off and restarts, and then uses this one. A console whose partitions have no rights ([kernel-start.md](../boot/kernel-start.md), step 10) keeps its own as `ux0:` |

The console formats a card from a PC for a reason: it looks for Sony's own partition table in sector 0, with a
partition for the media id (code 13, at sector `0x8000`) and the exFAT one (code 8, at `0x10000`). Beside it stands an
ordinary entry of a PC's table for the exFAT partition, so a PC should be able to read the card; that was not tried.

The kind of card does not matter once the proof is left out. In a trial build the card said that it was an ordinary
Memory Stick PRO (attribute `0x10`, class 2, 8 GB, no id), as an adapter from microSD to Memory Stick PRO Duo may do:
the 3.65 driver took it too, the console formatted it, restarted, and used it.

This is not what an SD card's own contacts would do in this slot, which has no command line for one. What they would
do on an adapter of wires alone is a model of its own, `--sd-adapter`: [sd-adapter.md](sd-adapter.md).

## An SD card that is a folder

`--sd-card <folder>` needs no image: `ux0:` is that folder of the PC (`FolderCard`, `src/storage/folder_card.h`). For the
console it is the SD card of above. Nothing in the firmware is changed for it.

- **What the console reads.** The exFAT volume is made up when the run begins, and what is in a file is read from the PC's
  file at that moment, which does not stay open: programs on the PC can replace and delete it. Left out are what macOS and
  Windows leave in folders, names that exFAT cannot have, and links that lead back.
- **What it writes** goes into the folder with `--keep-writes`, half a second after its last write, and is gone with the
  run without it. A file's new length is on the card once the program closes the file or synchronises it: until then a log
  that is being written has no length on the PC either. The PC's file gets the time that the console gave it, for a game
  may look at that in its next run: Peace Walker installed its data again each time. On Windows names are kept that its own programs do not take, as
  `nul`, or one with a dot at its end, and paths of more than 260 characters.
- **What the PC changes** while the card is in is on the card within about a second. The 3.65 firmware keeps hardly
  anything of a directory: it reads the sectors again each time it looks for a name. A program that has the file open
  goes on with what it had. The PC's additions lie in 16 GB of clusters that count as in use, so the console does not take
  them; Settings shows that much less.
- **Both at once.** A file on the PC is deleted only when the console has marked its entries as deleted, and is still
  without them half a second later. Where it writes a directory over that it had read before the PC's change, the
  change is put there again. For a file that both have written, the console's counts. Formatting the card leaves the
  folder as it is.
- `--resume` does not go with it: a sleeping system counts on where everything lies.

The tests are `folder_card_*`; one of them does 1500 rounds of changes on both sides at random.

## Around it

| What | Where |
|---|---|
| a stick is in | pervasive `0x10F40`, bit 0 |
| it went, it came | pervasive `0x10F44`, bits 0 and 1; ones written clear them. Interrupt 60 while one is set |
| reset, gate, clock | pervasive `0x10B0`, `0x20B0`, `0x30B0` |
| supply | syscon command `0x089B` with one byte, 1 or 0: the syscon sets or clears bit 15 of the power controller's register `0xAA` |
| the controller's interrupt | 61, a level |

The clock on the card's bus, from bits 0-1 and 16 of `0x30B0`:

| Bits 0-1 | bit 16 clear | set |
|---|---|---|
| 0 | 12 MHz | 18.5 MHz |
| 1 | 24 MHz | 37 MHz |
| 2 | 48 MHz | 55.5 MHz |
| 3 | 12 MHz | 12 MHz |

## Controller, `0xE0900000`

Two parts: one that moves a packet at a time, and one that runs small programs of the driver's,
so that a whole command with its data needs one interrupt. Any other offset or width stops the run,
and so do unknown bits, packets and instructions.

| Offset | Width | Behaviour |
|---|---|---|
| `0x00` | 16 | programs: bit 0 start (clears itself at the end), bit 2 done, bit 3 written: seen, which clears done. Bits 4-7 are the mode |
| `0x02` | 16 | the program's address, in words of 16 bits: where the next one is written, where it starts, where it stopped |
| `0x04` | 16 | bit 0 resets this part and clears itself; bit 2 is kept |
| `0x08` | 16/32 | how the last program ended, below |
| `0x0C`, `0xA0` | 32 | stored |
| `0x10` | 16 | a counter for programs: the sectors |
| `0x20` | 16 | a word of the program, 256 at most |
| `0x24` | 8 | the seven bytes of a long command, one after another |
| `0x28` | 16/32 | what a program found out about write protection |
| `0x30` | 16/32 | a packet: its kind in bits 12-15, its size in 0-10. Writing it begins the packet |
| `0x34` | 32 | the FIFO, two words at a time, however few bytes are left |
| `0x38` | 16/32 | status: bit 8 no answer, bit 12 the packet is over, bit 13 the stick calls, bit 14 the FIFO is ready, bits 0-7 the stick's four lines when it calls. Ones written clear bits 8-13; with bit 14 of `0x3C` a read does |
| `0x3C` | 16/32 | bit 15 reset (clears itself), bit 14 reading the status clears it, bit 13 hear the stick, bit 7 one line, not four, bits 0-2 probably how long it waits for the card to be ready (STANDINS 378). `0x20A5` after a reset |
| `0x80`, `0x90` | 4 x 32 | the two DMA channels: address, next descriptor, control, and a word that is stored. Only `0x90` is used, both ways |

A DMA control word: bits 0-15 the length in words (0 means 65,536), bit 30 a descriptor of three
words follows at "next", bit 31 valid.

### Programs

The instructions that are known; the driver's others stop the run.

| Word | What it does |
|---|---|
| `00nn` | halt with code nn (0 to 15) |
| `02nn` | wait nn times 100 us |
| `0301` | end with the code that `4700` set |
| `0308` | wait until the stick calls |
| `030B` | the same in the programs that write. What its two other bits wait for is not known; it has to be over when the stick calls, as they look at what it calls for right after |
| `24A1`, `2721`, `27A2`, `27A4`, `3421` | a packet: the stick's interrupt register; the long command; a sector by DMA into memory; one out of memory; a command with its data in the program |
| `4400`, `4700` | the next word goes to the counter, or to the end's code |
| `4600` with `62A9` | the write protection to `0x28` |
| `8460` | subtract one from the counter and compare it with the next word |
| `89rr`, `8Arr` | AND a register (`00`, `B4` the stick's answer, `B8` its lines) with the next word and compare with the one after |
| `A0`, `A1`, `A2` | go on elsewhere if equal, if not, always; the distance is in the low seven bits |

The end: `0x5000` for mode `0xE0`, `0x4200` for `0x60`, `0x4000` for others, with `0x40` and the code
after a halt; `0x4020` when a packet had no answer; `0x4000` when the driver took the start bit away.

### Time

A packet takes its bits on one or four lines, with a byte for its kind and two for the checksum, and
8 clocks. A sector by DMA takes at least 24.2 us. With 3 us between two sectors from the stick
that gives what the wiki lists for a console and a Vita card, within 2 percent:
5.7, 8.6, 11.1 and 16.6 MB a second with 12, 18.5, 24 and 37 MHz, and 18.8 with the two faster ones.

## The stick

It has registers (interrupt 1, status 2, type 4, category 6, class 7, bus `0x10`, count `0x11`, address
`0x13`), which packets reach through a window that one of them sets. The interrupt register has bit
7 done, bit 6 error, bit 5 data, bit 0 refused. On four lines it shows them there when it calls.

| Command | |
|---|---|
| `0x20` | read sectors, with their count and address from the long command or the registers |
| `0x21` | write sectors, count and address as for a read; the console sends the data, which goes to the card's file (STANDINS 373) |
| `0x24` | read attributes: one entry, the system information, with class 2 (PRO), its size and nothing about a maker |
| `0x25` | stop |
| `0x48`-`0x4B` | refused; a Vita memory card answers them (above) |
| `0x11` | sleep: a mounted card is told to sleep on suspend and reports done (STANDINS 374) |
| `0x16` | set the power class: a mounted card takes it and reports done, reading nothing (STANDINS 374). Reached only once a card with a certificate has mounted |
| `0x10` | format: a mounted card takes it and reports done. The model neither erases nor re-lays the card — the console reads the existing MBR and writes the fresh filesystem itself; quick and full, and any progress, are not told apart (STANDINS 374). Reached only once a card with a certificate has mounted |
| others | stop the run |

With each supply it begins anew on one line, and is ready after 5 ms. On another number of lines
than the controller's it does not answer.

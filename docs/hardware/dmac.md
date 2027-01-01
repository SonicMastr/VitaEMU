# DMA controllers

Source: the henkaku wiki page "DMAC", supplied by the user on 2026-12-21, condensed.
See `bigmac.md` for the Cmep's instance and `cmep-keyring.md` for its key slots.

The DMACs copy and fill memory in the background; DMAC5 and Bigmac also do AES, SHA,
HMAC, CMAC and random numbers. They are not MMU-aware: every address is physical.

## Instances

| Device | Address | Interrupts | Notes |
|---|---|---|---|
| DMAC0 | `0xE3000000` | 0x70, 0x71 | main and centre crossbar; faster for LPDDR2 |
| DMAC1 | `0xE3010000` | 0x72, 0x73 | same |
| DMAC2 | `0xE5000000` | 0x74, 0x75 | video crossbar, perhaps GPU; faster for CDRAM |
| DMAC3 | `0xE5010000` | 0x76, 0x77 | same |
| DMAC4 | `0xE0400000` | 0x78-0x7B | 16 channels; one interrupt for each of its gates |
| DMAC5 | `0xE0410000` | 0x7C, 0x7D | crypto; has a 32-slot keyring at `0xE04E0000` |
| DMAC6 | `0xE50C0000` | 0x7E, 0x7F | devkit SoC only |
| Bigmac | `0xE0050000` | none known | Cmep only; uses the SBL keyring |

DMAC0-3 and 6 have two channels and do only copy and set. Each channel has its own
interrupt. DMAC4 and DMAC6 support modulo addressing.

## Channel registers (0x80 bytes per channel)

| Offset | Register | Notes |
|---|---|---|
| 0x00 | src | |
| 0x04 | dst | or the destination key slot, with command bit `0x10000000` |
| 0x08 | len | bits 24-27 and 28-31: modulo length for src and dst (1: 1 byte, 2: 2, 3: 4, 4: 8, 5: 16, 6: 64; other values act as 64) |
| 0x0C | cmd | |
| 0x10 | src key slot | |
| 0x14 | iv | address of the IV, or of the SHA context (state and length); updated by some operations |
| 0x18 | block size | bits 0-15 src, 16-31 dst; must be at least the modulo length |
| 0x1C | ctrl | write 1 to start, 0 to cancel |
| 0x20 | chain start | write the address of the first tag to run a chain; 0 starts nothing (the crash dump writes it before `ctrl`) |
| 0x24 | stat | see below |
| 0x28 | interrupt status | bit 0 complete, bit 1 error; write the value back to clear |
| 0x2C | coherency mask | bits 0-8 src, 9-17 dst, 18-26 set by the driver. Seen: `0x3E7F3` memcpy, `0x3E600` memset, `0x3FFFF` crypto |
| 0x30 | IV coherency mask | bits 0-8 read, 16-24 write. Seen: `0x01FF01FF` |
| 0x34 | set value | 32-bit fill value for the set command |
| 0x3C | random value | DMAC5 and Bigmac: each read gives a new random word, with no setup |
| 0x40 | error src | |
| 0x44 | error dst | |
| 0x48 | error len | |
| 0x4C | current tag | address of the tag being run |

Status bits: `0x1` busy, `0x2` aborted, `0x8000` unknown start error, `0x10000` read
error, `0x20000` write error, `0x40000` illegal configuration, `0x80000` tag error,
`0x100000` zero-byte error.

## Device registers after the channels

Two-channel devices: channels at 0x000 and 0x080; 0x100 and 0x104 unknown (set through
SMC 0x168 and 0x169); 0x110 bus error address, 0x114 bus error attribute, 0x118 and
0x11C the secure pair.

DMAC4: sixteen channels from 0x000 to 0x7FF; the same block at 0x800-0x81C; four interrupt
gates at 0x900 + 8n, a word that tells which channels ask and a mask of those that may, one
gate to an interrupt; four more at 0x920, which TrustZone sets the same way (STANDINS 82).
The wiki gives each gate four channels of its own. The firmware says otherwise: it writes
`0xFFFF` to the first mask and 0 to the other three, looks through all sixteen channels
whichever gate asked, and takes a channel it gives up out of all four. So every gate is open
to every channel, and all of them come through interrupt 0x78. Tested by `dmac_interrupt_gates`.

DMAC5: as the two-channel layout, plus external keys of 0x40 bytes (up to 256 bits
used) at 0x200 for channel 0 and 0x280 for channel 1.

Bigmac: channels at 0x000 and 0x080; 0x104 busy channels (read-write), 0x108 disabled
channels (read-only), 0x118 bus error address, 0x11C bus error attribute; external
keys of 0x20 bytes, write-only, at 0x200 and 0x280.

## DMAC5 keyring, `0xE04E0000`

32 slots of 0x20 bytes from offset 0 (the source says 0x40; the 3.65 `secure_kernel`
writes slot 0x1B at `+0x360`, and 32 of them end where the settings begin). Offset 0x400: bit n lets the non-secure world
access slot n (secure-only register; `0x200000FF` at boot, so slots 0-7 and 0x1D).
Offset 0x404: unknown, `0xFFFFFFFF` at boot, perhaps enabling DMAC5's use of each slot.

Slots 0-7 and 0x1D are writable from ARM. 0x1B: kernel coredump key, set by
secure_kernel command 0x1001 from Cmep slot 0x51A. 0x1C: set by rmauth_sm. 0x1E-0x1F:
set by mgkm_sm.

## Commands

Low bits, as the page has them: `0x00` copy, `0x0C` set, `0x04` random, `0x03` SHA-1, `0x0B` SHA-224, `0x13`
SHA-256, `0x23`/`0x2B`/`0x33` the HMAC forms, `0x01`/`0x02` AES-ECB encrypt/decrypt,
`0x09`/`0x0A` AES-CBC, `0x11`/`0x12` AES-CTR, `0x41`/`0x42`/`0x49`/`0x4A` DES (not on
Bigmac). For AES-CTR the 3.65 driver has `0x21`/`0x22`, as the loader has on Bigmac, and none of
its modules whose imports can be read asks for the page's values. The driver's own table is below, under "The driver's modes".

Flags: `0x80` external key; `0x000`/`0x100`/`0x200`/`0x300` key size 64/128/192/256;
hash stage `0x000` one-shot digest, `0x400` init, `0xC00` update, `0x800` result;
`0x1000` raise an interrupt on completion; `0x01000000` and `0x02000000` cache-coherent
src and dst; `0x04000000` and `0x08000000` cache-coherent IV read and write;
`0x10000000` destination is a key slot.

This page's hash-stage values (init `0x400`, update `0xC00`, result `0x800`) are the
ones to implement; the Bigmac page names them more loosely.

## Operation

One-shot: check `stat` is not busy (writing 0 to `ctrl` cancels), write the transfer
registers, write 1 to `ctrl`, then wait for busy to clear or for the interrupt.

Chained: build tags in memory and write the first tag's address to `chain start`. A
tag is eight words: src, dst (or key slot), len, cmd, src key slot, iv, block size,
next tag. The next-tag value `0xFFFFFFFF` ends the chain.

An interrupt is raised when a command with `0x1000` completes, or on an error. On an
error the aborted bit and a cause bit are set in `stat`, and `current tag` names the
tag.

## What the emulator has

Bigmac, and `Dmac` for controllers 0 to 6: copy and fill, one at a time or in a chain, with
their interrupts (`docs/STANDINS.md`, 108). Controller 5 has random numbers as well, and the
ciphers and hashes of the next section. Copies and fills of controllers 0 to 3 take their time (below); those of
4 and 6, and all that 5 does, are done as they are started. Anything else, and addresses that wrap, stop the
run, with the command in the message; so does an address that is not memory. With `--bus-errors` a transfer from or to where
nothing answers ends with the status and the interrupt above, and its chain with it ([interconnect.md](interconnect.md#bus-errors)).

A command of controller 4 with a device's number in bits 14-23 is a sound transfer, which takes
its time ([audio.md](audio.md)).

Controller 5's keyring is on both buses: the Cmep's side has the 32 slots, and the ARM's
`+0x400`, `+0x404` and the slots that `+0x400` opens. `+0x404` takes all ones, which the firmware writes once, and
nothing else. Nothing of it can be read. What is written to a key slot, and controller 5's own key registers, are never shown in a
trace.

Tested by `dmac_copies_and_fills`, `dmac_ciphers_and_hashes`, `dmac_counter_mode`, `dmac_des`, `dmac_cmac`,
`dmac_chains_ciphers`, `dma_keyring_words`, `vita_machine_dmac_keyring_masked` and `dmac_paces_sound`.
`dmac_driver_ciphers` and `dmac_driver_hashes` run the user's own `ss_mgr` on an ARM core with the rest of the
kernel made up: its functions, given the published examples, have to bring the published answers.

## Time

Measured on a dev kit on 2026-12-26 with a program of our own that calls `sceDmacMemcpy` and `sceDmacMemset`: 4 bytes to
4 MiB, 40 times each, with the bus at 222 MHz and the crossbar at 111 MHz. From 16 KiB on the times are straight lines, in
nanoseconds a byte:

| From | To main memory, cached | To main memory, not cached | To video memory |
|---|---|---|---|
| a fill | 1.03 | 0.40 | 0.41 |
| main memory, cached | 5.66 | 5.30 | 3.83 |
| main memory, not cached | 2.57 | 1.00 | 1.41 |
| video memory | 1.03 | 1.64 | 0.92 |

"Cached" is a tag with the coherent bit of that end: then the controller looks into the ARM's caches, as it does for the tags themselves with
bits 18 to 26 of the mask. That these bits are for the tags is taken from the driver, which sets them in every chain. The driver gives a copy to controller
2 or 3 if its source is video memory, or if the source is cached and the target is video memory, and to 0 or 1 otherwise, so the
table has that choice in it: what the other pair would need is not known. A call takes 53 to 59 us however short it is, nearly all
of which is the driver; the 0.2 us for the start of a tag here is an assumption.

The memory changes at the end of a tag's time, all at once, and what a tag copies is read then. In between the
channel is busy, and writing 0 to `ctrl` leaves nothing done. Other clocks, two channels at a time and a CPU that uses the memory
meanwhile would change the times on hardware; here they do not. Tested by `dmac_takes_time`.

## The driver's modes

Read in 3.65's `ss_mgr`, which makes the commands, `dmacmgr`, which makes the tags, and the modules
that call them. Only controller 5 has these.

| Low bits | Mode | Keys | Who asks for it in 3.65 | Here |
|---|---|---|---|---|
| `0x01`, `0x02` | AES, blocks by themselves | 128, 192, 256 | `pfsmgr`, `mgkeymgr` | yes |
| `0x09`, `0x0A` | AES-CBC | same | `pfsmgr`, programs of the system, the crash dump | yes |
| `0x21`, `0x22` | AES-CTR | same | `npdrm`, for packages: `0x21`, 128 bits | yes |
| `0x41`, `0x42` | DES, blocks by themselves | 64, 128, 192 | `mgkeymgr`; `msif`, for the memory card's check: `0x41`. Both with 192 bits | yes |
| `0x49`, `0x4A` | DES-CBC | same | nobody | yes |
| `0x03`, `0x13` | SHA-1, SHA-256 | none | `pfsmgr`, `npdrm`, Content Manager | yes |
| `0x23`, `0x33` | HMAC of the two | 256 | `pfsmgr`, programs of the system | yes |
| `0x0B`, `0x2B` | SHA-224 and its HMAC, 28 bytes | none, 256 | nobody: the driver has no size for the result and refuses them | yes; between two pieces as SHA-256 |
| `0x3B` | AES-CMAC, 16 bytes | 128, 192, 256 | `pfsmgr`: 128 bits | yes |
| `0x04` | random numbers | none | `ss_mgr`, `msif` | yes |

The start and the opening of Content Manager, and of Videos with a PC on the cable, use only the random numbers of these.
Opening Trophies uses `0x181`, `0x182` and, 60 times, `0x3A3`. AES-CTR, DES and AES-CMAC have not been seen in a run:
they need a package, a memory card's check or a game's files. What is known of them is from the modules.

These stop the run by name:

- `0x11` and `0x12`, the wiki's AES-CTR, and any other mode of a cipher. A program of the system may ask the
  driver for them, since it looks only at bits 0-2 and 6; what the hardware does then is not known.
- DES with a counter, or with 256 bits, and AES with 64 bits: the driver would pass these on as well.
- A result that goes into a key slot, `0x10000000`: no driver of the ARM asks for it.
- Part of a block. `pfsmgr` does the rest of a sector in software. Whether hardware rounds a length up, as
  the wiki says of Bigmac and its key slots, is not known for memory.

**The key** is the controller's own (`0x80`), or a slot's. The driver fills all 0x40 bytes of its own key,
with zeros behind the 8, 16, 24 or 32 that count. Of the slots, `ss_mgr` takes 0x0C to 0x17
for keys that a secure module puts there on request; the others are asked for by number, as 0x1C by `msif` and
0x1D by `mgkeymgr`, which fills it from the ARM. A short key fills only the beginning of a slot. A key that needs words that were never
written stops the run (`docs/STANDINS.md`, 249).

**DES** with 128 bits is triple DES with the first key once more as the third, with 192 bits with three keys.
`mgkeymgr` writes a key of 128 bits twice into its slot and asks for 192 bits, which is the same. Bytes
are in the order of the standard: `msif` makes a CMAC out of single blocks in software, and
takes its first byte as the highest (`docs/STANDINS.md`, 247).

**What is at the IV.** A chain (CBC) leaves the last block of cipher text there, 16 bytes or DES's 8. A counter
is there with its lowest byte first, and is left where the next piece goes on (`docs/STANDINS.md`, 246). A
hash in pieces keeps eight words and a length of 64 bits, 40 bytes (`docs/STANDINS.md`, 114), a CMAC the last block
of its chain, 16 bytes (`docs/STANDINS.md`, 248). A hash or a CMAC in one piece does not use the IV.

**Chains of tags.** For a buffer that is not in one piece of memory `dmacmgr` makes a tag for each piece, all
with the same IV. So the hardware has to leave there what the next tag needs, and does so between tags as
between operations. A hash in one piece is changed on the way: its first tag gets `0x400`, the next ones `0xC00`, the last `0x800`.
The command's bits 12 and 13 are only in the last tag. The length of a hash has bit 28 set, for a result that goes to one place,
when `ss_mgr` gives it to `dmacmgr`; `dmacmgr` leaves it out of the tags. Both forms are taken.

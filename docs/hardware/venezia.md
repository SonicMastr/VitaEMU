# Venezia

The media processor: eight Toshiba MeP-c5 cores with a vector unit ([ivc2.md](ivc2.md)). The ARM's
kernel loads a firmware for them, which decodes and encodes sound, pictures and video. VitaEMU runs
that firmware (`src/hw/venezia/venezia.{h,cpp}`). Everything here was seen in what the firmware of
3.65 and the ARM's driver do; there is no description of the hardware.

## From the ARM

- Reset: bit 0 of pervasive `+0x1030`. Let go, all eight cores start at `0x00800000`.
- Windows: pervasive2 `+0x103A0`-`+0x103AC` (public memory) and `+0x10390`-`+0x1039C` (uncached)
  say what the cores see where; they are read as the cores are let go.
- Shared RAM: 128 KiB at `0x1F840000`. The first word is a state: the ARM writes 1 before it lets the
  cores go, the firmware 8 when it is ready; `0x10000` is "powered down", `0x80000` "back again".
- Doorbells: pervasive `+0x6000`. `+0x110 + 4n` rings slot *n* there, `+0x010 + 4n` is the ring back,
  whose ones the ARM clears. Interrupts 80-95 for slots 0-15. What would be slots 16 and 17 is the VIP's ([vip.md](vip.md)).
- A slot is 0x100 bytes from `+0x400` of the RAM: command (`+0x00`: the call's number, and `0x10000`
  to be told when it is done), a number that counts up (`+0x04`), arguments (from `+0x08`), result
  (`+0x18`), state (`+0x1C`: 1 begun, 2 done, 3 and a ring back when somebody waits).

## From the cores

| Addresses | What |
|---|---|
| `0x00000000` | the NMI's vector, a RAM of 16 bytes |
| `0x00800000` | the image, 8 MiB |
| `0x004B0080` | the level 2 cache, one line of 256 bytes: write only |
| `0x004E0000` | RAM the cores share; code of theirs is copied into it |
| `0x004FD000`-`0x004FD03C` | 16 locks. Reading one takes it: 0 is read by the core that gets it, 1 by others until 0 is written. The firmware keeps its cores apart with these alone |
| `0x004FD080` | a timer that never stops; here it counts the clock of the cores (`STANDINS.md`, 102). The firmware reads it once as a coder is set up |
| `0x004FD540` | which counters count: a bit for each core, and bit 8 for the clock |
| `0x004FD548`, `0x004FD580 + 8n` | the clocks that have passed, and those of them that core *n* did not sleep (`STANDINS.md`, 288) |
| `0x004FD568` | their switch: 0 off, 1 on, 3 cleared and on. The firmware reads it before a core sleeps and writes it back; its slot 8 has functions that start, stop, clear and read them |
| `0x004F0000` | the level 2 cache's controller: address, command (`+0x04`, starts), busy (`+0x0C`) |
| `0x004F1000 + 0x20n` | calls between the cores, below |
| `0x004F5000` | the unit that takes video apart, with interrupt 21 ([venezia-video.md](venezia-video.md)) |
| `0x004E8000` | the encoder's engine for the arithmetic code, in the middle of the RAM the cores share, with its buffers at `0x014E8800` ([venezia-video.md](venezia-video.md)) |
| `0x18000000`-`0xBFFFFFFF` | physical memory as it is |
| `0xC0000000`, `0xF0000000` | the four public and the four uncached windows |
| `0xE3106000` | the doorbells: what the ARM rings is cleared here, and the other way |

A core's `$id` is `0x00300500` with its number at bit 16. Interrupts: channel 15 is the ARM's
doorbells, 17 another core's call. For calls each core has `+0x00` who called (0 is written when that
has been seen), `+0x08` whom it hears, `+0x10` whom it calls, a bit for each core. A second set of
the same from `+0x800` is only ever cleared.

The image was searched for every address it can form between `0x004E0000` and `0x004FFFFF`. One place
is left that is not modelled: two words at `0x004F3000`, which it reads only while it writes down the
state of a crash. They stop the run.

The caches keep nothing from memory in VitaEMU: all of it is seen at once by everybody.

## Time

The ARM chooses the clock with `0xE3103020`: 1 to 7 are 41, 55, 83, 111, 166, 222 and 333 MHz. The kernel
writes 5 when it gives the cores something to do and 1 when they are done; with 0, which it never writes, they
stand still here. An instruction or bundle takes **21/16 clocks** (`Venezia::kClocksOf16`), whatever it is.
The eight run side by side, 16 instructions each in turn. A core that sleeps costs nothing, and all of them
sleep unless the ARM wants something. Tested by `vita_machine_venezia_clock` and `pervasive_told`.

The 21/16 is from a dev kit, where a program of our own timed the calls of the sound and JPEG libraries, with the
streams that the tests make. What the firmware runs for the same streams was counted here. "Of the ARM" is
what fits best as the part of a call that the library and the kernel need, one number for sound and one for JPEG:

| Call | Instructions | On the kit | Of the ARM | Clocks an instruction, at 166 MHz |
|---|---|---|---|---|
| ATRAC9, a frame: three kinds | 14,600 to 28,400 | 210 to 358 us | 123 us | 1.0 to 1.5 |
| CELP, decoding a frame | 43,700, 51,900 | 449, 512 us | 123 us | 1.24 |
| CELP, encoding a frame | 667,000, 1,102,000 | 5.1, 8.3 ms | 123 us | 1.24 |
| MP3, a frame | 282,000 | 2.5 ms | 123 us | 1.42 |
| AAC, a frame | 348,000 | 3.2 ms | 123 us | 1.48 |
| JPEG, 100x60: baseline, progressive | 164,000, 495,000 | 1.6, 4.2 ms | 220 us | 1.38, 1.32 |
| JPEG, encoding | 314,000 | 2.5 ms | 220 us | 1.22 |

With 21/16 for all of them a call takes between 11 % less and 13 % more than on the kit. Only the product is
measured: that the clock is 166 MHz is what the driver asks for, and the frequencies are from the wiki. What makes
the difference between the calls are mostly the caches: with one of 8 KiB for data (two ways, lines of 64 bytes)
and about 55 clocks for a miss, the largest error is 10 %, and with one for code as well 7 %. That
would cost the host time at every access, so it is not modelled.

Video was timed afterwards, and 21/16 is too little for it. Encoding H.264 takes 3 to 9 % less time than on the kit with CABAC (14 % at the least rate) and 19 to 26 %
less with CAVLC. Decoding MPEG-4 takes about 45 % less: 1.9 instead of 3.3 ms for a picture of 128x96, 18.7 instead of
34 ms for one of 320x240. The kit's times have the library's part in them.

## What the firmware can do

There is one image, `vnzimg.elf`, and the ARM's drivers call its functions by number (arguments: physical
addresses of blocks in memory). The tests start the user's own image without the rest of a console
(`tests/venezia_firmware.h`), give it streams they make themselves, and compare with the standards'
formulas; without the firmware they are skipped.

| Functions | What | Tested by |
|---|---|---|
| 0-7, 32-39, 16-20 (and 96-100, memory) | video: decoding H.264 and MPEG-4, encoding H.264 | `venezia_h264`, `venezia_mpeg4`, `venezia_encoder*` |
| 128-137 | ATRAC9 | `venezia_atrac9`; `venezia_atrac9_books` for the spectrum's codebooks |
| 176-181 | MP3 | `venezia_mp3` |
| 192-197 | AAC | `venezia_aac` |
| 256-261, 264-269 | CELP, 8 kHz: decoding, encoding | `venezia_celp` |
| 272-277, 280-284 | SILK: decoding, encoding | `venezia_silk` |
| 320-327 | the synthesizer NGS, with all its 15 modules | `venezia_ngs_*`; its ATRAC9 module by `venezia_atrac9` |
| 416-424 | taking the loudspeaker's echo out of the microphone's sound | `venezia_echo` |
| 448-454 | JPEG: decoding, whole and in pieces, changing colours, encoding | `venezia_jpeg*` |
| 496-509 | memory, threads, power | used by all of these, 509 does nothing |

### Compared with a dev kit

The same streams went through the libraries of a dev kit (modified firmware, programs of our own) and through this
firmware on VitaEMU's eight cores, and what came out was compared byte for byte:

| What | Result |
|---|---|
| MP3 and AAC, 24 frames each | the same |
| ATRAC9 at 12, 24 and 48 kHz, 96 frames; with random codebooks in one channel, 72 frames | the same |
| CELP decoding at 6.6 and 12.2 kbit/s, 148 frames; encoding, 150 frames | the same |
| JPEG: 16 baseline pictures, 4 progressive ones; 4 encoded | the same |
| ATRAC9 pairs with random codebooks, 72 frames, of which 40 are broken and refused | the same are refused; of the rest the first channel is the same, and the second but for frames right after a refused one |

Of those last, 19 frames, 9 also differed on the kit from one run to the next: they come from what a broken frame
left behind.
A progressive JPEG that is started as one without Huffman tables (the library's mode 2) is refused half-way with
`0x80650009`, there as here, with the same half of a picture.

Films, decoded and encoded, are in [venezia-video.md](venezia-video.md#compared-with-a-dev-kit).

The synthesizer (`0x5CAA` and `0x5CE0` to `0x5CED`) does what its formulas say, but in three places the
firmware itself has a slip, which a console has to have too. They are easy to take for errors of the
vector unit; each was followed in the code, bundle by bundle, and no meaning of the instructions could
mend it:

- Distortion (`00879590`): the loop squares the third and the fourth of each four samples and then does not
  use the squares. It takes what it put out four samples before.
- Envelope (behind `0087A788`): of each 32 samples between two gains, samples 8 to 15 have the gains of 0 to
  7 again, for the loop multiplies before it goes on for the first time.
- White noise with a new value for every sample (`00816AB4`): two products go to the same accumulators, one
  after the other, so that the first is lost and two of each four samples are something else, much too loud.

The pitch shifter (`0x5CEA`) reads its samples from a ring, with loads of the vector unit that the others do not
use (`STANDINS.md`, 292).

A reverb needs two jobs in each block: its voice, and one with the function that 327 gives for `0x5CE7`,
which makes the room. The generator's sine goes on in 8192nds of its period, rounded down.

The hardware is tested by `venezia_cores`, `venezia_locks`, `venezia_counters`, `venezia_stops` and
`venezia_firmware_counters`, and all of it by the shell's applications.

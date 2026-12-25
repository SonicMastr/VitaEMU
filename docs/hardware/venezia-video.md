# Venezia's video hardware

Venezia's firmware decodes H.264 (Baseline and Main) and MPEG-4, and encodes H.264. It has help from
an instruction that reads bits, and from a unit that takes macroblocks apart. The kernel gives H.264
to the VIP, another processor, unless a program asks for this one.

Sources: what the firmware of 3.65 does with both. The codes and tables of the streams are the
standards' (ITU-T H.264).

## The bit reader

`src/cpu/mep/bit_reader.{h,cpp}`: the core's instruction `1111 nnnn mmmm 0000` with 16 more bits.

| Second half | What |
|---|---|
| `1000` | `Rn` = the next `Rm` bits, which stay |
| `2000` | `Rn` bits go; `Rn` = how many more are wanted |
| `3000` | the byte in `Rm` comes in; `Rn` = how many are wanted still |
| `8010 + r`, `9010 + r` | register *r* to `Rn`, and from it |

Registers: 0 control (1: the byte 3 after two zeros is dropped; 2: start codes are found too), 1 the
word of the next 32 bits, 2 and 3 bits beyond the word and their number, 4 how many bits came in, 5
what the last bytes were (1 nothing special, 3 zeros, 0 a start code; the program writes 4 at the
end), 6 kept.

A skip and a push take up to 33 bits: a code of 32 zeros, which only damaged streams have, needs that many.

Every core has one of its own. H.264's arithmetic code (CABAC) is decoded by the program with this
instruction alone.

A second set of codes (`0000`, `0001`, `4000`, `8000 + r`, `9000 + r`) belongs to the encoder: not
modelled.

## The macroblock unit

`src/hw/venezia/video_unit.{h,cpp}`, `avc_slice.{h,cpp}`: `0x004F5000`, registers of 32 bits, by number.
It reads a slice of H.264 that is coded with variable length codes (CAVLC) and writes what it finds
into eleven tables, a run of macroblocks at a time.

| Number | What |
|---|---|
| `00` | 1 resets what the unit is doing; the mode, the tables and their sizes stay as they were set |
| `03` | the version of the firmware's encoder; nothing reads it |
| `04` | what for: `F0000` H.264, `F0001` MPEG-4, `F0100` writing H.264 |
| `07` | command, below |
| `08` | its argument |
| `0A` | how a run ended: 0 all done and the slice goes on, 1 the slice ended before, 3 it ended with the last one, 129 the stream is broken |
| `0B` | how many macroblocks of the run were not done |
| `0D` | bits read; 0 is written |
| `14` | why the interrupt; 0 is written, and it goes away |
| `40` | macroblocks from the first of the run to the end of its row |
| `42 + 2i`, `43 + 2i` | table *i*, and its bytes for a row of macroblocks |
| `80` | 1: on |
| `83` | the picture: its width in macroblocks less 1 at bit 8, whole frames at bit 24, bit 0 the direct mode's 8x8 |
| `84` | bit 8: the 8x8 transform. The firmware refuses the High profile, so it is never set; it stops the run |
| `85` | the slice: its type at bit 24 (0 P, 1 B, 2 I), how many reference pictures each list has, less 1 and at most 2, at bits 8 and 0 |
| `86` | the slice's first column, at bit 16 |

Commands: 6 loads the stream that a chain of descriptors at `08` names (the next one, flags: 2 the last,
address, bytes); `n - 1` at bit 8 skips *n* bits; 16 runs as many macroblocks as `08` says. After
each of them interrupt 21 comes. The skip starts a byte early: *n* is 8 and the bit offset.

Behind the end of a damaged stream the firmware goes on asking: it skips more than there is, and names a
descriptor with -1 bytes. The unit takes what is there; the next run then finds the stream broken.

The tables, each filled without gaps from its start in every row:

| Table | For each macroblock |
|---|---|
| 0 | 16 bytes: skipped, type (intra types follow the 5 of a P or the 23 of a B slice), coded block pattern, 0, four types of the quarters, quantiser's change, 0, 0, 0, and 32 flags for the blocks that have coefficients: 16 of luma, 4 of Cb from bit 16, 4 of Cr from 20, and the DC of each from 24 |
| 1 | 16 bytes for 4x4 intra prediction: -1 as predicted, or the mode that was sent |
| 2 | a byte for an intra one: the prediction of Cb and Cr |
| 3 | 8 bytes where any reference index was sent, four for each list; the others are left as they were |
| 4 | the differences of the vectors, x and y of 16 bits, in the order of the stream |
| 5, 6, 7 | coefficients of luma, Cb, Cr: 16 of 16 bits for each block that has some, in their places in the block; chroma's DC takes four, as sent. An intra 16x16's DC and chroma's have room as soon as other blocks of the same component follow |
| 8, 9, 10 | the samples of a macroblock without compression |

### MPEG-4

`src/hw/venezia/m4v_unit.{h,cpp}`. The loads, skips and runs are the same; a run ends with the video
packet. Four registers of its own:

| Number | What |
|---|---|
| `C0` | bit 0 the short header (H.263), bit 8 no resynchronisation markers, the quantiser at bit 16 |
| `C1` | bit 0 a P picture, the DC threshold at bit 8, the vectors' range (fcode) at bit 16 |
| `C2` | the picture's width in macroblocks, the packet's first column at bit 8, its row at 16 |
| `C3` | 0 |

Tables 0 to 4 are a record of 8 bytes for each macroblock (type, quantiser's change, AC prediction, 0,
which blocks have something, which have more than a DC, which a DC, 0), vectors' differences, and the
coefficients of Y, Cb and Cr in raster order: 64 of a block, or 4 when there is only a DC. The DC is
the difference that was sent, though its prediction chooses the scan. Whether an intra DC is coded by itself
or as a coefficient depends, with a threshold, on the quantiser *before* the macroblock's own change; that also
holds for the first macroblock of a picture or a packet. The firmware reads streams with data partitions itself.

### Writing H.264

The encoder's firmware decides on everything; hardware makes the bits. With variable length codes that is this
unit (`video_unit_encode.cpp`, `avc_writer.{h,cpp}`), from the same row tables, filled by the firmware. Its
commands are then: 6 where to write, `(n - 1) << 8` the first n bits, 16 so many macroblocks, 18 the slice's end, 5
how many bits it was. Status 16 says that the room was not enough.

With CABAC it is an engine of its own (`cabac_unit.{h,cpp}`), whose registers lie at `004E8000` in the RAM the
cores share. The cores make the bins, 32 in a word, with a second set of `dsp` instructions (`bin_writer.{h,cpp}`), and
put them into two buffers of 512 bytes at `014E8800`; the engine takes each buffer, finds every bin's context from
the syntax, and fills two buffers of output behind them. It also writes the slice's header, from eight registers at
`004E9000`.

## What comes out

The decoder's pictures lie macroblock by macroblock: 256 bytes of luma for each, row by row, and apart
from them 64 bytes of Cb and 64 of Cr for each. The encoder takes its pictures the same way.

## Checked

Tested by the `video_` and `bit_reader_` tests, and with the firmware by `venezia_h264` (samples as they are, then
vectors of quarter samples: every byte as the standard's formulas have it), `venezia_mpeg4`, `venezia_encoder` (both
codings, with a fixed quantiser and with rate control, decoded again), `venezia_encoder_as_measured` (streams of a dev
kit, below) and `venezia_encoder_overflows`. By hand with four streams of 320x240, 30 pictures each,
that Windows' encoder made: Baseline, Main with B pictures, and both kinds of arithmetic coding, with
and without B pictures. The firmware decodes all 120 pictures, and every byte is the same as from
Windows' decoder.

### Compared with a dev kit

The same streams and pictures went through the libraries of a dev kit (modified firmware, programs of our own) and
through this firmware on VitaEMU's cores:

| What | Result |
|---|---|
| MPEG-4 and H.263 decoding: 27 films, 112 pictures, 128x96 to 640x64 and 320x240. I and P pictures, 4 vectors, all fcodes from 1 to 7, both quantisers, own matrices, all DC thresholds, packets, H.263 with and without groups of blocks | every byte the same |
| H.264 encoding: 12 films, 128x96 to 640x480. Baseline and Main (variable length codes and CABAC), scenes that move, noise, cuts, few bits | every stream the same, byte for byte |

A film whose sizes are no multiples of 16 is refused by the kit's library before it gets to Venezia, and so is
one of 16x16.

In damaged films the kit's own pictures differ from one run to the next, so no more than the course of it could be
compared. In VitaEMU 600 damaged MPEG-4 films and 239 of 240 damaged H.264 ones went through the firmware: it
reports an error or goes on. In the last one, with CABAC and a byte missing, it never answers: at the end of its
data it feeds itself zeros, and its loop for the quantiser's change has no limit and never ends with them. Nothing
of the hardware could stop it there; it was not tried on the kit.

**The encoder answers before it is done.** The call returns when a picture is ready, and the cores go on with
coding, bits and rate control. How the next picture is searched depends on how far they got: its first quantiser
is a guess from the balance of the rate control. A bench that holds the cores between two calls gets other
streams than a console; `tests/venezia_firmware.h` therefore lets them run until all sleep. The decoder of H.264
does the same: it may put the next picture where the one lies that it has just handed out. The caller has to
take its picture at the answer.

An I picture with data partitions was only compared with the script that made it.

### What else is known

The encoder made streams of 30 pictures with both codings, 320x240 and larger, four slices, and rate control;
Windows' decoder reads them, 34 dB from the source at quantiser 28, and both codings give the same pictures. **It
stops the run** when a picture with CABAC is larger than its level allows (noise at quantiser 10): the
firmware goes on writing bins past the end of the buffers.

This much is known of it. The firmware counts on pictures that are too large: with variable length codes status 16
tells it, and it puts a picture of nothing but skipped macroblocks in the place of the large one
(`venezia_encoder_overflows`). With CABAC it notices by itself, as it copies the engine's output to the stream, and
leaves the picture there. But the cores go on making bins to the picture's end, no longer change buffers, and write
upwards from `014E9000`: 229,846 bytes without a gap, to `0152127F`, for a noisy picture of 320x240 at quantiser 1.
There is no flag, no interrupt and no limit that it looks at on the way. These addresses are the cached ones of the
engine's own registers and, further up, of the macroblock unit's and the locks'. So a console must have something
there that bears it, but what cannot be seen from here. With a RAM put there for a try, the next picture starts
the engine while it is still in the middle of the old one, and what it does then is not known either. The run
therefore stops at the first of these writes (`STANDINS.md`, 129).

With variable length codes the pictures after such a large one get a coarser quantiser and have room.

Not tried in H.264: several slices in a picture, interlaced pictures (the firmware refuses them), streams with
errors on a console. The kernel gives H.264 to this decoder only when a program asks for it by its own type.

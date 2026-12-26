# The GPU

A PowerVR SGX543MP4+: four shader cores and what cuts a picture into tiles, at `0xE8400000`
(size `0x20000`), interrupt 52. A program of Sony's, the **microkernel**, runs on the cores and
takes commands from the driver. The driver loads it from the firmware, and VitaEMU runs it
([below](#the-microkernel)). What it sets to work is `Renderer`, which does the drawing on the host
(`STANDINS.md`, 106), and the 2D engine.

Sources: runs of the 3.65 firmware, and how its driver and graphics library build their
commands. What is not listed here is not known, and stops the run.

## Registers

Banks of `0x4000` bytes: every core at once, what they share, then each core's own.

| Offset | |
|---|---|
| `0x12C`, `0x130`, `0x134` | events, interrupts on, clear. `0x4000`: the microkernel has done something |
| `0x110`, `0x114`, `0x118` | the same for a second set: on, clear, events |
| `0x144` | a timer |
| `0xA0C + 4n` | sixteen places where programs are; bits 25:0 are the address over 64 |
| `0xA68` | the program of the events |
| `0xC78`, `0xC84`, `0xC38 + 4n` | which page directory the microkernel uses, and the directories |
| `0x8AC0`, `0x8AC8` | writing 1 starts the microkernel; tells it of a command |

The rest keep what the driver writes. The microkernel uses many more: see `gpu_units.cpp`.

## Memory

A directory of 1,024 entries, 4 MiB each: bit 0 valid, bits 3:1 the size of its pages (4 KiB to
4 MiB in steps of four), and where the table of pages is. An entry of that table: bit 0 valid,
and the page.

## The microkernel

It is not a program that goes round and round. Something happens, a task starts, does what there is to
do and ends; what has to stay is in registers that all tasks share, and in memory.

- **Events.** Two words have a bit for each thing that can happen: the timer, the end of a geometry, a
  picture or a copy, the driver writing `0x8AC8`. A small PDS program (`0x8A68`) computes with the two
  words, branches, and starts the task at one of several places. What happens while a task runs is
  told to the next one.
- **`EventCore`** is the processor: 32-bit whole numbers, one lane. A task has 128 temporary and 128
  primary registers, four predicates, two index registers and a link for calls. It reads and writes
  memory and the GPU's own registers, takes locks and starts further tasks, also on the other pipe. An
  instruction that is not known stops the run.
- **`GpuUnits`** is what lies behind the registers. A request to load, store or forget something is done
  at once and answered with a bit in a status register. Geometry (`0x200`), a picture (`0x428`) and
  the words of a copy (`0x4180`) go to the renderer and the 2D engine with what the registers
  say, and an event tells when the time for them is over. Counters that the microkernel compares
  with what they were 1 ms ago, to see whether a part hangs, go on while the part works.
- **Memory** is seen through one of the page directories, by a number for each unit in `0xC78`. The pages
  are remembered until a write to `0xC34`, as on the chip. A page can be a device's: that is how the microkernel
  leaves marks in the [performance monitor](interconnect.md#the-performance-monitor-0xe50d0000-size-0x2000).

Checked with the 3.65 firmware for development kits: the start, the home screen, sleep, a film, and the Browser,
Photos with the camera, Content Manager, Music, Settings, Trophies and Videos. The last picture of the film and of each of
these applications is the same to the bit as with the model below. With the consumer firmware for kits: the
start, up to the choice of a language in the first setup. The driver's copies were tried with a fill, a
copy and a halving that were put into the shell's own ring, since nothing in the firmware copies.

It costs about 2 % of a PC's time. Its own instructions take no time of the console's: that is in the
fixed parts of the [formulas](#what-takes-how-long).

Tests: `gpu_events_*` for the processor and `gpu_units_*` for the units, with programs of our own.

**The model.** `--gpu-model` answers the driver as the microkernel would, without running it (`Sgx`,
`GpuQueues`). It knows neither priorities nor contexts that are held in the middle of a scene, and is only
there for a program that the microkernel stops at here. The next section is what it goes by; the
layout of the commands is the driver's.

## Commands

The word at `+0x10` of the event program is the address of the control block. In it: at `+4`
where the microkernel leaves its state for the driver, at `+8` a ring of 256 commands (written,
read), at `+0xB4` the commands, 32 bytes each. The first word is where the microkernel's code
for it is:

| Command | |
|---|---|
| `0x08A` | power: off, idle, on |
| `0x0A1` | hold a context, or let it go on |
| `0x0F6` | one more piece of geometry in a render context's ring |
| `0x0C1` | one more copy in a transfer context's ring |
| `0x113` | forget a context or a render target |
| `0x130` | look at the rings again |
| `0x151` | what the microkernel was built for |

A command in a ring waits until the counters it names have the values it names. When it is done
they are counted up, its status words are written, and the driver gets an interrupt. The last
piece of geometry of a scene is followed by the picture. All that takes time: see "What takes how
long". Power, hold and forget wait until nothing is being done (assumed by the model).

The copies, fills and halvings of `0x0C1` are done by `transfer.cpp`: see Transfers.

## Transfers

The words that libgxm's three calls make, for the 2D engine (PTLA). At most 25, and an end that the
driver puts after them: `0x80000000`. A colour key comes first: `2`, the value, the mask. Then:

| | |
|---|---|
| copy, halving | source, address, position (top byte `0x10`), size; destination, address; control, position, size |
| fill | source, address; destination, address (the same surface); control, colour, position, size |

A surface word: top byte `0x40` for the source, `0x50` for the destination; bits 23:22 the
layout (0 linear, 1 tiled, 2 swizzled), bits 20:16 the format, bits 15:0 the stride in bytes,
signed. A position and a size are x, or the width, in bits 25:13 and y, or the height, in bits
12:0. The control word is `0x60000000`, plus `0x10` fill, `0x20` a colour key, `0x100` with it
to pass what matches (else it is rejected), `0x80` halve.

Row y of a linear surface is at address + y * stride. Colours go through 8 bits: fewer are widened
by repeating them, more are cut to the top ones. A colour that the source lacks is 0; its alpha is
full if it has red, green and blue, else 0. Two bits of alpha beside ten of colour stay two bits.
Halving takes the mean of two pixels across and then of two of those, both cut down. A key is
matched against the source widened so, in the bits that the mask has and in no others; with Y, Cb
and Cr against the pair of pixels as the destination has it; with 10 bits on both sides against the
pixel as it is. Y, Cb and Cr change only their order. The colour of a fill is red, green, blue and
alpha from the lowest byte, or Cr, Cb, Y and alpha, or, for 10 bits, the pixel itself.

A copy goes from the top row down and reads ahead of what it writes. Onto rows of its own that are
further down it therefore keeps what was there only if they are close: measured, all is right with
up to 384 pixels between a pixel and its copy, nothing with 512 or more (1,024 in rows of 128), and
between the two it differs from run to run. Here it reads ahead the rows that hold 480 pixels.

The sizes, places, layouts and formats that the library refuses stop the run, and so do swizzled
Y, Cb and Cr. Tested by the `gpu_transfer_*` tests in `tests/tests_gpu_transfer.cpp`.

## What is checked, and what has no effect

Of the words that the driver gives with a command, those that are always the same are looked at,
and anything else stops: the flags (`0x17C00477` may be set) and the control word (`0xEFBC`) of a
geometry command; how many sources, statuses, patches and transfer words it has (8, 32 and 4,
12, 26); what the tiler is set up with (primitives `0x04000000`, control bits `0x02C80000` at
most, `0xA2` for the near clip, the two sample words, nothing redirected); and of the details of a
picture the pixel back end, the drawn-in-parts bit, the bias of the scene (`0xE9`), the two
measures of a triangle that stands on edge, and the tiler's samples, which must be the
picture's.

Of the state: words 9 and 13 are 0; a region has tiles and a mode only; the cull word has the
side and the least *w* only; a vertex has no other values than those named below; bit 10 of the
depth word is 0. A picture starts at its corner.

Read, and without any effect on a picture here: the frame and scene numbers; the size of the
background object; how many vertex partitions and how large the split of primitives; the layout
of the tiler's tile memory; the large-target bit; how the hidden surfaces are split between the
cores (`ISPRender`); the size of the tile's program and its data; the filter words of the pixel
back end (used only to make a picture smaller, which stops); bit 9 of the depth word, which the
library always sets; the back face's three words while drawing is one-sided; the width in bits
31:28 of the depth word for triangles that are filled.

## Geometry

A stream of words, by the top four bits of each:

| | |
|---|---|
| `0`-`3` | goes on at that address over 4 |
| `4`, `6` | runs a small program (PDS) that loads state, or constants for the vertices |
| `8`-`B` | draws: 22 bits of count, bits 29:26 the shape (0 triangles, 1 lines, 2 points, 3 a strip, 4 a fan; 5, triangles with marked edges, stops), the indices, and the PDS program that loads a vertex |
| `C` | ends |

The fourth word of a draw, if it is not 0, is how many indices there are: they are gone through
again and again until the count is reached, and each time makes a copy of the shape. The PDS
program that loads a vertex goes by the vertex's number, or, with bit 17 of `67800070`, by the
copy's. That instruction multiplies 16 bits of the number by the stride. For numbers of 32 bits
three more follow: `67810030` (the upper half), `F7301030` (moved up by 16) and `47606070` (added).

A block of state is a word that says which words follow: depth and stencil (0-5), the programs of
the pixels (6), the rectangle of tiles (7), the viewport (8), what a vertex has (10, 14), the
least *w* (11), culling (12), and which texture coordinates are kept as 16-bit floats between the
vertices and the pixels (15, a bit each: read from what the firmware's programs do, not proven).

Of the depth word: bits 24:22 the test (1 nearer, 2 the same, 4 farther, and their sums), bit 20
the depth stays as it is, bit 21 no colour, bit 8 a stencil test, bits 27:25 the kind of pass,
bits 17:15 the polygon mode, bit 19 the last pixel of a line is filled, bits 31:28 the width of
points and lines less one.

## Programs

**PDS** programs copy: memory to registers for a vertex or for constants, interpolated values
and textures for a pixel, and then they start a USSE program. Their data come first, in two
banks of two words in turns.

What a pixel is given is one word each: bits 15:12 the value (0-9 texture coordinates, 10 and 11
the colours, 13 the pixel's place on the screen, 15 none), bits 23:22 how many channels less one,
bits 29:28 and 20 the format (coordinates: 0 32-bit floats; colours: 0 bytes, bit 20 32-bit
floats; both: bit 29 16-bit floats), bits 3:0 the coordinates at which a texture is read (15
none). Bits 25 and 11 say that no more values, or textures, follow. Bit 16 asks for the value, and bit
4 for the texture's place, inside the shape (see "Samples"); bit 30 gives the place in a point. The PDS
instruction says how many registers the value and the texture take, and the next one the format of
what a texture gives. How the values come about is in "Values between the corners".

A picture is written as four bytes a pixel, or, with bit 24 of the first word that the end of a
tile gives, as four 16-bit floats, eight bytes a pixel: then a pixel program has two output
registers. Bits 21:20 are the order of the channels, as for textures (format 0x1B; 0x0B is one
16-bit float).

**USSE** instructions are 64 bits, by the top five:

| | |
|---|---|
| `00`, `03` | multiply and add; `03` also dot products, with the internal registers |
| `01`, `02` | multiply, add, least, greatest, slopes, dot product: 32-bit and 16-bit floats |
| `04`, `05` | two operations at once, on three and on four channels: one writes any register, the other an internal one |
| `06` | reciprocal, reciprocal root, logarithm and power of 2, of one value |
| `07` | move; or choose one of two by a test of a third, for each channel |
| `09` | test a value, a sum or a difference, and keep the answer in one of four predicates |
| `0F` | the same kept as a mask for each channel: a byte each, all ones, or the number 1 |
| `08` | convert between formats |
| `0A`-`0D` | and, or, xor, shifts |
| `10`-`12` | blend four bytes with four; `11` with factors of a third |
| `13` | multiply and add four bytes |
| `14`, `15`, `1A` | multiply and add whole numbers: of 16 bits, two of 16 bits, of 32 bits |
| `1C` | read a texture: smaller or larger by the pixel's neighbours, by a level, or by slopes that the program gives |
| `1D`, `1E` | read up to 16 words of memory; write a word of the program's own |
| `1F` | phases, waits, branches, steps of repeats, the end |

A register is 32 bits: a float, two halves or four bytes. Bit 18 of the high word ends a program
in groups `03`, `06`-`08`, `0A`-`0D`, `10`-`15` and `1A`. Blending is done by the pixel program
itself, which finds the colour that is there in its first output register.

Most instructions can be made to count only where a predicate is true, or is not. A branch says how
many instructions on, or back, from itself. Vertices and pixels run 64 at once: when they part
at a branch, those furthest behind go on first until they meet again. A move that repeats goes on
two registers each time, or by the steps that an instruction before it gives; a dot product that
repeats takes the next four registers and writes the next channel. An address for a load is one
word short of the first word, unless the instruction says that it is not.

Of the 4,840 instructions in the 199 shader programs of the 3.65 firmware's modules all but one,
a conversion that repeats, are known.

## Textures

Four words: filters and what is outside, layout, format and size, address, palette and the order
of the channels. Layouts: swizzled (x and y bits in turns, y first), linear, tiles of 32 x 32,
linear with a length of its own, and cube maps. A swizzled texture of any size is placed as in the
powers of 2 that hold it. Formats: all of the library's but ETC1, which it refuses at its level.
A 1 that the order of the channels puts in is the largest number of the format: all ones, or
`0x7FFFFFFF` for signed integers.

The top bit of the fourth word says that whole numbers are read as 0 to 1 (signed: -1 to 1, the
least one too); without it they are read as they are. 2-10-10-10 is always 0 to 1. Bits 28:27 of
the first word turn channels from sRGB (8-bit kinds only): 1 red, or red, green and blue; 3 red
and green of two channels. Alpha stays. 32-bit integers and floats come as their bits and cannot
be mixed; X8U24 with its first order gives the 24 bits of depth as an integer, else 0 to 1.

PVRT and PVRT II (`texture_blocks.cpp`): a block's colours are first widened to 5 bits, their alpha
to 4. The mean of the four blocks around a pixel is taken from those, with 4 shares each way (8
across at 2 bits a pixel), and only then made 8 bits; then the pick mixes the two in eighths, cut
off. At 2 bits a pixel the picks between are the rounded mean of the eighths around. PVRT II's
second bit, taken from the upper left of the four blocks around a pixel, turns the mixing off; the
pixel then has its own block's colours, or (with the first bit) one of a palette of the four
blocks'.

Y, Cb and Cr are turned into red, green and blue with one of the two conversions of the scene: in
three planes (bit 0 of the order puts Cr first, bit 1 chooses), in two planes (bit 0 clear: Cr in
the first byte of each pair) or two pixels in four bytes (orders 0 to 3, bit 2 chooses). A
conversion is six words of the render details, two numbers to a word: what Y, Cb and Cr each add
to red, green and blue (12 bits, 512 is 1), then what is added to each (13 bits, 2 is one step of
255). The words are at 52 and 56, their last two at 60 and 62, and 61 and 63. Planes are spaced as
for powers of 2 unless the texture was made with a count of no copies (15). A smaller copy is a
whole picture of its own, its planes behind each other, and starts behind the one before; its Cb and
Cr are half as wide and high as its Y, rounded up.

A texture can have smaller copies of itself: bits 20:17 of the first word are how many more (15:
made with none at all). Swizzled, they follow the picture without a gap, each half as wide and
high as the one before (the pictures in the firmware's own files prove the order); linear and
tiled ones are spaced as for the powers of 2 that hold the picture. Bit 9 mixes the two nearest
ones; without it the nearest one is read. Bits 26:21 are added to the level, in eighths, 31 being
nothing. A least level is in bits 27:26 of the fourth word and, its high half, bits 1:0 of the
address.

The level: one for every square of 2 x 2 pixels, from its first line and its first column. How far
two places are from each other is worked out with few bits: both are cut to 13 below their first
one, the smaller then to 14 below the first one of the larger. A way, in pixels of the texture, is
as long as its longer part and half the other one, that cut to 10 bits below the first one of the
longer; the longer of the two ways counts. The logarithm is a straight line from each power of 2 to
the next, which is how a 32-bit float has it, in steps of 1/64, cut down. The bias is added after
that. The nearest copy of such a level is the closest one, that of a level which a program names is
the one below.

Which of the two filters: that for smaller pictures from level 0 on where two copies are mixed, or
where the texture was made with no count of copies; else from level -1/2 on, where the next copy
would begin if there were one.

### How pixels are mixed

Measured on a dev kit (see "What was measured").

- A place is cut to 1/64 of a pixel on each way; so is what lies between two copies. The two pairs
  across are mixed first, then those two, then the copies.
- Bytes, and what is made of fewer bits or of blocks: at each step (a (64 - n) + b n + 32) / 64, cut
  off. The channel is divided by its largest value at the very end, and that quotient has 16 bits
  after the point, the rest cut off. Whole numbers of 16 bits do the same with 16 bits.
- 16-bit floats, the packed small floats and 2-10-10-10: both in units of the last bit of the
  larger one, cut off, then the sum as a 16-bit float again, a half rounded away from 0. As soon as
  two copies are mixed, what is below the least number with all its bits is 0.
- 32-bit values are not mixed at all: the pixel is read, whatever the filter.
- With gamma all four channels are 16-bit floats before they are mixed.
- A colour that the format lacks is 0, and the 1 of a swizzle is what 1 is stored as: 1 for a
  32-bit integer.

A cube map has its faces one behind the other: +x, -x, +y, -y, +z, -z, laid out as in Direct3D.
Its level is from where the first pixel's direction and those beside and below it meet the face
that the first one points at, even if the others point at another face. A place in a face is the
quotient, cut to 16 bits after the point, plus 1, halved. Where a program gives the slopes, they are
taken as ways in the face as they are: the program has done the division.
With a count of copies each face has room for all of them down to 1 x 1, rounded up to 2 KiB for
large ones. A border (modes 4 to 7) lies before the pixels: the corners of 13 sizes, then the four
edges (below, left, right, above) of every size from 1 up. Mode 5 goes all the way into it, mode 7
half, 4 and 6 leave it out.

## Reading a texture from a program

A fetch for every pixel (PDS): bits 9:8 of the iterator's word say how the coordinates are
taken, 1 as they are, 2 the first two divided by the fourth, 3 as a direction into a cube map.
The instruction that fetches has in bits 5:4 what is given (0 the texel as stored, 2 16-bit
floats, 3 32-bit ones) and in bit 6 that the program asked for fewer than four channels (see below). The
registers it takes can be more than it fills.
Iterator `F800` with a texture has no coordinates: it is the pixel of the same place, for what the
target held before, and gives as many values as that has, two 32-bit floats for example.

What a query gives of a texture with one or two channels, if it asks for fewer than four, or if the
order of the channels is the first one: of one channel that one as a 32-bit float (the fourth from
order 6 on), or with 16-bit floats that and the fourth; of two channels both, the second being the
fourth in orders 2 and 3. Of any other texture it gives all four, whatever is asked for. X8U24 gives
its depth, or two values as 16-bit floats.

Instruction `1C`: bits 43:42 the coordinates (one, two, or a direction), 41:40 the level (by the
neighbouring pixels, the same with a bias added, given, or by slopes: of a cube map three values
across at the operand and three down four registers on), 47:46 what is given, as above, and bit
51 that fewer than four channels were asked for. Projection is the program's own division.

As stored is a texel's channels in the order the swizzle gives them, each at its width, the first
in the lowest bits: bytes, 16-bit whole numbers and floats, 32-bit values with every bit. What
is taken apart into bytes (4 to 6 bit channels, blocks, palettes) is given as those bytes.

## Fixed point, local memory, byte tests

10-bit fixed point (lowp) is signed, 1.0 is 255, and counts for no more than 510 with either sign.
The four channels lie one behind the other in 40 bits, from bit 0 of a register up to bit 7 of the
next. The instructions for four bytes (`07`, `09`, `0F`, `10`, `11` and `13`) take it by the
register's number: 64 and up is the register 64 lower, and the next. A product is divided by 255 and
rounded to the nearest, sums after that are held at 510.

`1D` and `1E` with bit 10 of the upper word work on the memory that is each instance's own: a
base, and a register with the offset in its low half and the size of one instance's part in the
high half. Or both are one number: the word in its low four bits, and the size in pairs of words
above them. It is kept in the machine for one run; reading what was not written stops, and so does
a place outside of the part, which on a kit is another pixel's.

A test of bytes (unit 2, operation 8) compares one byte with another, without a sign.

## Colour surfaces

The first word that the end of a tile gives: enabled (bit 16), the format (bits 31:28 and
24:23), the swizzle (21:20) and the layout (27:26: linear, tiled, swizzled). Then the address,
the stride in pairs of pixels less one, the least x and y with the logarithms of the size in
tiles of 16 above them, and the greatest x and y. Nothing outside the least and greatest is
written.

A pixel is the first bytes of its output registers: of 8, 16 or 32 bits a channel, one to four
channels, in the order of the swizzle. Or it is packed from them (`colours.cpp`): from four bytes,
or from 16-bit floats for the formats that need more than eight bits.

- Bytes to fewer bits are cut off. Floats become whole numbers rounded to the nearest, what is not
  a number 0. The small floats of `F11F11F10` and the shared exponent of `SE5M9M9M9` are made from
  16-bit floats.
- Gamma (sRGB) is put on red, green and blue; of one channel on that, of two on the first or on
  both. The registers then hold 16-bit floats.
- Dither, for channels of 4 to 6 bits: a square of 4 x 4 steps, mirrored in its own way for each
  channel, is added before the bits are cut off.

A tiled surface is tiles of 32 x 32 along its stride; a swizzled one takes the bits of x and y in
turns and must be written whole. The downscale stops, and so do dither on `U3U3U2` and on
`U8U8U8`.

The last word that the end of a tile gives says what memory gets of several samples: their mean,
or every one of them, as if the picture had so many more pixels. The mean of whole numbers is their
sum, cut off downwards. 16-bit floats are added one by one, or in pairs where a pixel is one
register, and what is below the least number with all its bits counts as 0; what is not a number
becomes `0x7E00`. 32-bit floats have no mean.

A state that leaves out the viewport gives positions on the screen: not divided by w, not cut at
any plane, and no side of a triangle is culled. The w given is what the values are multiplied by.

## Drawing

Corners are transformed as the geometry comes. When the scene is complete, up to 24 host
threads draw tiles of 32 x 32 pixels, each from the background program to the last triangle, and
write them to memory. The tiles do not share anything, so the picture does not depend on the
threads. A program runs for up to 64 pixels at once, see "How a program runs". A tile that was
drawn before from the same things is not drawn again, see "What is not done again".

Drawn so: colour as below, one, two or four samples a pixel.

A shape is cut where its w falls below the least one (word 11 of the state), and where a vertex's z,
before the viewport, leaves the range from -w to w. Of a point its corner decides: it is there as a
whole or not at all. A corner is placed with 1 / w as a 32-bit float (see below); the products with
that and with the viewport are not rounded in between. Places are then rounded to 1/16 of a pixel. Front
faces are those that run **with** the clock on the screen; cull mode 1 leaves those out, 2 the others.
A sample right on a left or an upper side belongs to the triangle, one right on another side does not.

A triangle that is cut may have four corners or five. The chip draws what is left as a fan of
triangles round one corner, each with its own values, for the new corners are rounded to 1/16 of a
pixel as well. It first cuts at both planes and then looks for the middle of the fan (`turn_fan` in
`src/hw/gpu/renderer.cpp`). Say the triangle's own corners are A, B and C in their order, see below:

- If the side from A to C was cut, the middle is the new corner on it, the one nearest A if there are
  two.
- Otherwise it is the new corner on the side from A to B, the one nearest B.

The order is that of y by size, before the division by w, to the last bit. Of two alike the one above
0 comes first, and of two that have the same y the one with the lesser x by size. In which order they
were drawn is of no effect. (With x alike as well but for its sign, the one above 0 is first here;
that was not measured.)

A new corner is worked out from the two of the triangle's own that its side runs between, also if the
side was cut at the other plane before, and is rounded once.

A program on a dev kit drew 1,024 cut triangles: 704 with corners of the same y but for its sign, 128
where they are nearly the same, and 192 with a w near 0 or below it. All of them have the kit's pixels
here, none more and none less, and for every one of them the values are nearer to the kit's with this
fan than with any other.

The 1 / w of a corner is a table's, but not the one the shaders have: 128 parabolas over the way from
1 to 2 (`one_over_w` in `src/hw/gpu/planes.cpp`). With `t` the 16 bits below the first 7, less 2^15:

- `start * 4 + slope * t / 2^13 + square * t^2 / 2^28`, in sixteenths of the last of 24 bits, plus 8
  of them, cut.
- Both products are made in lines, two bits of `t` or of the square's coefficient a line, and each line
  is rounded on its own: to a sixteenth, and to a quarter of one. A line below 0 has its bits turned
  round without one being added. The lowest bit of the square's coefficient is a line of its own.
- `t` goes into its square without its two lowest bits, and the first 12 bits are kept of that.

A power of two gives an exact one. In one of six places the nearest 32-bit float would be another one.

The depth is even over the screen. The depth bias is added at each corner: so many units of the
last bit that a 32-bit float of that corner's depth has; then the slope factor times the sum of the
two slopes, whichever way they go. What is below 0 is 0.

### Values between the corners

Each value, times 1 / w at its corner, changes evenly over the screen, and so does 1 / w. For each
tile of 32 x 32 pixels the chip has three numbers of both: the value at the tile's upper left corner,
and the steps to the next pixel across and down (`src/hw/gpu/planes.cpp`, `TilePlane`).

- All three are products with the reciprocal of the triangle's area, which is a table's: 64
  parabolas, cut to 21 bits. It is exact if the area is a power of two.
- The start is rounded to 24 bits before that product and after it. The steps are rounded to 16
  bits, and no bit of them lies more than 25 below the start's first one.
- At a pixel's middle the sum of the three is cut, not rounded, to a number with 16 bits. So a value
  that is 0.5 at all corners is `3EFFFF00` in most triangles, and white is often a step below 1.
- The value over the one of 1 / w is what the program is given: again a table for the reciprocal, with
  three pieces for each 16th, and a product whose lowest columns are left out
  (`find_divisors` and `divide` in `src/hw/gpu/lanes.cpp`). Without the viewport the fourth coordinate
  is taken as 1 / w, and the places are not divided by it.
- Where there is no number the program is given `7FFFFF00`.

The depth goes another way: its start in a tile and its steps are the exact ones, rounded to 24 bits,
and the sum at a pixel is cut to 24.

`gpu_picture_to_the_bit` holds whole triangles from a dev kit, and `gpu_lanes` the parts.

### Lines

A line list (shape 1) needs the polygon mode *Line* (1) in the depth word: libgxm's debug checks
ask for exactly that. Two indices are a line, one that is left over is dropped. A line is cut at
the near plane like a triangle. Across the longer of its two ways (x if both are alike) it has as
many pixels as it is wide (1 to 16), with the same values.

Along that way each pixel has a diamond round its middle, half a pixel to each corner. A line
begins at the pixel in whose diamond its first end lies, or at the next one that it reaches, and
ends before the pixel in whose diamond the second end lies. With bit 19 of the depth word that one
is filled as well. In fact the ends are moved, back or on by half a pixel, along the line, and
rounded to 1/16 again; the line then has the samples between them, the one right at the lower end
too, that at the upper end not. So with several samples a pixel the ends are cut sample by sample.
The values are those of the ends as given, the depth is even between the moved ones.

Lines and points are always seen from the front: no side is culled, and with two-sided drawing the
words of the front count. A depth bias works as for a triangle.

### Points

A point list (shape 2) has polygon mode 2, 3 or 4: what tells the place in the point goes up, is
always 0, or goes down. A program gets that place instead of the first texture coordinates: bit 30
of an iterator's word for the value, bit 10 for a texture. A point is a square round its corner, as
wide as its vertex says; one narrower than a pixel is a pixel wide, one wider than 511 is 511 wide. A
vertex program that gives no size stops. In a point at a triangle's corner the place is always 0.

### Triangles as their sides or corners

Polygon mode 5 draws a triangle's sides as lines, mode 6 its corners as points, in the way that the
triangle goes round, if it is not culled. The width of either is in bits 31:28 of the depth word,
less one. The values are those that the triangle has at that place, not those of the ends. A
triangle whose corners are three on one line is drawn so too; one with two corners in the same place
is not.

### Samples

Word 142 of a command is `0xC0000000` for four samples a pixel. Word 165 has the places of the
samples in sixteenths of a pixel, four bits across and four down for each: `0x88` for one in the
middle, `0xCC44` for two, at (4, 4) and (12, 12), and `0xEAA26E26` for four. `0x40000000` in word
142 is two samples. Bit 22 of the instruction that ends the program for the end of a
tile gives memory the mean of the samples. Each sample has its own depth, stencil and colour. A
pixel is shaded once, at its middle, as long as the colours that are there already are the same
in all its samples, and else once for each, with the same values.

A value, or a texture's place, that is asked for inside the shape (bits 16 and 4 of an iterator's
word) is taken at the first covered sample in the order 1, 2, 3, 0, and at the middle if all four
are covered. A sample that the depth test hides is not covered, if the test comes before the
program. A pixel that is there only for its neighbours' slopes takes sample 1. The order of two
samples was not measured.

Tested by the `gpu_*` tests in `tests/tests_gpu.cpp`, `tests/tests_gpu_draw.cpp` and
`tests/tests_gpu_textures.cpp`, and by `tests/tests_usse.cpp`.

## Pass types, depth in memory and the other states of a primitive

- Discard and depth replace: the pixel program runs first, then depth and stencil are tested
  for the pixels that it did not kill, with its depth where it gave one.
- Mask update: the covered samples take bit 25 of the stencil word as their mask, without any
  test. A sample without a mask is not drawn.
- Depth, stencil and mask are loaded before a tile and stored after it, as the control word
  says (`src/hw/gpu/surface.cpp`): bit 1 load, bit 2 store, bits 3-10 the stride in 32 sample
  tiles less one, bit 12 and 16 tiled, bits 13-15 and 17-19 the planes (stencil, depth, mask),
  bit 20 enabled, bits 21-23 and 24-26 the depth's type (float, packed with stencil, 16 bit).
- Depth of 16 and 24 bits is cut off, not rounded; the largest number stands for 1.
- Only those parts of 32 x 32 samples are stored in which there is some shape, if only at its edge
  and whether or not it has a pixel there. The others stay as they are in memory.
- Two-sided drawing takes the back words for faces that run against the clock.
- Visibility counts the samples that pass, into the first core's table. On a kit all four cores
  count, each its own; the sum is the same.

## Which thread does what

For the console a scene takes the time that the chip would need ("What takes how long"), however
long the host does. Its geometry is read when that part begins, its picture is in memory from the
moment that part begins, and both are told when they end. On the host it is drawn while the console
goes on (`src/hw/gpu/renderer.cpp`), and nobody can tell:

- The thread that runs the console reads the commands, runs the vertex programs (large draws
  in groups of 64 on up to 8 threads) and looks up what the pixels need.
- Another thread sets up the triangles and shares the tiles out among up to 24 workers. A third one
  does that alone for pictures of up to four tiles, so that they need not wait for a large one: the
  home screen makes shapes from what a picture of 64 x 64 holds. Each takes its pictures in the order
  in which they were asked for, but a picture waits for every earlier one that writes what it reads
  or writes, that reads what it writes, or that has a texture which it changes
  (`gpu_picture_apart_small`).
- The pages that a picture is drawn to are closed until it is drawn (`src/core/ram_gate.h`):
  whoever touches one, emulated processor or device, waits.
- A texture with closed pages, because it is still being drawn, is left to the drawing thread,
  which finds it finished when its turn comes. Of its open pages that thread gets a copy.
- What fails there is thrown when the frame after the next begins, always the same one.

## How a program runs

A program runs for up to 64 vertices or pixels (lanes) at once.

- The pixels of a triangle in a tile are taken together, from all its lines, for they do not lie
  over each other. They come in eights of a line, only those of which something is covered.
  Where a program needs the neighbours of a pixel, for slopes and for the levels of textures,
  they come in pieces of 8 x 2 instead: 16 lanes, the upper line, then the lower one.
  The slopes of such a group are those of each square of 2 x 2: across from its upper line, down
  from its left column, the same for all four.
  A vertex has no neighbours. Its slopes are those of four vertices that follow each other, as if
  they were such a square, and the level of a texture is 0.
- With AVX2 the common instructions go eight lanes at a time (`usse_eights.cpp`), two 16-bit
  floats of one register at once. Where the operands are is looked up when the program is read.
  Textures are read in the same way (`texture_eights.cpp`), and so are the values between the
  corners, the depth test and the samples' mean (`lanes.cpp`).
- What follows from constants alone is worked out once for each draw (`UsseMachine::settle`). A
  program that gives one colour does not run at all.
- Sums, products and functions of 32-bit floats are the chip's own, see below. Of 16-bit floats `log2`
  and `exp2` are series of ours, sums and products in one order: the C library's differ in the last
  place from processor to processor.
- 32-bit floats smaller than a normal number are 0, given or taken; a move hands them on. A result
  that is not a number is always `0x7FFFFFFF`. The smaller and the larger of two know -0 from 0; if
  one is not a number they are the other.
- A number that is made whole is rounded to the nearest, the even one of two; what is not a number is
  0. The compiler makes `(int)` for an index of such a step, so that 7.6 is 8 there.
- Shifts by more bits than there are leave nothing, or the sign. Whole numbers of 16 bits are
  worked on by halves, each by itself.
- Which core and which pipe a program runs in it can ask for by a constant. Both are 0 here, where
  there is one of each.
- A result of 16 bits is worked out in full and rounded to the nearest, to the even one of two. What
  is 65,536 or more is the largest number, `0x7BFF`; an infinity stays one, and what only rounds up to
  65,536 becomes one. What is not a number is `0x7FFF` with its sign; a move leaves it as it is.
- Not so for what a texture or the corners give: there what is too large is infinite, and what is not
  a number is `0x7FFF` without a sign.

### What a shader makes of 32-bit floats

The chip's sums, products and functions are not the nearest floats that a PC gives. They follow
simple rules, which `src/hw/gpu/chip_floats.h` has for one number and for eight at a time; with them
some 38 million results of a dev kit are the same to the bit.

- **Sum.** Both mantissas get one bit more, the smaller number is moved to the larger one's exponent and
  what falls off is lost. The rest is added exactly and cut to 24 bits, not rounded.
- **Product.** The rows of the multiplier are not added in full: each row, one for each bit of the first
  factor's low 18, is rounded to a multiple of 2^18 by itself. Their sum is rounded as if the product
  of the mantissas were below 2; if it is above, the one bit too many is cut. So `a * b` and `b * a`
  can differ.
- **Multiply and add** is such a product and then such a sum.
- **Dot product.** Two to four products with four bits more each, moved to the largest one's exponent,
  added exactly and cut once.
- **Reciprocal, reciprocal root, `log2`, `exp2`.** Parabolas from tables: 128 pieces of 1 to 2 for the
  reciprocal, 64 each of 1 to 2 and of 2 to 4 for the root, 64 for the other two. The square is that of
  the place in the piece without its two lowest bits. All coefficients are whole numbers, and each
  result is rounded once. The reciprocal of a power of two is exact, so is the root of a power of four,
  but `log2(4)` is `0x40000001`.
- `log2` of numbers below 1, and `exp2` of numbers below 0, are made by turning all bits round, without
  adding one: so they are a step off where a whole number would be exact, but for `exp2` of a negative
  power of two.
- A division, a square root, a sine are programs of the compiler's, made of these.

`gpu_shader_floats` holds hashes of what the dev kit gave.

## What takes how long

Three more programs of our own on the dev kit had the GPU draw some 240 different scenes and do 40
transfers, and took the time until each was reported done: the geometry of a scene, its picture, and
the transfer. The formulas of `gpu_time.cpp` were fitted to that. They are off by 4 to 5 % in the mean.
All was measured with one setting: GPU 111 MHz, what its cores share 111, bus 222, ARM 333. In
clocks of the GPU:

| | |
|---|---|
| Geometry, whatever is drawn | 30,000, and 25.5 for each tile that the picture would have with its sides rounded up to powers of two, less 1,800. With samples 20.5 for each, of the picture in samples |
| Each tile that a shape touches | 11.5 |
| A draw | the largest of 95, 6.9 a shape, and 2.9 a shape + the vertices x a quarter of the program's instructions (at least 7). 75 more if its state is not that of the draw before |
| A picture, whatever is drawn | 37,700, and 29 for each tile and sample |
| A pixel that a program runs for | a fifteenth of its instructions, 1.6 more if it works out where it reads, 1.7 if it decides which pixels stay or how deep they are, 0.2 if what is behind shows; at least 1.45, and 1.8 for each texture |
| Bytes of textures | 1/36 each |
| A shape in the picture | 3 |
| A pixel of the background | 0.096 |
| Each pixel of the picture | 0.21 if its depth goes to memory, 0.165 if it comes from there, 0.105 for colours of 64 bits |
| A transfer | 8,000, and for each pixel 0.0625 a byte to fill, 0.03 + 0.063 a byte to copy, 0.5 for each one read to halve |

- The four cores share the vertices in portions of 1,024 shapes, across draws; the busiest one counts.
  A draw of fewer than 32 shapes does not count for a portion.
- A vertex that is among the last twelve that were fetched is not fetched again.
- What opaque shapes cover is worked out once, in whatever order they come: together they never count
  for more than the picture has pixels.
- Geometry, pixels and transfers go on at the same time (`gpu_parts.cpp`). Beside a picture the
  geometry of the next scene gets 55,000 clocks far and then stands still until the picture is done;
  a transfer takes twice its time.

Not exact: a thousand and more draws of one triangle with a long program take 50 to 65 % longer here
than on the chip, sixteen opaque layers 41 % less. Which pixels a shape covers is estimated from its
corners and not counted, for the console must not wait for the host's drawing. Assumed: that all of it
goes with the GPU's clock at every setting, memory too; no other one was measured. The clock is
the register `0x3010` of the [pervasive block](pervasive.md). The home screen's own library lowers
it to 41 MHz between a finished picture and the next refresh.

Tested by `gpu_time_as_measured` (against numbers from the kit), `gpu_time_vertices_fetched`,
`gpu_parts_together`, `gpu_time_of_pictures` and `gpu_time_kick`.

## What was measured

In December 2026 sixteen programs of our own ran on a dev kit with modified firmware and wrote down
what its GPU gives: textures, transfers, the arithmetic of the shaders,
triangles, lines and points at odd places, two and four samples, depth with a bias, and the formats
of colour surfaces. The same was then done here and compared. What this file says of mixing,
rounding, lines, points, facing, samples, bias and special values is what that showed. What still
differs:

- Values between the corners are the same at 98 of 100 pixels, or at 90 where w changes; the others are
  mostly a step of their 16 bits off. Where a texture is read, no texel was another one.
- A depth of 32 bits is off, mostly by a step, at 20 of 100 pixels, and with the viewport at 29. One of
  16 bits is off at about 1 of 1,000.
- The 1 / w of a corner: 109 of 643,000 are a step off, all of them where what the square of `t` loses
  is just below a whole step.
- Of a triangle that is cut at the near or the far plane, the values are the same at 90 to 94 of 100
  pixels, as wherever w changes. In nine that reach far out of the picture 7 to 87 of 100 are off, by
  0.0003 at most for values from 0 to 2. Two of those lack two or three pixels at an edge, and two have
  one too many.
- The place of a line's moved end is one sixteenth of a pixel off for a few slanted lines: 2 or 3
  pixels of 1,090.
- The level of a texture is a step of 1/64 off at 12 of 14,644 pixels of cube maps.
- A 16-bit float that is not a number keeps its bits when a program moves it on the chip (`7C01`);
  here it becomes `7E01`.

### What is not done again

Most programs draw the same picture sixty times a second, or nearly the same.

- `KeptTiles` (`kept_tiles.h`) has for each place on the screen up to eight tiles that were drawn
  there, each with all that its colours follow from: what the picture's tiles share (samples, the
  start of depth, stencil and mask), the tile's colours after the background, and for each triangle
  its places, planes and values and the numbers of its program and textures. All of it is compared,
  not only a hash. A tile is kept when it comes for the second time. Past 128 MiB in all, everything
  is forgotten before the next picture (`gpu_kept_tiles_limit`). Left out are tiles that leave more
  than colours (depth or stencil in memory, counts of what is visible) and programs that read
  memory.
- A texture gets a new number whenever its memory has changed (it is compared for every picture,
  as before), a program when its words or its uniforms have. `ProgramCache` (`programs.h`) finds a
  program by its words, for drivers copy the same one to another place for each picture.
- The usual background is what the target held before. It is read from the surface itself, tile
  by tile, and not made into a texture first. If its program only hands it on, it does not run.

`gpu_picture_again` changes one thing at a time about a picture that is kept and compares with a
renderer that has never drawn before.

The plain way gives the same bits, and stays for everything else and for processors without
AVX2. `gpu_usse_eights_agree` compares both for some 18,000 made-up instructions of all formats,
`gpu_usse_settled` programs before and after `settle`, `gpu_picture_same_every_way` whole
pictures with 1 and 16 threads, with and without AVX2.

What it takes, as processor cycles for a scene (millions, scenes recorded with 2f66450 and replayed
on one thread, the least of three runs in turns on a busy computer, December 2026; the middle of
the three is up to 10 % more). "First" is the plain way that there was before AVX2, from other
recordings:

| | first | before | now | of it the console's thread, before | now |
|---|---|---|---|---|---|
| Home screen | 156 | 34.6 | 26.4 | 3.7 | 1.8 |
| A Live Area | 55 | 25.7 | 19.5 | 3.6 | 1.6 |
| Settings | 63 | 29.3 | 5.8 | 5.5 | 1.1 |
| Browser | 59 | 30.1 | 5.9 | 5.3 | 1.2 |
| Camera | - | 21.1 | 6.0 | 5.5 | 1.0 |

With many threads all of them together need more, some 10 million for a scene with 24: each has
to fill its own caches.

On the home screen nearly all of the cost is in two pictures of the eight of a frame, one with
some 11,000 small triangles and one with 4,000 and four samples a pixel, which move. Reading
textures between their pixels and sums of 16-bit floats are the largest parts there, the rest is
spread thin. In the others it is mostly waiting for memory: the old and the new pixels of each tile.
Pixels that are drawn over later are up to half of all, but nearly all of those are the cheap
copy of a background: to find and skip them does not pay.

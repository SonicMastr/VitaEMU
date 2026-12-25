# The display: IFTU, DSI and the panel

A picture goes from memory through an **IFTU**, which fetches, scales and converts it, and a
**DSI** head, which gives it its timing, to the panel. Sources: the henkaku wiki's pages on
the IFTU and DSI registers, and runs of the 3.65 firmware.

## IFTU

`0xE5020000` feeds the built-in panel, `0xE5030000` HDMI; each has two planes, at `+0x0000`
and `+0x1000`, and what puts them together at `+0x2000`. `0xE5040000` is the converter: it
writes to memory again. Interrupts: 204 and 205, 206 and 207, 255.

A plane:

| Offset | |
|---|---|
| `0x04` | read: bit 1 the bank being shown, bits 0 and 8 a picture is on its way |
| `0x40`, `0x50` | status, interrupts on. Bit 0: a picture has begun |
| `0x58` | `0x108`, always |
| `0x80`-`0x88` | background, three components of 10 bits, a colour of the source's kind (`STANDINS.md`, 253) |
| `0x8C` | alpha for the whole plane, 0-255; the alpha of all that the converter writes. Plane A is always opaque: another alpha for it stops |
| `0x90` | a mode for fields that no driver asks for: stops when the converter is started |
| `0xA0` | bit 0: use each pixel's own alpha instead. Only for plane B, stops elsewhere |
| `0x104`-`0x12C` | the matrix for a source of Y, Cb and Cr: what is taken off Y, and off Cb and Cr, then nine coefficients of 12 bits, 512 is 1 |
| `0x130`-`0x168` | the matrix for a source of red, green and blue: what is added, nine coefficients, limits |
| `0x100` | where a colour sample lies that stands for two pixels of a row: 0 in the middle between them (JPEG, camera), 1 on the first (video). [Below](#what-the-converter-does) |
| `0x180` | bit 0: smooth when scaled, and between the samples of the colours |
| `0x200`, `0x300` | two banks, of which the next picture takes the one chosen at `+0x2010` or `+0x2018` |

A bank has the addresses of up to three planes of memory (`0x00`), format, width and height
(`0x40`-`0x48`), "off" (`0x4C` bit 0), what lies between rows (`0x54`, `0x58`), how much is cut
off each side (`0x60`-`0x6C`), the same for what comes out (`0x80`, `0xA0`-`0xB8`), the step
from pixel to pixel in 16.16 (`0xC0`, `0xC4`), where it goes on the background (`0xC8`,
`0xCC`) and where in the source it begins, in 256ths of a pixel (`0xD0`, `0xD4`; `STANDINS.md`, 252).
The three words at `0x20` have no meaning: the codec driver leaves them unset. So are the second and third address
of a format with one plane. The converter with both steps 0 writes nothing and is done.

Formats: `0x1`-`0x80` packed RGB of 16 and 32 bits, `0x100` three planes of RGB, `0x1000`-`0x8000`
packed YCbCr, `0x10000`, `0x20000` and `0x200000` in planes. A matrix is used
only between a format of RGB and one of YCbCr (`STANDINS.md`, 233). The names some have for `0x1000`-`0x8000` say
"multiplied", as if by the alpha. They are not: on a console they took and left the matrix as those of YCbCr do.
The display driver also has a panel's target as `0x2000`, for a picture of RGB: so each picture goes through the matrix at `0x130`,
which has the brightness and the range of a television in it. A target with red and blue in each other's places
(`0x1000`, `0x4000`), which a kernel module could ask for, stops. `0x80180000`, which the driver lets through, is asked for by nobody, and stops.

| Who | From | To | Matrix |
|---|---|---|---|
| display, head 0 | `0x10`; from a kernel module also `0x20`, `0x80`, `0x1000`, `0x4000`; from a program also `0x40`, `0x2000`, `0x8000` | `0x2000` | `0x130`: ones; `0x104`: from YCbCr (`STANDINS.md`, 251) |
| display, head 1 (HDMI) | as head 0 | one of YCbCr's kind | `0x130`: black at 16, white at 235 |
| display, PSP | `0x10`, `0x4` | `0x2000` | the same |
| display, a copy of a program's picture | what it shows | any packed one of 32 bits | what is there from before |
| codecs | `0x80140000`, `0x80020000`, `0x10000`, `0x20000`, `0x1`, `0x4`, `0x10`, `0x20` | the same but the first, and `0x80010000`, which stops | both |
| JPEG | `0x20000`, `0x200000`; `0x10`, `0x20` | `0x1`, `0x4`, `0x10`, `0x20`; `0x20000`, `0x200000` | one of the two |
| camera | `0x200000` | `0x20000`, `0x10`, `0x20` | both |

The word at `0x00` starts the converter: 1 for the whole picture, 5 for its upper field, 13 for the lower. The last two are for
pictures of the VIP from an interlaced film, which the codec driver has made into two pictures of half the height, the
field that comes first in the film before the other ([below](#what-the-converter-does); `STANDINS.md`, 250). A value of a
register that no driver writes stops the run, by its name.

Format `0x80020000` is macroblock by macroblock, as Venezia's codecs have their pictures: 256 bytes of
luma for each, and in the second plane 64 of Cb and 64 of Cr (`STANDINS.md`, 190).

Format `0x80140000` is a picture in the VIP's work memory, seen by columns ([vip.md](vip.md)); its first
pixel is at the lowest address for the VIP's cores, which is the last byte of 8 here.

### What the converter does

Measured on a dev kit with modified firmware, by programs of our own that gave the libraries of video and
JPEG pictures of noise: four matrices each way, 4:2:0 and 4:2:2, natural size and 21 others, from a quarter to four times.
The model below gave every byte of some 180 pictures. `iftu_as_on_a_kit` repeats 54 of them and compares hashes.

1. **In.** Components become 10 bits by repeating their top bits below (`v << 2 | v >> 6` for 8 bits).
2. **Scale.** Sample *n* of a row is at `n * step` of the source, so the first is on the first, not middle on
   middle. That place is rounded to 256ths of a sample: `p = (n * step + 128) >> 8`, neighbours `p >> 8` and the
   next, share `p & 255`; at the edge the last is taken again. Across and down are one product of 16 fraction bits,
   which are cut off. The driver's step is `(source << 16) / target`, cut off too. So half the size is every second
   pixel, and nothing of those between.
3. **Colours** that stand for two pixels are worked out for each pixel in that same step, never repeated:
   `p = (n * step + 256) >> 9` if the sample lies on the first of the two, `(n * step - 0x8000 + 256) >> 9` if between them.
   Down it is always between. So at natural size a row of video has them as they are and half and half in turn; JPEG
   has 3/4 of the nearer and 1/4 of the other.
4. **Matrix.** From YCbCr: the offsets come off, Y is not less than 0 after that, and the sum of the products is
   `(sum + 256) >> 9`, within 0 to 1023. From RGB: the same sum, then the offset, then the limits.
5. **Out.** Two bits, or more for the formats of 16 bits, are cut off. Fewer colours: the first of two pixels if the
   sample lies on it, else `(a + b) >> 1`; then the same of two rows.
6. **One field.** All of the above is done with the lines of both fields, as if nothing were interlaced. Only then every
   other line is written, one after another: 0, 2, ... for the upper field, 1, 3, ... for the lower, and the same of the
   rows of colours. So at any other height than the film's own, a field has something of the other's lines in it.
   Measured with interlaced films of our own, whose macroblocks are plain samples: 38 films in eight sizes, both orders,
   every byte. `iftu_fields_as_on_a_kit` has 26 of the fields.

From YCbCr to YCbCr at natural size the colours are not touched, though steps 3 and 5 would blur them.

At `+0x2000`: bit 0 of the first word switches the head on, bit 0 of `+0x04` blends, and
`+0x20` says how (`STANDINS.md`, 99). Bits 2 and 4 of `+0x04` have plane A and B fetched field by field, for a
head with fields; both together are the whole picture again. For plane B over plane A, with alpha *a*:

| `+0x20` | Result | Who |
|---|---|---|
| 4 | B·a + A·(1-a) | the boot logo, which raises *a* step by step |
| 2 | B + A·(1-a) | the shell's layer |
| 0 | as 4 (`STANDINS.md`, 343) | the shell's layer with "Invert Colors" |

"Invert Colors" (Settings, Accessibility) is no part of the panel: the display driver gives both planes a matrix at `0x130`
of -1, with the most that a colour can be added, and the shell changes the way from 2 to 0.

The kernel's logo fades in over 86 pictures, and each step writes 4 and the next *a*. The shell writes 2 once, when
it starts. If it does so before the fade is over, the next step puts 4 back, *a* ends at 1, and nobody writes 2 again:
the shell's layer then hides plane A, which is every application with a display of its own. A console's start must be
slow enough for this not to happen (an inference: applications do show there); here it depends on the time that storage and signature checks take
(`STANDINS.md`, 358 to 360; `kernel_second_boot`).

## DSI

Head 0 at `0xE5050000` (interrupt 213) is the panel's, head 1 at `0xE5060000` (210) HDMI's, with a
clock of its own ([hdmi.md](hdmi.md)).

| Offset | |
|---|---|
| `0x000` | control: 0 stops, 1-4 start |
| `0x008`, `0x00C` | clocks in a line, lines in a picture |
| `0x01C` | first and last line that show |
| `0x040` | the line at which the IFTU begins to fetch |
| `0x04C` | where it is: line, column, and bit 31 while it shows |
| `0x050`, `0x054` | status, interrupts on |
| `0x05C`, `0x060`, `0x06C` | three places in the picture that set bits 1, 2 and 3 of the status |
| `0x500`-`0x51C` | programs for the link |

The events come at their places in simulated time, for the panel 59.9 pictures a second
(`STANDINS.md`, 98).

## The panel

An OLED panel by its command side: SPI controller 2, units of nine bits, the first of them 0
for a command and 1 for a parameter. It shows what comes over DSI once it is awake (`0x11`)
and on (`0x29`). GPIO 0 pin 0 is its reset. What sets brightness or colour is taken and
changes nothing; an unknown command stops the run.

`vitaemu run --picture FILE` writes what the panel shows at the end of a run, `--window` shows it. Both are
copies made as a picture begins. The home screen has two buffers, and draws the next picture into the one just shown
as soon as its last line is out: in the millisecond before the next one begins, its memory holds half a picture.

## OLED or LCD

The later handhelds have an LCD. VitaEMU has none, because no console it can be has one. This is
how the firmware chooses, read in the 3.65 development kit's own modules.

`psp2bootconfig` loads one of the two drivers, before any of them has seen a panel: `lcd` when bit
0 or bit 3 of the first byte of the **second hardware info** is set, `oled` otherwise. No other module in `os0` names
either file, `lcd` does not start beside `oled`, and `oled` without its panel does not hand over
to `lcd`. No DIP switch takes part. The second hardware info is 16 bytes that second_loader asks
the syscon for (command `0x0006`) and leaves in the KBL parameters at `+0xE8`; when the syscon refuses, they are 0.

So the panel is a property of the syscon's firmware, and that belongs to a board:

- The 3.65 update for development kits has syscon firmware for `0x00102603`, `0x00415200`,
  `0x00416000` (the board VitaEMU is) and `0x00601000`. In all four, command 6 is missing from the
  table of commands, and bit 5 of the hardware info ("there is a second") is clear. The first
  three, run here, answer it with `0x3F`, no such command; the last writes a register (`0xFFFAB`)
  that our board does not have, and stops. `ernie_real_no_lcd_board` shows it.
- The boards with an LCD are USS-1001 and USS-1002 (hardware info `0x0080xxxx` and
  `0x0082xxxx`). The kit's update has no firmware for them, so the flash of such a syscon could
  not be filled.

An answer to command 6 that the board's firmware does not give would bring up the LCD driver, and
be a console that does not exist. What a real one needs first:

| | Fat consoles and kits | USS boards |
|---|---|---|
| Syscon | 78K0R/Kx3, 256 KiB of flash | RL78/G13, 384 KiB: other instructions, timers, serial units, pins; its firmware from an update for these boards |
| Power | the chips in [board-power.md](board-power.md) | another power controller (MB44C032, by the wiki) |
| Motion | the sensor board's own processor | USS-1002: none, the ARM reads the sensors itself |
| Connector | multi connector | micro-USB: other syscon commands for what is plugged in, and other settings of the USB port |
| Also different by the board number | | speed of I2C, memory card's voltage, LEDs, codec's settings, Bluetooth, remote control |

What the LCD itself would be, for whoever gets that far. The driver also uses SPI controller 2 with nine
bits, but there are two reset pins, GPIO 0 pin 0 and GPIO 1 pin 7. The answer to `0xA1` has 0 for the supplier, then a revision that picks one
of three scripts (below `0x25`, below `0x32`, above), then `0xFF`. The commands are `0x0A`,
`0x10`, `0x11`, `0x28`, `0x29`, `0xA1` and, between two `0xB0`, `0xB8`, `0xBB`, `0xC0` and `0xC9`. The
backlight is a chip at `0xC8` on I2C bus 1, not the PWM block: register 5 is the level, raised in steps of
64 every 16 ms, register 14 switches it on. DSI has 1120 clocks in a line and 585 lines, where the OLED has 1050 and 594 (the wiki).

Tested by `picture_formats`, `iftu_planes`, `iftu_quick_planes`, `iftu_mixes`, `iftu_converts`, `iftu_matrices`,
`iftu_kinds`, `iftu_fields`, `iftu_places`, `iftu_colours`, `iftu_as_on_a_kit`, `iftu_fields_as_on_a_kit`, `iftu_values`, `dsi_timing`, `oled_panel_commands`,
`png_layout` and `ernie_real_no_lcd_board`.

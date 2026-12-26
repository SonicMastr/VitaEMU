# The touch panels

Two Atmel maXTouch controllers behind the **syscon's** serial channel 2, the front one
selected by its pin P0.1 and the back one by P0.0. The syscon's own code finds their objects
and reads them; the SoC gets the touches from the syscon. The Cmep and the ARM never see
these chips.

An exchange is two bytes with twice the register's address, bit 0 set for a read, then data.
At 0 is a block of seven bytes that says what the chip is and how many objects it has, then
six bytes for each object: type, address, size less one, instances less one, report IDs. A
checksum of three bytes follows, which is 0 and which nobody checks.

`TouchPanel` has one of each object that the syscon looks for (types 6, 7, 9, 18, 20, 22, 25,
28, 34, 38 and 51), with sizes that hold what it reads and writes (`STANDINS.md`, 101). A
command is done at once. The report, in object 34, has eight fingers of six bytes from
`+0x0E`: id, or `0x80` for none, x and y of 11 bits, force.

The SoC's driver reads six fingers of the front and four of the back. On the front the points are those of the picture, two
to a dot: 0-1919 and 0-1087. The pad on the back is as wide but not as high: its lines are 0-781, and the driver adds 108
to put them where they are behind the picture.

`ErnieBoard::set_controls` moves the fingers, `Controls::front` and `Controls::back`, both in points of the picture; one
beside the pad on the back is taken to its edge. They come from the mouse in `--window` (`tools/vitaemu/mouse_fingers.h`) or
from an `--input` file. `ErnieBoard::touch(n)` gives either panel to a test.

With the 3.65 firmware two fingers zoom in the Browser and in Photos. Neither of them listens to the back, so what has been
seen of that pad is what the syscon's firmware says of it when it is asked.

Tested by `touch_panel_registers`, `ernie_real_touch`, `input_script_fingers` and `mouse_is_fingers`.

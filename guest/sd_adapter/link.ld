SECTIONS
{
    . = 0;
    .image : { KEEP(*(.head)) *(.text*) *(.rodata*) }
    /DISCARD/ : { *(*) }
}

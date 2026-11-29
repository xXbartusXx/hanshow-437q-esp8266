ENTRY(_start)
SECTIONS
{
    . = 0x840000;
    .text : { KEEP(*(.start)) *(.text*) *(.rodata*) }
    .bss (NOLOAD) : { *(.bss*) *(COMMON) }
    /DISCARD/ : { *(.comment*) *(.note*) }
    ASSERT(. <= 0x840E00, "RAM probe overlaps its mailbox")
}

SECTIONS
{
    . = 0x00010000;
    .text : { KEEP(*(.entry)) *(.text*) *(.rodata*) *(.data.rel.ro*) }
    . = 0x00100000;
    .data : { *(.data*) *(.bss*) *(COMMON) }
    /DISCARD/ : { *(.ARM.*) *(.comment) *(.note*) }
}

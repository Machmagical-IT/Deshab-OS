OUTPUT_FORMAT(elf32-i386)
ENTRY(_start)
SECTIONS
{
    . = 0x100000;
    .entry : { *(.entry) }
    .text  : { *(.text) *(.text.*) }
    .rodata : { *(.rodata) *(.rodata.*) }
    .data  : { *(.data) *(.data.*) }
    /* 4 MiB image window at 0x100000..0x500000 (stage2 loads only the
       actual kernel sector count, up to 8192 sectors).  Keep .bss in the
       next megabyte: 0x500000..0x600000, then page tables at 0x600000. */
    . = 0x00500000;
    .bss (NOLOAD) : { __bss_start = .; *(.bss) *(.bss.*) *(COMMON); __bss_end = .; }
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}

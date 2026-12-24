OUTPUT_FORMAT("elf32-i386")
ENTRY(app_entry)
SECTIONS
{
  . = 0x02000000;
  .text : { *(.text.entry) *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
}

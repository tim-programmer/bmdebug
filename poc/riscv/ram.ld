MEMORY { RAM (rwx) : ORIGIN = ORIGIN_OF_RAM, LENGTH = 64K }
ENTRY(_start)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS
{
  .text : { KEEP(*(.first)) *(.text*) *(.rodata*) *(.srodata*) . = ALIGN(4); } > RAM :text
  .data : { *(.data*) *(.sdata*) . = ALIGN(4); } > RAM :data
  .bss (NOLOAD) : {
    . = ALIGN(4); __bss_start__ = .;
    *(.bss*) *(.sbss*) *(COMMON)
    . = ALIGN(4); __bss_end__ = .;
  } > RAM :data
  .stack (NOLOAD) : { . = ALIGN(16); . += 4K; __stack_top__ = .; } > RAM :data
}

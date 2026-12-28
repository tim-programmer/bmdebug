/* Give ORIGIN_ on the command line. All programs use the same RAM. */
MEMORY { FLASH (rx) : ORIGIN = ORIGIN_, LENGTH = 64K
         RAM (rwx) : ORIGIN = 0x20020000, LENGTH = 60K
         KEPT (rw) : ORIGIN = 0x2002F000, LENGTH = 4K }
ENTRY(Reset_Handler)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); bss PT_LOAD FLAGS(6); }
SECTIONS
{
  .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH :text
  .data : { __data_start__ = .; KEEP(*(.data*)) . = ALIGN(4); __data_end__ = .; } > RAM AT> FLASH :data
  __data_load__ = LOADADDR(.data);
  .bss (NOLOAD) : { . = ALIGN(4); __bss_start__ = .; *(.bss*) *(COMMON) . = ALIGN(4); __bss_end__ = .; } > RAM :bss
  .stack (NOLOAD) : { . = ALIGN(8); . += 4K; __stack_top__ = .; } > RAM :bss
  .noinit (NOLOAD) : { KEEP(*(.noinit*)) } > KEPT :bss
}

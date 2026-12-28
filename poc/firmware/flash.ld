/* The same program in the MCXN947's flash, to test programming it. */
MEMORY { FLASH (rx) : ORIGIN = 0x10000000, LENGTH = 2M
         RAM (rwx) : ORIGIN = 0x20020000, LENGTH = 64K }
ENTRY(Reset_Handler)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); bss PT_LOAD FLAGS(6); }
SECTIONS
{
  .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH :text
  .ARM.exidx : { *(.ARM.exidx*) } > FLASH :text
  .data : { __data_start__ = .; KEEP(*(.data*)) . = ALIGN(4); __data_end__ = .; } > RAM AT> FLASH :data
  __data_load__ = LOADADDR(.data);
  .bss (NOLOAD) : {
    . = ALIGN(4); __bss_start__ = .;
    *(.bss*) *(COMMON)
    . = ALIGN(4); __bss_end__ = .;
  } > RAM :bss
  .stack (NOLOAD) : { . = ALIGN(8); __stack_limit__ = .; . += 4K; __stack_top__ = .; } > RAM :bss
}

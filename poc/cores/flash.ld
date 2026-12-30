/* Core 0 in the MCXN947's flash. It copies the program of core 1 to RAM. */
MEMORY { FLASH (rx) : ORIGIN = 0x10000000, LENGTH = 2M
         RAM (rwx) : ORIGIN = 0x20020000, LENGTH = 64K
         CORE1 (rwx) : ORIGIN = 0x20040000, LENGTH = 64K }
ENTRY(Reset_Handler)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); core1 PT_LOAD FLAGS(7); bss PT_LOAD FLAGS(6); }
SECTIONS
{
  .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH :text
  .ARM.exidx : { *(.ARM.exidx*) } > FLASH :text
  .data : { __data_start__ = .; KEEP(*(.data*)) . = ALIGN(4); __data_end__ = .; } > RAM AT> FLASH :data
  __data_load__ = LOADADDR(.data);
  .core1 : { __core1_start__ = .; KEEP(*(.core1)) . = ALIGN(4); __core1_end__ = .; } > CORE1 AT> FLASH :core1
  __core1_load__ = LOADADDR(.core1);
  .bss (NOLOAD) : {
    . = ALIGN(4); __bss_start__ = .;
    *(.bss*) *(COMMON)
    . = ALIGN(4); __bss_end__ = .;
  } > RAM :bss
  .stack (NOLOAD) : { . = ALIGN(8); __stack_limit__ = .; . += 4K; __stack_top__ = .; } > RAM :bss
}

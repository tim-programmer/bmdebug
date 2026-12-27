/* RAMD on the MCXN947: outside the ECC banks (A, B, X) and clear of the
   0x20018000 area the boot ROM uses. */
MEMORY { RAM (rwx) : ORIGIN = 0x20020000, LENGTH = 64K }
ENTRY(Reset_Handler)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }
SECTIONS
{
  .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) . = ALIGN(4); } > RAM :text
  .ARM.exidx : { *(.ARM.exidx*) } > RAM :text
  .data : { KEEP(*(.data*)) . = ALIGN(4); } > RAM :data
  .bss (NOLOAD) : {
    . = ALIGN(4); __bss_start__ = .;
    *(.bss*) *(COMMON)
    . = ALIGN(4); __bss_end__ = .;
  } > RAM :data
  .stack (NOLOAD) : { . = ALIGN(8); __stack_limit__ = .; . += 4K; __stack_top__ = .; } > RAM :data
}

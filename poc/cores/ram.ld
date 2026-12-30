/* Core 0 has RAMD on the MCXN947, and core 1 has RAMF: see the Makefile. */
MEMORY { RAM (rwx) : ORIGIN = ORIGIN_OF_RAM, LENGTH = 64K
         CORE1 (rwx) : ORIGIN = 0x20040000, LENGTH = 64K }
ENTRY(Reset_Handler)
PHDRS { text PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); core1 PT_LOAD FLAGS(7); }
SECTIONS
{
  .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) . = ALIGN(4); } > RAM :text
  .core1 : { KEEP(*(.core1)) } > CORE1 :core1
  .ARM.exidx : { *(.ARM.exidx*) } > RAM :text
  .data : { KEEP(*(.data*)) . = ALIGN(4); } > RAM :data
  .bss (NOLOAD) : {
    . = ALIGN(4); __bss_start__ = .;
    *(.bss*) *(COMMON)
    . = ALIGN(4); __bss_end__ = .;
  } > RAM :data
  .stack (NOLOAD) : { . = ALIGN(8); __stack_limit__ = .; . += 4K; __stack_top__ = .; } > RAM :data
}

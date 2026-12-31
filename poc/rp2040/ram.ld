MEMORY { RAM (rwx) : ORIGIN = 0x20000000, LENGTH = 64K }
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
  .stack (NOLOAD) : { . = ALIGN(8); . += 2K; __stack1_top__ = .; . += 2K; __stack_top__ = .; } > RAM :data
}

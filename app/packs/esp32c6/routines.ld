SECTIONS
{
  PrgCode 0 : { *(.text*) *(.rodata*) }
  DevDscr 0x10000 : { KEEP(*(DevDscr)) }
  /DISCARD/ : { *(.ARM.attributes) *(.comment) *(.ARM.exidx*) *(.data*) *(.bss*) }
}
ENTRY(Init)

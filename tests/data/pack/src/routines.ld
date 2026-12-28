ENTRY(Init)
SECTIONS
{
  PrgCode 0 : { KEEP(*(PrgCode)) }
  PrgData : { KEEP(*(PrgData)) }
  DevDscr : { KEEP(*(DevDscr)) }
  /DISCARD/ : { *(.ARM.*) *(.comment) *(.text*) }
}

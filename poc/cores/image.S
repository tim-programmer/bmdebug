/* The program for core 1, at the address that it is linked to. */
    .section .core1, "awx"
    .global g_core1
g_core1:
    .incbin "build/core1.bin"

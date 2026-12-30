/* SPDX-License-Identifier: MIT */
ENTRY(_start)
SECTIONS
{
    . = 0;
    .text : { *(.text.head) *(.text .text.*) }
    .rodata : ALIGN(64) { *(.rodata .rodata.*) }
    .rela.dyn : ALIGN(8) { __rela_start = .; *(.rela .rela.*) __rela_end = .; }
    .data : ALIGN(4096) { *(.data .data.*) *(.got .got.*) }
    .bss : ALIGN(4096) { *(.bss .bss.*) *(COMMON) . = ALIGN(4096); }
    __size = .;
    /DISCARD/ : { *(.dynsym) *(.dynstr) *(.hash) *(.gnu.hash) *(.dynamic) *(.interp) *(.comment) *(.note*) *(.eh_frame*) *(.ARM*) }
}

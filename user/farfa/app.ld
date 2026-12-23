/* A FarfaOS application: linked in the program window above 1 GiB
 * (USER_APP_BASE, include/kernel/mm/user_range.h), where it has room. */
ENTRY(_start)

SECTIONS
{
    . = 0x40000000;
    .text ALIGN(4K) : { *(.text .text.*) }
    .rodata ALIGN(4K) : { *(.rodata .rodata.*) }
    .data ALIGN(4K) : { *(.data .data.*) }
    .bss ALIGN(4K) : { *(.bss .bss.*) *(COMMON) }
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}

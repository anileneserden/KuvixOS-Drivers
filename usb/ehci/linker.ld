OUTPUT_FORMAT("elf64-x86-64")
ENTRY(driver_init)

SECTIONS
{
    . = 0x03010000;

    .text : ALIGN(16) {
        *(.text._start)
        *(.text*)
    }

    .rodata : ALIGN(16) {
        *(.rodata*)
    }

    .data : ALIGN(16) {
        *(.data*)
    }

    .bss (NOLOAD) : ALIGN(16) {
        *(.bss*)
        *(COMMON)
    }
}
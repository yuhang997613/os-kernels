/* weave-os-kernel linker script - low identity-mapped multiboot kernel.
 * Load base 1 MiB, same as the C port (-Wl,-Ttext=0x100000). */
ENTRY(_start)

SECTIONS {
    . = 0x100000;

    /* 32-bit boot code (entry jump + multiboot header + long-mode',
     * transition + page tables + GDT). The whole image is converted to a',
     * flat binary and loaded by qemu's multiboot scan at 0x100000. */
    .boot : {
        *(.boot)
    }

    .text : {
        *(.text .text.*)
    }

    .rodata : {
        *(.rodata .rodata.*)
    }

    .data : {
        *(.data .data.*)
    }

    .bss : {
        __bss_start = .;
        *(COMMON)
        *(.bss .bss.*)
        __bss_end = .;
    }

    /DISCARD/ : {
        *(.comment)
        *(.eh_frame)
        *(.note.gnu.property)
        *(.note*)
    }
}
OUTPUT_FORMAT("elf64-x86-64")
ENTRY(_start)

KERNEL_LMA = DEFINED(TINY_LMA) ? TINY_LMA : 0x00100000;
kernel_start_phys = KERNEL_LMA;
KERNEL_VMA = 0xFFFFFFFF80000000;

SECTIONS
{
    /* Physical load address for 32-bit Multiboot2 entry trampoline */
    . = KERNEL_LMA;

    .boot ALIGN(4K) : {
        KEEP(*(.multiboot))
        *(.boot_trampoline)
        *(.boot_data)
        *(.boot_bss)
    }

    /* Transition to higher-half kernel (-2GB) */
    . = . + KERNEL_VMA;

    .text ALIGN(4K) : AT(ADDR(.text) - KERNEL_VMA) {
        *(.text .text.*)
        kernel_text_end = .;
    }

    .rodata ALIGN(4K) : AT(ADDR(.rodata) - KERNEL_VMA) {
        *(.rodata .rodata.*)
        . = ALIGN(8);
        __drivers_early_start = .;
        KEEP(*(.drivers.early))
        __drivers_early_end = .;
        __drivers_late_start = .;
        KEEP(*(.drivers.late))
        __drivers_late_end = .;
        __filesystems_start = .;
        KEEP(*(.filesystems))
        __filesystems_end = .;
        . = ALIGN(8);
        __trace_sites_start = .;
        KEEP(*(.trace_sites))
        __trace_sites_end = .;
    }

    .data ALIGN(4K) : AT(ADDR(.data) - KERNEL_VMA) {
        *(.data .data.*)
    }

    .bss ALIGN(4K) : AT(ADDR(.bss) - KERNEL_VMA) {
        *(COMMON)
        *(.bss .bss.*)
        . = ALIGN(4K);
        kernel_end = .;
    }
    /* For boot/tiny_boot.s, which has to clear the .bss itself */
    kernel_end_phys = kernel_end - KERNEL_VMA;

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame)
    }
}

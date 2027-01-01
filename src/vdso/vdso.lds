/* One page, with the page of the clock in front of it */
SECTIONS
{
    PROVIDE_HIDDEN(clock_page = -4096);
    . = SIZEOF_HEADERS;
    .hash : { *(.hash) } :text
    .gnu.hash : { *(.gnu.hash) }
    .dynsym : { *(.dynsym) }
    .dynstr : { *(.dynstr) }
    .gnu.version : { *(.gnu.version) }
    .gnu.version_d : { *(.gnu.version_d) }
    .dynamic : { *(.dynamic) } :text :dynamic
    .rodata : { *(.rodata*) } :text
    .text : { *(.text*) }
    ASSERT(. <= 4096, "the vDSO does not fit into one page")
    /DISCARD/ : { *(.data*) *(.bss*) *(.note*) *(.comment) *(.eh_frame*) *(.got*) *(.plt*) *(.rela*) }
}
PHDRS
{
    text PT_LOAD FILEHDR PHDRS FLAGS(5);
    dynamic PT_DYNAMIC FLAGS(4);
}
VERSION
{
    LINUX_2.6 { global: __vdso_clock_gettime; __vdso_gettimeofday; __vdso_time; local: *; };
}

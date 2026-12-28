/*
 * Boot sector of the small build. GRUB alone needs more memory than the whole system
 * (docs/tiny.md), so this loads the kernel itself: it sits in the reserved sectors in front
 * of the FAT, from sector 1 on, and is read into low memory, where it stays.
 *
 * The kernel gets what GRUB would give it: a Multiboot2 information block, here with only
 * the memory map of the BIOS. Constants come from the Makefile:
 * KERNEL_SECTORS, KERNEL_LMA, BSS_START, BSS_END, KERNEL_ENTRY.
 */
.set INFO, 0x500        /* free BIOS memory below this sector */

.code16
.global _start
_start:
    jmp 1f
    nop
    .org 62             /* FAT parameters in between, filled in by mkfs */
1:  cli
    ljmp $0, $2f
2:  xor %ax, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov $0x7C00, %sp
    sti
    cld
    mov %dl, drive

    /* Read the kernel in pieces of 32 KB */
    mov $KERNEL_SECTORS, %bp
read:
    mov $64, %ax
    cmp %ax, %bp
    jae 3f
    mov %bp, %ax
3:  mov %ax, dap_count
    push %ax
    mov $0x42, %ah
    mov drive, %dl
    mov $dap, %si
    int $0x13
    pop %ax
    jc fail
    add %ax, dap_lba
    sub %ax, %bp
    shl $5, %ax         /* sectors to paragraphs */
    add %ax, dap_segment
    test %bp, %bp
    jnz read

    /* Memory map: E820 entries have the same layout as Multiboot2 ones */
    mov $INFO + 24, %di
    xor %ebx, %ebx
4:  mov $0xE820, %eax
    mov $0x534D4150, %edx
    mov $24, %ecx
    int $0x15
    jc 5f
    movl $0, 20(%di)
    add $24, %di
    test %ebx, %ebx
    jz 5f
    cmp $INFO + 24 + 32 * 24, %di
    jb 4b
5:  movzwl %di, %eax
    movl $0, (%di)      /* end tag */
    movl $8, 4(%di)
    sub $INFO + 8, %eax
    mov %eax, INFO + 12 /* size of the memory map tag */
    add $16, %eax
    mov %eax, INFO
    movl $0, INFO + 4
    movl $6, INFO + 8
    movl $24, INFO + 16
    movl $0, INFO + 20

    /* A20 gate, then 32-bit mode */
    in $0x92, %al
    or $2, %al
    and $0xFE, %al
    out %al, $0x92
    cli
    lgdt gdt_desc
    mov %cr0, %eax
    or $1, %al
    mov %eax, %cr0
    ljmp $8, $6f

fail:
    mov $message, %si
7:  lodsb
    test %al, %al
    jz 8f
    mov $0x0E, %ah
    xor %bx, %bx
    int $0x10
    jmp 7b
8:  hlt
    jmp 8b

.code32
6:  mov $16, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov %ax, %fs
    mov %ax, %gs
    mov $BSS_START, %edi
    mov $(BSS_END - BSS_START) / 4, %ecx
    xor %eax, %eax
    rep stosl
    mov $0x36D76289, %eax
    mov $INFO, %ebx
    mov $KERNEL_ENTRY, %ecx
    jmp *%ecx

.balign 4
gdt:
    .quad 0
    .quad 0x00CF9A000000FFFF
    .quad 0x00CF92000000FFFF
gdt_desc:
    .word . - gdt - 1
    .long gdt
.balign 4
dap:
    .word 16
dap_count:
    .word 0
    .word 0
dap_segment:
    .word KERNEL_LMA / 16
dap_lba:
    .quad 1
drive:
    .byte 0
message:
    .asciz "Disk error"

    .org 510
    .word 0xAA55

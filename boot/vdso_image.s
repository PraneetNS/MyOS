/* The library of src/vdso, as the program loader hands it out: one page */
.section .rodata
.balign 4096
.global vdso_image
vdso_image:
    .incbin "src/vdso/vdso.so"
.balign 4096

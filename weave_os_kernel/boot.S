# boot.S — 32-bit bare-metal boot (multiboot, qemu -kernel)
.set MB_MAGIC, 0x1BADB002
.set MB_FLAGS, 0x00000003
.set PROT_MODE_CSEG, 0x08
.set PROT_MODE_DSEG, 0x10
.align 4
.long MB_MAGIC
.long MB_FLAGS
.long -(MB_MAGIC + MB_FLAGS)
.code32
.globl _start
_start:
    cli
    lgdt gdtdesc
    ljmp $PROT_MODE_CSEG, $protected
protected:
    movw $PROT_MODE_DSEG, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    movl $0x80000, %esp
    call kmain
halt:
    hlt
    jmp halt
.align 8
gdt:
    .quad 0
    .quad 0x00cf9a000000ffff
    .quad 0x00cf92000000ffff
gdtdesc:
    .word gdtdesc - gdt - 1
    .long gdt

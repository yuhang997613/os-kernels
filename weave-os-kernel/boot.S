# boot.S - multiboot header + 32-bit entry + long-mode transition (GNU as).
# Port of weave_os_kernel/boot.S to x86_64: identity-maps the first 16 MiB
# (2 MiB pages) and far-jumps into 64-bit Rust kmain.
.set MB_MAGIC, 0x1BADB002
.set MB_FLAGS, 0x00000003

# Flat-binary multiboot layout: entry lands at load base 0x100000 (qemu
# boots non-ELF images at 0x100000), so the first bytes are a jump over the
# multiboot header which qemu scans for inside the first 8 KiB.
.section .boot, "ax"
.code32
.globl _start
_start:
    jmp 1f
    .align 4
mb_hdr:
    .long MB_MAGIC
    .long MB_FLAGS
    .long -(MB_MAGIC + MB_FLAGS)
1:
    cli
    cld
    /* ---- CPUID support check ---- */
    pushfl
    popl %eax
    movl %eax, %ecx
    xorl $0x200000, %eax
    pushl %eax
    popfl
    pushfl
    popl %eax
    xorl %ecx, %eax
    jz no_long
    /* ---- max cpuid leaf ---- */
    xorl %eax, %eax
    cpuid
    cmpl $1, %eax
    jb no_long
    /* ---- leaf 1: PAE (EDX.6) ---- */
    movl $1, %eax
    cpuid
    testl $0x40, %edx
    jz no_long
    /* ---- extended leaf: long mode (0x80000001 EDX.29) ---- */
    movl $0x80000000, %eax
    cpuid
    cmpl $0x80000001, %eax
    jb no_long
    movl $0x80000001, %eax
    cpuid
    testl $0x20000000, %edx
    jz no_long
    /* ---- CR4: PAE | OSFXSR | OSXMMEXCPT ---- */
    movl %cr4, %eax
    orl $0x620, %eax
    movl %eax, %cr4
    /* ---- CR3 = PML4 ---- */
    movl $pml4, %eax
    movl %eax, %cr3
    /* ---- EFER.LME ---- */
    movl $0xC0000080, %ecx
    rdmsr
    orl $0x100, %eax
    wrmsr
    /* ---- CR0.PG (enter long mode) ---- */
    movl %cr0, %eax
    orl $0x80000000, %eax
    movl %eax, %cr0
    /* ---- GDT + far jump into 64-bit code ---- */
    lgdt gdtdesc
    ljmp $0x08, $long_start

.code64
long_start:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    movabsq $boot_stack_top, %rsp
    xorq %rbp, %rbp
    call kmain
halt64:
    cli
    hlt
    jmp halt64
no_long:
    cli
    hlt
    jmp no_long

/* ---- static page tables: identity map 0..16 MiB (2 MiB pages) ---- */
.p2align 12
pml4:
    .quad pdpt + 0x3
    .fill 511, 8, 0
.p2align 12
pdpt:
    .quad pd0 + 0x3
    .fill 511, 8, 0
.p2align 12
pd0:
    .quad 0x0000000000000083  /* 0-2MB   */
    .quad 0x0000000000200083  /* 2-4MB   */
    .quad 0x0000000000400083  /* 4-6MB   */
    .quad 0x0000000000600083  /* 6-8MB   */
    .quad 0x0000000000800083  /* 8-10MB  */
    .quad 0x0000000000A00083  /* 10-12MB */
    .quad 0x0000000000C00083  /* 12-14MB */
    .quad 0x0000000000E00083  /* 14-16MB */
    .fill 504, 8, 0

/* ---- GDT: null / 64-bit code (L=1) / data ---- */
.align 8
gdt:
    .quad 0
    .quad 0x00AF9A000000FFFF
    .quad 0x00CF92000000FFFF
gdtdesc:
    .word gdtdesc - gdt - 1
    .quad gdt

/* ---- boot stack (16 KiB, bss) ---- */
.section .bss
.p2align 12
boot_stack:
    .skip 16384
boot_stack_top:
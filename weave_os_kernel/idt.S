# idt.S — ISR stubs + task switch helper
.code32
.macro ISR_NOERR n
.globl isr\n
isr\n:
    pusha
    push %ds
    push %es
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    pushl $\n
    call isr_handler
    add $4, %esp
    pop %es
    pop %ds
    popa
    iret
.endm
.macro ISR_ERR n
.globl isr\n
isr\n:
    pusha
    push %ds
    push %es
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    pushl $\n
    call isr_handler
    add $8, %esp
    pop %es
    pop %ds
    popa
    iret
.endm
ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR 8
ISR_NOERR 9
ISR_ERR 10
ISR_ERR 11
ISR_ERR 12
ISR_ERR 13
ISR_ERR 14
ISR_NOERR 15
ISR_NOERR 16
ISR_NOERR 17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_NOERR 21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_NOERR 29
ISR_NOERR 30
ISR_NOERR 31
ISR_NOERR 32
ISR_NOERR 33
ISR_NOERR 34
ISR_NOERR 35
ISR_NOERR 36
ISR_NOERR 37
ISR_NOERR 38
ISR_NOERR 39
ISR_NOERR 40
ISR_NOERR 41
ISR_NOERR 42
ISR_NOERR 43
ISR_NOERR 44
ISR_NOERR 45
ISR_NOERR 46
ISR_NOERR 47
/* ctx_switch_asm(old_sp_save, new_sp):
 * 保存所有被调用者保存寄存器 (含 EBP!) 到当前栈, 再切换到 new_sp。
 * 恢复时弹出目标任务的 EBP/EBX/ESI/EDI 后 ret —— 目标帧的返回地址
 * 指向其 isr_handler 内 ctx_switch_asm 之后的指令 (continuation)。
 * 旧实现只保存 ESP, 恢复后 EBP 仍是"切出者"的帧指针,
 * continuation 读写错误帧, leave;ret 返回到错误任务的 stub, 被抢占任务永不恢复。
 */
.globl ctx_switch_asm
ctx_switch_asm:
    pushl %ebp
    pushl %ebx
    pushl %esi
    pushl %edi
    movl 20(%esp), %eax     /* old_sp_save */
    movl %esp, (%eax)       /* *old_sp_save = esp (指向保存的 edi) */
    movl 24(%esp), %esp     /* new_sp */
    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret

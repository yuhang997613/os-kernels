// idt.rs — IDT + 8259 PIC + PIT 1 kHz + full-frame preemptive multitasking.
// Rust port of weave_os_kernel/{idt.c,idt.S} with a hardened 64-bit design:
// every interrupt/exception stub snapshots ALL GPRs + XMM0-15 + the iret
// frame into a TrapFrame on the interrupted task stack. The round-robin
// scheduler (10 ticks/slice) switches between tasks by swapping whole
// frames (frame_switch never returns; the resumed task iretq's straight
// back into its own code — no handler continuation chains).

use core::arch::global_asm;
use core::ptr;

use crate::io::{outb, rdtsc, serial_puts};
use crate::kb::kb_irq;

// ------------------------------------------------------------------
// ISR stubs, frame-switch trampoline, task entry, IDT fill
// ------------------------------------------------------------------

global_asm!(
    r#"
.macro ISR_NOERR n
.globl isr\n
isr\n:
    pushq $0
    pushq $\n
    jmp isr_common
.endm
.macro ISR_ERR n
.globl isr\n
isr\n:
    pushq $\n
    jmp isr_common
.endm

/* vectors with CPU-pushed error codes */
ISR_ERR 8
ISR_ERR 10
ISR_ERR 11
ISR_ERR 12
ISR_ERR 13
ISR_ERR 14
ISR_ERR 17
ISR_ERR 21
ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_NOERR 9
ISR_NOERR 15
ISR_NOERR 16
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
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
/* PIC IRQ0-15 -> vectors 32-47 */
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

/* default gate for uninstalled vectors (48..255) */
.globl isr_default
isr_default:
    pushq $0
    pushq $255
    jmp isr_common

/*
 * isr_common — full TrapFrame on the interrupted stack.
 * Layout (offsets from frame base = rsp after xmm save):
 *   0..255   xmm0..xmm15 (16B each)
 *   256..376 regs: r15 r14 r13 r12 rbp rbx r11 r10 r9 r8 rdi rsi rdx rcx rax
 *   376 vec | 384 err | 392 rip | 400 cs | 408 rflags
 * Restore pops xmm, pops regs, addq $16 (vec+err), iretq.
 */
isr_common:
    pushq %rax
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $256, %rsp
    movdqu %xmm0, 0(%rsp)
    movdqu %xmm1, 16(%rsp)
    movdqu %xmm2, 32(%rsp)
    movdqu %xmm3, 48(%rsp)
    movdqu %xmm4, 64(%rsp)
    movdqu %xmm5, 80(%rsp)
    movdqu %xmm6, 96(%rsp)
    movdqu %xmm7, 112(%rsp)
    movdqu %xmm8, 128(%rsp)
    movdqu %xmm9, 144(%rsp)
    movdqu %xmm10, 160(%rsp)
    movdqu %xmm11, 176(%rsp)
    movdqu %xmm12, 192(%rsp)
    movdqu %xmm13, 208(%rsp)
    movdqu %xmm14, 224(%rsp)
    movdqu %xmm15, 240(%rsp)
    movq %rsp, %rdi          /* arg1: frame base */
    movq 376(%rsp), %rsi     /* arg2: vector */
    movq 384(%rsp), %rdx     /* arg3: err  */
    call isr_dispatch
    movdqu 0(%rsp), %xmm0
    movdqu 16(%rsp), %xmm1
    movdqu 32(%rsp), %xmm2
    movdqu 48(%rsp), %xmm3
    movdqu 64(%rsp), %xmm4
    movdqu 80(%rsp), %xmm5
    movdqu 96(%rsp), %xmm6
    movdqu 112(%rsp), %xmm7
    movdqu 128(%rsp), %xmm8
    movdqu 144(%rsp), %xmm9
    movdqu 160(%rsp), %xmm10
    movdqu 176(%rsp), %xmm11
    movdqu 192(%rsp), %xmm12
    movdqu 208(%rsp), %xmm13
    movdqu 224(%rsp), %xmm14
    movdqu 240(%rsp), %xmm15
    addq $256, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    addq $16, %rsp
    iretq

/* frame_switch(new_base) — never returns: pops the target frame and iretq. */
.globl frame_switch
frame_switch:
    movq %rdi, %rsp
    movdqu 0(%rsp), %xmm0
    movdqu 16(%rsp), %xmm1
    movdqu 32(%rsp), %xmm2
    movdqu 48(%rsp), %xmm3
    movdqu 64(%rsp), %xmm4
    movdqu 80(%rsp), %xmm5
    movdqu 96(%rsp), %xmm6
    movdqu 112(%rsp), %xmm7
    movdqu 128(%rsp), %xmm8
    movdqu 144(%rsp), %xmm9
    movdqu 160(%rsp), %xmm10
    movdqu 176(%rsp), %xmm11
    movdqu 192(%rsp), %xmm12
    movdqu 208(%rsp), %xmm13
    movdqu 224(%rsp), %xmm14
    movdqu 240(%rsp), %xmm15
    addq $256, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    addq $16, %rsp
    iretq

/* worker task entry: pure asm busy loop */
.globl task_fn
task_fn:
    sti
1:  hlt
    jmp 1b

/* IDT fill (runs once): default gate for all, real stubs for 0..47, then lidt. */
/* Rust static IDT (bss) is referenced by symbol; #[no_mangle]+#[used]. */
.globl idt_asm_init
idt_asm_init:
    leaq IDT(%rip), %rdi
    /* default: 256 x isr_default */
    movabsq $isr_default, %rax
    movq $256, %rcx
1:  movw %ax, 0(%rdi)
    movw $0x08, 2(%rdi)
    movb $0x00, 4(%rdi)
    movb $0x8E, 5(%rdi)
    shrq $16, %rax
    movw %ax, 6(%rdi)
    shrq $16, %rax
    movl %eax, 8(%rdi)
    movl $0, 12(%rdi)
    /* rax currently = high32 of isr_default; rebuild full addr */
    movabsq $isr_default, %rax
    addq $16, %rdi
    loop 1b
    /* override 0..47 from stub table */
    leaq .Lstub_table(%rip), %rsi
    leaq IDT(%rip), %rdi
    movq $48, %rcx
2:  movq (%rsi), %rax
    movw %ax, 0(%rdi)
    movw $0x08, 2(%rdi)
    movb $0x00, 4(%rdi)
    movb $0x8E, 5(%rdi)
    shrq $16, %rax
    movw %ax, 6(%rdi)
    shrq $16, %rax
    movl %eax, 8(%rdi)
    movl $0, 12(%rdi)
    addq $16, %rdi
    addq $8, %rsi
    loop 2b
    /* lidt */
    lidt idt_desc(%rip)
    ret
.section .rodata
.align 16
.Lstub_table:
.quad isr0, isr1, isr2, isr3, isr4, isr5, isr6, isr7
.quad isr8, isr9, isr10, isr11, isr12, isr13, isr14, isr15
.quad isr16, isr17, isr18, isr19, isr20, isr21, isr22, isr23
.quad isr24, isr25, isr26, isr27, isr28, isr29, isr30, isr31
.quad isr32, isr33, isr34, isr35, isr36, isr37, isr38, isr39
.quad isr40, isr41, isr42, isr43, isr44, isr45, isr46, isr47
.section .data
.align 8
idt_desc:
.word 256 * 16 - 1
.quad IDT
    "#,
    options(att_syntax),
);

extern "C" {
    fn frame_switch(new_base: usize) -> !;
    fn idt_asm_init();
    fn task_fn();
}

// ------------------------------------------------------------------
// IDT storage + kernel globals (single CPU; handler runs with IF=0)
// ------------------------------------------------------------------

#[repr(C)]
#[derive(Clone, Copy)]
struct IdtEntry {
    base_lo: u16,
    sel: u16,
    ist: u8,
    flags: u8,
    base_mid: u16,
    base_hi: u32,
    zero: u32,
}

const MISSING: IdtEntry = IdtEntry {
    base_lo: 0,
    sel: 0,
    ist: 0,
    flags: 0,
    base_mid: 0,
    base_hi: 0,
    zero: 0,
};

#[no_mangle]
#[used]
static mut IDT: [IdtEntry; 256] = [MISSING; 256];

pub const NTASK: usize = 4; // task0 = kernel shell, tasks 1..3 = workers
pub const TICKS_PER_SLICE: u64 = 10;
pub const IRQ_WIN: u64 = 1024;

// Frame geometry (bytes) — see asm layout comment above.
const FRAME_REGS_END: usize = 376; // vec@376 err@384 rip@392 cs@400 rflags@408
const FRAME_RIP: usize = 392;
const FRAME_CS: usize = 400;
const FRAME_RFLAGS: usize = 408;
// Some emulators/hardware pop SS:RSP on same-ring iretq; keep valid slots so
// both pop-3 and pop-5 iret semantics land on the task stack.
const FRAME_RSP: usize = 416;
const FRAME_SS: usize = 424;
const FRAME_TOTAL: usize = 432;

static mut TASK_STACKS: [[u8; 8192]; NTASK - 1] = [[0u8; 8192]; NTASK - 1];
static mut TASK_FRAME: [usize; NTASK] = [0; NTASK];
static mut TASK_CPU: [u64; NTASK] = [0; NTASK];
static mut TASK_OUT_TSC: [u64; NTASK] = [0; NTASK];
static mut CURRENT: usize = 0;

static mut TIMER_TICKS: u64 = 0;

// event snapshots consumed by the shell (handler writes, shell reads/clears)
static mut SCHED_EVT_READY: u64 = 0;
static mut SCHED_EVT_SEQ: u64 = 0;
static mut SCHED_EVT_TICK: u64 = 0;
static mut SCHED_EVT_FROM: u64 = 0;
static mut SCHED_EVT_TO: u64 = 0;
static mut JITTER_READY: u64 = 0;
static mut JT_TICK: u64 = 0;
static mut JT_N: u64 = 0;
static mut JT_MEAN: u64 = 0;
static mut JT_MIN: u64 = 0;
static mut JT_MAX: u64 = 0;
static mut JT_STD: u64 = 0;
static mut JT_HMEAN: u64 = 0;
static mut JT_HMAX: u64 = 0;
static mut JT_SWMEAN: u64 = 0;
static mut JT_SWMIN: u64 = 0;
static mut JT_SWMAX: u64 = 0;

// rdtsc jitter window accumulators
static mut TSC_PREV: u64 = 0;
static mut TSC_HAVE: u64 = 0;
static mut IRQ_MIN: u64 = u64::MAX;
static mut IRQ_MAX: u64 = 0;
static mut IRQ_SUM: u64 = 0;
static mut IRQ_N: u64 = 0;
static mut IRQ_SQ: u64 = 0;
static mut H_MIN: u64 = u64::MAX;
static mut H_MAX: u64 = 0;
static mut H_SUM: u64 = 0;
static mut H_N: u64 = 0;
static mut SW_MIN: u64 = u64::MAX;
static mut SW_MAX: u64 = 0;
static mut SW_SUM: u64 = 0;
static mut SW_N: u64 = 0;
static mut SCHED_CNT: u64 = 0;

unsafe fn vget(p: *const u64) -> u64 {
    ptr::read_volatile(p)
}
unsafe fn vset(p: *mut u64, v: u64) {
    ptr::write_volatile(p, v)
}


// ------------------------------------------------------------------
// PIC + PIT
// ------------------------------------------------------------------

const PIC1_CMD: u16 = 0x20;
const PIC1_DATA: u16 = 0x21;
const PIC2_CMD: u16 = 0xA0;
const PIC2_DATA: u16 = 0xA1;

pub fn pic_remap() {
    unsafe {
        outb(PIC1_CMD, 0x11);
        outb(PIC2_CMD, 0x11);
        outb(PIC1_DATA, 0x20);
        outb(PIC2_DATA, 0x28);
        outb(PIC1_DATA, 0x04);
        outb(PIC2_DATA, 0x02);
        outb(PIC1_DATA, 0x01);
        outb(PIC2_DATA, 0x01);
        outb(PIC1_DATA, 0x00);
        outb(PIC2_DATA, 0x00);
    }
}

pub fn pic_eoi(irq: u8) {
    unsafe {
        if irq >= 8 {
            outb(PIC2_CMD, 0x20);
        }
        outb(PIC1_CMD, 0x20);
    }
}

/// PIT channel 0 -> 1000 Hz (divisor 1193 = 0x04A9).
pub fn pit_init() {
    unsafe {
        outb(0x43, 0x36);
        outb(0x40, 0xA9);
        outb(0x40, 0x04);
    }
}

// ------------------------------------------------------------------
// init
// ------------------------------------------------------------------

pub fn idt_init() {
    unsafe {
        idt_asm_init();
    }
}

unsafe fn int_sqrt_u64(v: u64) -> u64 {
    let mut lo: u64 = 0;
    let mut hi: u64 = 4194304;
    while lo < hi {
        let mid = (lo + hi + 1) / 2;
        if mid * mid <= v {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    lo
}

unsafe fn udiv64(a: u64, b: u64) -> u64 {
    // b guaranteed > 0 by callers
    a / b
}

fn halt_forever() -> ! {
    loop {
        unsafe {
            core::arch::asm!("cli; hlt", options(nomem, nostack));
        }
    }
}

// ------------------------------------------------------------------
// dispatch
// ------------------------------------------------------------------

#[no_mangle]
pub extern "C" fn isr_dispatch(frame: *mut u8, vec: u64, err: u64) {
    if vec == 32 {
        unsafe {
            timer_irq(frame);
        }
        return;
    }
    if vec == 33 {
        kb_irq();
        pic_eoi(1);
        return;
    }
    if (32..48).contains(&vec) {
        pic_eoi((vec - 32) as u8);
        return;
    }
    // exception path (vec < 32 or default 255)
    unsafe {
        serial_puts("\r\n[exc] vector=");
        crate::print_u64(vec);
        serial_puts(" err=");
        crate::print_u64(err);
        serial_puts("\r\n");
    }
    halt_forever();
}

unsafe fn timer_irq(frame: *mut u8) {
    let t_now = rdtsc();
    if TSC_HAVE != 0 {
        let d = t_now.wrapping_sub(TSC_PREV);
        if d < IRQ_MIN {
            IRQ_MIN = d;
        }
        if d > IRQ_MAX {
            IRQ_MAX = d;
        }
        IRQ_SUM += d;
        IRQ_N += 1;
        IRQ_SQ += d * d;
    }
    TSC_PREV = t_now;
    TSC_HAVE = 1;
    TIMER_TICKS += 1;
    pic_eoi(0); // EOI before any switch: we never return through the handler
    let cur = CURRENT;
    TASK_CPU[cur] += 1;
    let h_d = rdtsc().wrapping_sub(t_now);
    if h_d < H_MIN {
        H_MIN = h_d;
    }
    if h_d > H_MAX {
        H_MAX = h_d;
    }
    H_SUM += h_d;
    H_N += 1;

    // periodic jitter snapshot (before a possible switch)
    if TIMER_TICKS % IRQ_WIN == 0 && IRQ_N > 50 {
        let m = udiv64(IRQ_SUM, IRQ_N);
        let mut var = udiv64(IRQ_SQ, IRQ_N);
        var = if var > m * m { var - m * m } else { 0 };
        vset(&mut JT_TICK, TIMER_TICKS);
        vset(&mut JT_N, IRQ_N);
        vset(&mut JT_MEAN, m);
        vset(&mut JT_MIN, IRQ_MIN);
        vset(&mut JT_MAX, IRQ_MAX);
        vset(&mut JT_STD, int_sqrt_u64(var));
        vset(&mut JT_HMEAN, udiv64(H_SUM, if H_N > 0 { H_N } else { 1 }));
        vset(&mut JT_HMAX, H_MAX);
        vset(&mut JT_SWMEAN, udiv64(SW_SUM, if SW_N > 0 { SW_N } else { 1 }));
        vset(&mut JT_SWMIN, SW_MIN);
        vset(&mut JT_SWMAX, SW_MAX);
        vset(&mut JITTER_READY, 1);
        // reset window accumulators
        IRQ_MIN = u64::MAX;
        IRQ_MAX = 0;
        IRQ_SUM = 0;
        IRQ_N = 0;
        IRQ_SQ = 0;
        H_MIN = u64::MAX;
        H_MAX = 0;
        H_SUM = 0;
        H_N = 0;
        SW_MIN = u64::MAX;
        SW_MAX = 0;
        SW_SUM = 0;
        SW_N = 0;
    }

    if TASK_CPU[cur] % TICKS_PER_SLICE == 0 {
        SCHED_CNT += 1;
        vset(&mut SCHED_EVT_SEQ, SCHED_CNT);
        vset(&mut SCHED_EVT_TICK, TIMER_TICKS);
        vset(&mut SCHED_EVT_FROM, cur as u64);
        let nxt = (cur + 1) % NTASK;
        vset(&mut SCHED_EVT_TO, nxt as u64);
        vset(&mut SCHED_EVT_READY, 1);
        // round-trip stat for the task we are switching TO
        let out_tsc = TASK_OUT_TSC[nxt];
        if out_tsc != 0 {
            let sw_d = t_now.wrapping_sub(out_tsc);
            if sw_d < SW_MIN {
                SW_MIN = sw_d;
            }
            if sw_d > SW_MAX {
                SW_MAX = sw_d;
            }
            SW_SUM += sw_d;
            SW_N += 1;
        }
        TASK_OUT_TSC[cur] = rdtsc();
        // The interrupted task's frame lives on its own stack; keep its base
        // so the task can be switched back in later.
        TASK_FRAME[cur] = frame as usize;
        CURRENT = nxt;
        frame_switch(TASK_FRAME[nxt]);
    }
}

// ------------------------------------------------------------------
// shell accessors (handler writes, shell reads)
// ------------------------------------------------------------------

pub fn get_ticks() -> u64 {
    unsafe { vget(ptr::addr_of!(TIMER_TICKS)) }
}

pub fn get_current_task() -> usize {
    unsafe { CURRENT }
}

pub fn get_task_cpu(i: usize) -> u64 {
    unsafe { *TASK_CPU.get_unchecked(i) }
}

/// Pop one scheduler event snapshot; None if nothing pending.
pub fn sched_evt_pop() -> Option<(u64, u64, u64, u64)> {
    unsafe {
        if vget(ptr::addr_of!(SCHED_EVT_READY)) == 0 {
            return None;
        }
        vset(&mut SCHED_EVT_READY, 0);
        Some((
            vget(ptr::addr_of!(SCHED_EVT_SEQ)),
            vget(ptr::addr_of!(SCHED_EVT_TICK)),
            vget(ptr::addr_of!(SCHED_EVT_FROM)),
            vget(ptr::addr_of!(SCHED_EVT_TO)),
        ))
    }
}

pub struct JitterSnap {
    pub tick: u64,
    pub n: u64,
    pub mean: u64,
    pub min: u64,
    pub max: u64,
    pub std: u64,
    pub hmean: u64,
    pub hmax: u64,
    pub swmean: u64,
    pub swmin: u64,
    pub swmax: u64,
}

pub fn jitter_pop() -> Option<JitterSnap> {
    unsafe {
        if vget(ptr::addr_of!(JITTER_READY)) == 0 {
            return None;
        }
        vset(&mut JITTER_READY, 0);
        Some(JitterSnap {
            tick: vget(ptr::addr_of!(JT_TICK)),
            n: vget(ptr::addr_of!(JT_N)),
            mean: vget(ptr::addr_of!(JT_MEAN)),
            min: vget(ptr::addr_of!(JT_MIN)),
            max: vget(ptr::addr_of!(JT_MAX)),
            std: vget(ptr::addr_of!(JT_STD)),
            hmean: vget(ptr::addr_of!(JT_HMEAN)),
            hmax: vget(ptr::addr_of!(JT_HMAX)),
            swmean: vget(ptr::addr_of!(JT_SWMEAN)),
            swmin: vget(ptr::addr_of!(JT_SWMIN)),
            swmax: vget(ptr::addr_of!(JT_SWMAX)),
        })
    }
}

/// task_init: pit + worker task fake frames (tasks 1..3). Task 0 (shell)
/// gets its frame at first preemption.
pub fn task_init() {
    unsafe {
        pit_init();
        CURRENT = 0;
        for i in 0..(NTASK - 1) {
            TASK_CPU[i + 1] = 0;
            TASK_OUT_TSC[i + 1] = 0;
            let top = ptr::addr_of!(TASK_STACKS[i]) as usize + TASK_STACKS[i].len();
            let base = top - FRAME_TOTAL;
            // zero the whole frame
            core::ptr::write_bytes(base as *mut u8, 0, FRAME_TOTAL);
            let basep = base as *mut u8;
            let task_fn_addr = task_fn as usize as u64;
            core::ptr::write_volatile((basep.add(FRAME_RIP)) as *mut u64, task_fn_addr);
            core::ptr::write_volatile((basep.add(FRAME_CS)) as *mut u64, 0x08);
            core::ptr::write_volatile((basep.add(FRAME_RFLAGS)) as *mut u64, 0x202);
            // pop-5 compatibility: valid RSP/SS slots behind the iret frame
            core::ptr::write_volatile((basep.add(FRAME_RSP)) as *mut u64, top as u64);
            core::ptr::write_volatile((basep.add(FRAME_SS)) as *mut u64, 0x10);
            TASK_FRAME[i + 1] = base;
        }
        TASK_FRAME[0] = 0;
    }
}

//! weave-os-kernel — Weave OS bare-metal microkernel, freestanding Rust x86_64.
//! Faithful port of weave_os_kernel/{kmain.c,idt.c,idt.S,kb.c,boot.S}:
//!   - multiboot boot (32->64 long mode)  - serial 0x3F8 + VGA text
//!   - IDT/PIC/PIT (1 kHz)                - full-frame preemptive RR scheduler
//!   - PS/2 keyboard + serial console     - 4-proc Kuramoto oscillator pool
#![no_std]
#![no_main]
#![allow(static_mut_refs)]
#![allow(function_casts_as_integer)]
#![allow(dead_code)]

mod idt;
mod io;
mod kb;

use core::panic::PanicInfo;
use idt::NTASK;
use io::{rdtsc, serial_puts, vga_puts};

// ------------------------------------------------------------------
// minimal freestanding runtime
// ------------------------------------------------------------------

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    serial_puts("\r\n[kernel] PANIC\r\n");
    loop {
        unsafe {
            core::arch::asm!("cli; hlt", options(nomem, nostack));
        }
    }
}

/// Decimal itoa (u64) into out; appends NUL; returns digit count.
pub fn itoa_u64(mut v: u64, out: &mut [u8]) -> usize {
    let mut tmp = [0u8; 24];
    let mut i = 0usize;
    if v == 0 {
        tmp[i] = b'0';
        i += 1;
    } else {
        while v > 0 {
            tmp[i] = b'0' + (v % 10) as u8;
            v /= 10;
            i += 1;
        }
    }
    let n = i;
    for j in 0..n {
        out[j] = tmp[n - 1 - j];
    }
    out[n] = 0;
    n
}

pub fn print_u64(v: u64) {
    let mut b = [0u8; 24];
    itoa_u64(v, &mut b);
    let s = core::str::from_utf8(&b).unwrap_or("?");
    serial_puts(s.trim_end_matches('\0'));
}

pub fn print_i64(v: i64) {
    if v < 0 {
        serial_puts("-");
        print_u64(v.unsigned_abs());
    } else {
        print_u64(v as u64);
    }
}


// ------------------------------------------------------------------
// freestanding mem* (LLVM lowers core copies to these in no_std kernels)
// ------------------------------------------------------------------

#[no_mangle]
pub unsafe extern "C" fn memcpy(dest: *mut u8, src: *const u8, n: usize) -> *mut u8 {
    for i in 0..n {
        core::ptr::write_volatile(dest.add(i), core::ptr::read_volatile(src.add(i)));
    }
    dest
}

#[no_mangle]
pub unsafe extern "C" fn memmove(dest: *mut u8, src: *const u8, n: usize) -> *mut u8 {
    if dest < src as *mut u8 {
        for i in 0..n {
            core::ptr::write_volatile(dest.add(i), core::ptr::read_volatile(src.add(i)));
        }
    } else {
        let mut i = n;
        while i > 0 {
            i -= 1;
            core::ptr::write_volatile(dest.add(i), core::ptr::read_volatile(src.add(i)));
        }
    }
    dest
}

#[no_mangle]
pub unsafe extern "C" fn memset(s: *mut u8, c: i32, n: usize) -> *mut u8 {
    for i in 0..n {
        core::ptr::write_volatile(s.add(i), c as u8);
    }
    s
}

#[no_mangle]
pub unsafe extern "C" fn memcmp(a: *const u8, b: *const u8, n: usize) -> i32 {
    for i in 0..n {
        let x = core::ptr::read_volatile(a.add(i));
        let y = core::ptr::read_volatile(b.add(i));
        if x != y {
            return x as i32 - y as i32;
        }
    }
    0
}

// ------------------------------------------------------------------
// Kuramoto oscillator pool (4 procs) — ported 1:1 from kmain.c
// ------------------------------------------------------------------

const NPROC: usize = 4;
const KURAMOTO_K: f64 = 1.8;
const ODE_WIN: u64 = 50000;

struct Proc {
    pid: i64,
    prio: i64,
    phase: f64,
    omega: f64,
    state: i64,
}

static mut PROCS: [Proc; NPROC] = [
    Proc { pid: 0, prio: 0, phase: 0.0, omega: 0.0, state: 0 },
    Proc { pid: 0, prio: 0, phase: 0.0, omega: 0.0, state: 0 },
    Proc { pid: 0, prio: 0, phase: 0.0, omega: 0.0, state: 0 },
    Proc { pid: 0, prio: 0, phase: 0.0, omega: 0.0, state: 0 },
];

unsafe fn proc_init() {
    let prio = [1i64, 2, 3, 4];
    for i in 0..NPROC {
        PROCS[i].pid = i as i64 + 1;
        PROCS[i].prio = prio[i];
        PROCS[i].phase = i as f64 * 0.7;
        PROCS[i].omega = 0.5 + 0.3 * i as f64;
        PROCS[i].state = 1;
    }
}

/// freestanding sin approximation — 9th-order Taylor, range-reduced to [0, π/2].
///
/// FIX-K1 (KERNEL_DEEP_DIVE.md): the previous version (a faithful port of
/// kmain.c) reduced x only into [0, 2π) and then applied the Taylor series
/// directly. Taylor converges around 0, so on (π, 2π) the error reaches
/// 11.89 — `ksin(5.0) = 0.0896` vs the true `-0.9589`, sign included — and
/// ~40% of the phase circle carries an error > 0.05, corrupting the
/// Kuramoto coupling term Σ sin(θj − θi).
///
/// We now implement the symmetry the original comment claimed: reduce to
/// [0, 2π), fold to [0, π] via sin(x) = −sin(x − π), then to [0, π/2] via
/// sin(π − x) = sin(x). Max error on [0, π/2] is < 4e-6.
fn ksin(mut x: f64) -> f64 {
    let pi = core::f64::consts::PI;
    let two_pi = 6.283185307179586;
    while x < 0.0 {
        x += two_pi;
    }
    while x >= two_pi {
        x -= two_pi;
    }
    let mut neg = false;
    if x > pi {
        x -= pi;
        neg = true;
    }
    if x > pi / 2.0 {
        x = pi - x;
    }
    let x2 = x * x;
    let s = x * (1.0 - x2 / 6.0 + x2 * x2 / 120.0 - x2 * x2 * x2 / 5040.0
        + x2 * x2 * x2 * x2 / 362880.0);
    if neg { -s } else { s }
}

/// freestanding sqrt (Newton iteration) — needed by FIX-K2, no libm here.
fn ksqrt(v: f64) -> f64 {
    if v <= 0.0 {
        return 0.0;
    }
    let mut x = if v > 1.0 { v } else { 1.0 };
    for _ in 0..64 {
        let nx = 0.5 * (x + v / x);
        if nx == x {
            break;
        }
        x = nx;
    }
    x
}

unsafe fn kuramoto_tick() {
    let mut dphi = [0.0f64; NPROC];
    for i in 0..NPROC {
        let mut s = 0.0;
        for j in 0..NPROC {
            s += ksin(PROCS[j].phase - PROCS[i].phase);
        }
        dphi[i] = PROCS[i].omega + KURAMOTO_K / NPROC as f64 * s;
    }
    for i in 0..NPROC {
        PROCS[i].phase += dphi[i] * 0.05;
        if PROCS[i].phase > 6.283 {
            PROCS[i].phase -= 6.283;
        }
    }
}

unsafe fn print_phases() {
    for i in 0..NPROC {
        let d = (PROCS[i].phase * 100.0) as i64;
        print_i64(d);
        if i < NPROC - 1 {
            serial_puts(",");
        }
    }
}

// ODE cost statistics (rdtsc cycles)
static mut ODE_MIN: u64 = u64::MAX;
static mut ODE_MAX: u64 = 0;
static mut ODE_SUM: u64 = 0;
static mut ODE_N: u64 = 0;
static mut ITER_MIN: u64 = u64::MAX;
static mut ITER_MAX: u64 = 0;
static mut ITER_SUM: u64 = 0;
static mut ITER_N: u64 = 0;

unsafe fn ode_stats_reset() {
    ODE_MIN = u64::MAX;
    ODE_MAX = 0;
    ODE_SUM = 0;
    ODE_N = 0;
    ITER_MIN = u64::MAX;
    ITER_MAX = 0;
    ITER_SUM = 0;
    ITER_N = 0;
}

unsafe fn ode_stats_print() {
    serial_puts("\r\n[ode] n=");
    print_u64(ODE_N);
    serial_puts(" mean=");
    print_u64(ODE_SUM / ODE_N);
    serial_puts(" min=");
    print_u64(ODE_MIN);
    serial_puts(" max=");
    print_u64(ODE_MAX);
    serial_puts(" iter_mean=");
    print_u64(ITER_SUM / ITER_N);
    serial_puts(" iter_min=");
    print_u64(ITER_MIN);
    serial_puts(" iter_max=");
    print_u64(ITER_MAX);
    serial_puts("\r\n");
    ode_stats_reset();
}

// ------------------------------------------------------------------
// command shell (task 0 of the RR rotation)
// ------------------------------------------------------------------

unsafe fn run_cmd(cmd: &[u8]) {
    let c0 = cmd.first().copied().unwrap_or(0);
    let c1 = cmd.get(1).copied().unwrap_or(0);
    if c0 == b'h' && c1 == b'e' {
        serial_puts("commands: help | status | kuramoto | tick | echo <txt>\r\n");
    } else if c0 == b's' && c1 == b't' {
        serial_puts("[status] procs=");
        print_u64(NPROC as u64);
        serial_puts(" phases=");
        print_phases();
        serial_puts("\r\n");
    } else if c0 == b'k' && c1 == b'u' {
        let mut re = 0.0f64;
        let mut im = 0.0f64;
        for i in 0..NPROC {
            re += ksin(PROCS[i].phase);
            im += ksin(PROCS[i].phase + 1.5708);
        }
        // FIX-K2 (KERNEL_DEEP_DIVE.md): r = |Σ e^{iθ}| / N — take the
        // magnitude first, then divide by N. The old line printed
        // (re²+im²)*2500 which with N=4 equals 4r²: full sync (r=1) read
        // "40000/10000" and r=0.5 read "1/10000".
        serial_puts("[kuramoto] order=");
        let d = ((ksqrt(re * re + im * im) / NPROC as f64) * 10000.0) as i64;
        print_i64(d);
        serial_puts("/10000\r\n");
    } else if c0 == b't' && c1 == b'i' {
        serial_puts("[tick] ");
        print_u64(idt::get_ticks());
        serial_puts("\r\n");
    } else if c0 == b'e' && c1 == b'c' {
        serial_puts("[echo] ");
        let txt = &cmd[5.min(cmd.len())..];
        serial_puts(core::str::from_utf8(txt).unwrap_or(""));
        serial_puts("\r\n");
    } else {
        serial_puts("[shell] unknown: ");
        serial_puts(core::str::from_utf8(cmd).unwrap_or(""));
        serial_puts(" (help)\r\n");
    }
}

unsafe fn print_sched_evt(seq: u64, tick: u64, from: u64, to: u64) {
    serial_puts("\r\n[sched] tick=");
    print_u64(tick);
    serial_puts(" sw=");
    print_u64(seq);
    serial_puts(" t");
    print_u64(from);
    serial_puts("->t");
    print_u64(to);
    serial_puts(" cpu=");
    for i in 0..NTASK {
        print_u64(idt::get_task_cpu(i));
        if i < NTASK - 1 {
            serial_puts(",");
        }
    }
    serial_puts("\r\n");
}

unsafe fn print_jitter(j: &idt::JitterSnap) {
    serial_puts("\r\n[jitter] ticks=");
    print_u64(j.tick);
    serial_puts(" n=");
    print_u64(j.n);
    serial_puts(" mean=");
    print_u64(j.mean);
    serial_puts(" min=");
    print_u64(j.min);
    serial_puts(" max=");
    print_u64(j.max);
    serial_puts(" std=");
    print_u64(j.std);
    serial_puts(" hmean=");
    print_u64(j.hmean);
    serial_puts(" hmax=");
    print_u64(j.hmax);
    serial_puts(" sw_mean=");
    print_u64(j.swmean);
    serial_puts(" sw_min=");
    print_u64(j.swmin);
    serial_puts(" sw_max=");
    print_u64(j.swmax);
    serial_puts("\r\n");
}

/// The kernel shell loop — runs as task 0 in the timer RR rotation.
unsafe fn shell_task() -> ! {
    // enable interrupts: preemption starts now
    core::arch::asm!("sti", options(nomem, nostack));
    serial_puts("Weave OS (Rust x86_64) kernel shell — task 0 of RR rotation\r\n");
    serial_puts("commands: help | status | kuramoto | tick | echo <txt>\r\n$ ");
    // FIX-K14: this is a main-loop ITERATION counter, not the hardware PIT
    // tick count (idt::get_ticks()).  It was previously named `tick`, and
    // because the status line below prints it next to "hw=" (the real tick
    // count), the boot log showed two different quantities both labelled
    // "tick" with no way to tell them apart.  Renamed to `iter`.
    let mut iter = 0u64;
    loop {
        let t_start = rdtsc();
        if let Some((seq, st, from, to)) = idt::sched_evt_pop() {
            print_sched_evt(seq, st, from, to);
            serial_puts("$ ");
        }
        if let Some(j) = idt::jitter_pop() {
            print_jitter(&j);
        }
        kb::serial_poll();
        let mut cmd = [0u8; 96];
        let n = kb::kb_getline(&mut cmd);
        if n > 0 {
            serial_puts("\r\n$ ");
            run_cmd(&cmd[..n]);
            serial_puts("$ ");
        }
        kuramoto_tick();
        let t_ode_end = rdtsc();
        let d_ode = t_ode_end.wrapping_sub(t_start);
        if d_ode < ODE_MIN {
            ODE_MIN = d_ode;
        }
        if d_ode > ODE_MAX {
            ODE_MAX = d_ode;
        }
        ODE_SUM += d_ode;
        ODE_N += 1;
        if iter % 100 == 0 {
            serial_puts("[kernel] iter=");
            print_u64(iter);
            serial_puts(" hw_ticks=");
            print_u64(idt::get_ticks());
            serial_puts(" procs=");
            print_u64(NPROC as u64);
            serial_puts(" phases=");
            print_phases();
            serial_puts("\r\n");
        }
        let t_end = rdtsc();
        let d_iter = t_end.wrapping_sub(t_start);
        if d_iter < ITER_MIN {
            ITER_MIN = d_iter;
        }
        if d_iter > ITER_MAX {
            ITER_MAX = d_iter;
        }
        ITER_SUM += d_iter;
        ITER_N += 1;
        if iter > 0 && iter % ODE_WIN == 0 {
            ode_stats_print();
        }
        iter += 1;
    }
}

// ------------------------------------------------------------------
// kmain — kernel entry (called from boot asm)
// ------------------------------------------------------------------

#[no_mangle]
pub extern "C" fn kmain() -> ! {
    unsafe {
        io::serial_init();
        serial_puts("\r\n=== Weave OS bare-metal microkernel boot (Rust x86_64 port) ===\r\n");
        vga_puts("Weave OS (Rust) - bare metal x86_64");
        proc_init();
        serial_puts("[kernel] 4 processes registered (Kuramoto pool)\r\n");
        idt::idt_init();
        idt::pic_remap();
        idt::task_init();
        serial_puts("[kernel] IDT+PIC ready, PIT timer IRQ0 1kHz, RR scheduler (4 tasks x 10 ticks)\r\n");
        shell_task()
    }
}
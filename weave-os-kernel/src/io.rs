// io.rs — port I/O, TSC, serial console (0x3F8), VGA text mode.
// Port of weave_os_kernel serial/VGA/rdtsc helpers to Rust.

use core::arch::asm;

#[inline(always)]
pub unsafe fn outb(port: u16, val: u8) {
    asm!("outb %al, %dx", in("al") val, in("dx") port, options(nomem, nostack, preserves_flags, att_syntax));
}

#[inline(always)]
pub unsafe fn inb(port: u16) -> u8 {
    let r: u8;
    asm!("inb %dx, %al", out("al") r, in("dx") port, options(nomem, nostack, preserves_flags, att_syntax));
    r
}

/// Monotonic TSC (qemu virtual TSC, single vCPU).
pub fn rdtsc() -> u64 {
    unsafe {
        let lo: u32;
        let hi: u32;
        asm!("rdtsc", out("eax") lo, out("edx") hi, options(nomem, nostack, preserves_flags));
        ((hi as u64) << 32) | lo as u64
    }
}

pub const SERIAL_PORT: u16 = 0x3F8;

pub fn serial_init() {
    unsafe {
        outb(SERIAL_PORT + 1, 0x00); // disable interrupts
        outb(SERIAL_PORT + 3, 0x80); // enable DLAB
        outb(SERIAL_PORT + 0, 0x03); // divisor lo 3  -> 38400 baud
        outb(SERIAL_PORT + 1, 0x00); // divisor hi 0
        outb(SERIAL_PORT + 3, 0x03); // 8N1
        outb(SERIAL_PORT + 2, 0xC7); // FIFO enable/clear
        outb(SERIAL_PORT + 4, 0x0B); // IRQs enabled, RTS/DSR set
    }
}

pub fn serial_putc(c: u8) {
    unsafe {
        while (inb(SERIAL_PORT + 5) & 0x20) == 0 {}
        outb(SERIAL_PORT, c);
    }
}

pub fn serial_puts(s: &str) {
    for b in s.bytes() {
        serial_putc(b);
    }
}

/// Serial RX available (line status bit 0).
pub fn serial_rx_ready() -> bool {
    unsafe { (inb(SERIAL_PORT + 5) & 0x01) != 0 }
}

pub fn serial_getc() -> u8 {
    unsafe { inb(SERIAL_PORT) }
}

// ---------- VGA text mode (0xB8000, 80x25) ----------

const VGA_ADDR: usize = 0xB8000;

pub struct Vga {
    row: usize,
    col: usize,
}

pub static mut VGA: Vga = Vga { row: 0, col: 0 };

pub fn vga_putc(c: u8) {
    unsafe {
        let v = &mut *core::ptr::addr_of_mut!(VGA);
        if c == b'\n' {
            v.row += 1;
            v.col = 0;
        } else {
            let idx = (v.row * 80 + v.col) * 2;
            core::ptr::write_volatile((VGA_ADDR + idx) as *mut u8, c);
            core::ptr::write_volatile((VGA_ADDR + idx + 1) as *mut u8, 0x0A);
            v.col += 1;
        }
        if v.col >= 80 {
            v.col = 0;
            v.row += 1;
        }
        if v.row >= 25 {
            v.row = 0;
        }
    }
}

pub fn vga_puts(s: &str) {
    for b in s.bytes() {
        vga_putc(b);
    }
}
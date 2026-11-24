// kb.rs — PS/2 keyboard (IRQ1) + serial console line input.
// Port of weave_os_kernel/kb.c; serial RX joins the same command line so the
// kernel is fully controllable over the serial console.

use crate::io::{inb, serial_putc, serial_puts, vga_putc};
use core::ptr;

const KB_DATA: u16 = 0x60;
const KB_BUF: usize = 128;

// US layout scancode -> ASCII (make codes), 0 = ignore. Same table as kb.c.
const SC_MAP: [u8; 128] = [
    0, 27, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 45, 61, 8, 9,
    113, 119, 101, 114, 116, 121, 117, 105, 111, 112, 91, 93, 10, 0, 97, 115,
    100, 102, 103, 104, 106, 107, 108, 59, 39, 96, 0, 92, 122, 120, 99, 118,
    98, 110, 109, 44, 46, 47, 0, 0, 0, 32, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
];

pub struct LineBuf {
    buf: [u8; KB_BUF],
    len: usize,
    ready: bool,
}

static mut LINE: LineBuf = LineBuf {
    buf: [0; KB_BUF],
    len: 0,
    ready: false,
};

/// Feed one ASCII char into the command line (shared by PS/2 IRQ & serial RX).
/// Returns true when a full line became ready.
pub fn line_feed(ch: u8) -> bool {
    unsafe {
        let l = &mut *ptr::addr_of_mut!(LINE);
        if ch == b'\n' || ch == b'\r' {
            l.buf[l.len] = 0;
            l.ready = true;
        } else if ch == 8 || ch == 0x7F {
            if l.len > 0 {
                l.len -= 1;
                serial_puts("\x08 \x08");
            }
        } else if l.len < KB_BUF - 1 {
            l.buf[l.len] = ch;
            l.len += 1;
        }
        l.ready
    }
}

/// PS/2 IRQ1 handler.
pub fn kb_irq() {
    let sc = unsafe { inb(KB_DATA) };
    if (sc & 0x80) != 0 {
        return; // release code
    }
    let ch = SC_MAP[(sc & 0x7F) as usize];
    if ch == 0 {
        return;
    }
    if line_feed(ch) {
        return; // echo of newline handled by shell prompt
    }
    serial_putc(ch);
    vga_putc(ch);
}

/// Poll serial RX and feed chars into the same line buffer.
pub fn serial_poll() {
    while crate::io::serial_rx_ready() {
        let ch = crate::io::serial_getc();
        // only echo printable/ctrl handled by shell
        line_feed(ch);
    }
}

/// Non-blocking: copy the pending line into out; returns length (0 = none).
pub fn kb_getline(out: &mut [u8]) -> usize {
    unsafe {
        let l = &mut *ptr::addr_of_mut!(LINE);
        if !l.ready {
            return 0;
        }
        let n = l.len;
        let max = out.len().min(KB_BUF);
        let copy = n.min(max.saturating_sub(1));
        out[..copy].copy_from_slice(&l.buf[..copy]);
        out[copy] = 0;
        l.len = 0;
        l.ready = false;
        copy
    }
}

pub fn kb_init() {
    unsafe {
        let l = &mut *ptr::addr_of_mut!(LINE);
        l.len = 0;
        l.ready = false;
    }
}

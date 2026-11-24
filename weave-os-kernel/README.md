# weave-os-kernel — Weave OS bare-metal microkernel (Rust)

Freestanding Rust x86_64 port of the C microkernel in `../weave_os_kernel`
(multiboot boot + serial/VGA + IDT/PIC/PIT + keyboard shell + preemptive
round-robin multitasking + Kuramoto oscillator pool).

## Features (ported 1:1 semantics)

- multiboot 32-bit entry -> long mode (static identity page tables, 1 GiB)
- serial console 0x3F8 (TX + RX command input) + VGA text mode
- IDT (256 gates), 8259 PIC remap (IRQ0-15 -> 32-47), PIT 1 kHz
- full-frame preemptive scheduler: 4 tasks (shell + 3 workers), 10 ticks/slice,
  round-robin; every stub snapshots GPRs + XMM0-15 + iret frame;
  frame_switch() pops the target frame and iretq (no continuation chains)
- PS/2 keyboard IRQ1 (US scancode map) + serial RX share one command line
- commands: help | status | kuramoto | tick | echo <txt>
- rdtsc jitter / handler-cost / switch round-trip stats (window 1024 IRQs)
- Kuramoto pool: 4 procs, K=1.8, same Taylor ksin as the C port

## Build (WSL Ubuntu, nightly toolchain)

    rustup toolchain install nightly --profile minimal --component rust-src
    make build

Binary: `target/x86_64-weaveos/release/weave-os-kernel` (ELF, multiboot).

## Run (qemu)

    make run        # qemu, serial on stdio
    make run-log    # headless, 15 s serial capture to kernel_serial.log
    SECS=30 make run-log

Windows qemu alternative: `C:\Program Files\qemu\qemu-system-x86_64.exe -kernel <elf> -serial file:log -display none`

## Notes

- Custom target `x86_64-weaveos.json`: `disable-redzone` (interrupt safety)
  and static relocation; built with `-Z build-std=core,panic_abort`.
- The crate is excluded from the monorepo Cargo workspace on purpose: it
  needs its own nightly/build-std configuration.
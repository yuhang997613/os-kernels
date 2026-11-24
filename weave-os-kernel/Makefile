# weave-os-kernel — build & run (WSL: rustup nightly + qemu).
#   make build   -> target/x86_64-weaveos/release/weave-os-kernel (ELF)
#   make run     -> qemu, serial on stdio
#   make run-log -> qemu headless, serial to kernel_serial.log, N seconds

# ── shell selection ──────────────────────────────────────────────────────────
# The recipe below is POSIX shell (`if ...; then ...; fi`, `grep -q`, single quotes).
# On Linux/WSL make picks `sh` and it just works.  mingw32-make on Windows resolves SHELL
# to the bare name `sh.exe`, which is usually not on PATH, and then runs the recipe through
# cmd.exe -- which rejects it with "-f was unexpected at this time." (exit 255).
# Probe for a real POSIX shell and use it.  The 8.3 short path is deliberate: `wildcard`
# cannot resolve a path containing a space, and `C:/Program Files/...` contains one.
# `make SHELL=...` on the command line still overrides this.
SH_PROBE := $(firstword $(wildcard \
              /usr/bin/sh.exe /bin/sh \
              C:/PROGRA~1/Git/usr/bin/sh.exe \
              C:/PROGRA~2/Git/usr/bin/sh.exe \
              D:/PROGRA~1/Git/usr/bin/sh.exe \
              $(PROGRAMFILES)/Git/usr/bin/sh.exe))
ifneq ($(SH_PROBE),)
SHELL := $(SH_PROBE)
# The shell needs its own bin directory on PATH: grep/touch/mv live beside Git's sh.exe,
# not on the inherited PATH, and without this the recipe still fails with
# "grep: command not found" followed by "process_begin: CreateProcess(...) failed".
SH_BIN := $(dir $(SH_PROBE))
export PATH := $(SH_BIN):$(PATH)
endif
# ─────────────────────────────────────────────────────────────────────────────

CARGO := cargo +nightly
KERNEL := target/x86_64-weaveos/release/weave-os-kernel
RUSTFLAGS := -C link-arg=-Tlinker.ld -C link-arg=-nostdlib -C link-arg=-static -C link-arg=$(CURDIR)/boot.o -C force-frame-pointers=yes

.PHONY: all build run run-log clean

all: build

# boot.o is fed to the linker via RUSTFLAGS, which cargo cannot fingerprint;
# assemble it unconditionally and touch the crate so cargo always re-links.
build:
	as --64 boot.S -o boot.o
# mingw 的 as 产出 pe-x86-64(COFF), rust-lld 只接受 ELF(否则 unknown file type);
# WSL/Linux 下 as --64 本就是 elf64-x86-64, 此步自动跳过。必须写成单行, make 的
# 行续接 + sh 会把多行 if 拆坏。
	@if objdump -f boot.o | grep -q 'file format pe-x86-64'; then objcopy -I pe-x86-64 -O elf64-x86-64 boot.o boot.o.elf && mv -f boot.o.elf boot.o; fi
	touch src/main.rs
	RUSTFLAGS="$(RUSTFLAGS)" $(CARGO) build --release -Zjson-target-spec
	objcopy -O binary $(KERNEL) kernel.bin

run: build
	qemu-system-x86_64 -kernel kernel.bin -serial stdio -display none -no-reboot

SECS ?= 15
run-log: build
	-rm -f kernel_serial.log
	(qemu-system-x86_64 -kernel kernel.bin -serial file:kernel_serial.log -display none -no-reboot &) ; sleep $(SECS) ; pkill -f qemu-system-x86_64 ; true

clean:
	$(CARGO) clean
	rm -f kernel_serial.log
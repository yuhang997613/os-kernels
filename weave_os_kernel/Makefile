CC = gcc
# -fno-leading-underscore: 让 C 符号与手写汇编的 .globl 使用**同一套**修饰。
#   不加时 mingw(PE 目标) 给 C 符号加前导下划线, 于是 idt.o 要 _ctx_switch_asm
#   而 idt_asm.o 只导出 ctx_switch_asm, 链接必然 undefined reference。
#   对原定的 i686-elf-gcc 交叉工具链而言 ELF 本就不加下划线, 此开关是**无操作**,
#   因此加它对两种工具链都安全。
CFLAGS = -m32 -ffreestanding -fno-pie -fno-stack-protector -O0 -g -nostdlib -fno-builtin -fno-stack-check -fno-leading-underscore
LDFLAGS = -m32 -nostdlib -no-pie -Wl,-Ttext=0x100000 -Wl,--build-id=none -Wl,-e,_start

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

all: weave_os_kernel.bin

boot.o: boot.S
	$(CC) $(CFLAGS) -c boot.S -o boot.o
kmain.o: kmain.c
	$(CC) $(CFLAGS) -c kmain.c -o kmain.o
kb.o: kb.c
	$(CC) $(CFLAGS) -c kb.c -o kb.o
idt.o: idt.c idt.S
	$(CC) $(CFLAGS) -c idt.c -o idt.o
	$(CC) $(CFLAGS) -c idt.S -o idt_asm.o
weave_os_kernel.bin: boot.o kmain.o idt.o idt_asm.o kb.o
	$(CC) $(LDFLAGS) boot.o kmain.o idt.o idt_asm.o kb.o -o weave_os_kernel.elf
	objcopy -O binary weave_os_kernel.elf weave_os_kernel.bin
run: all
	qemu-system-i386 -kernel weave_os_kernel.elf -serial stdio -display none
clean:
	rm -f *.o *.elf *.bin

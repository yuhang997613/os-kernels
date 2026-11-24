# Root convenience targets for the os-kernels repository.
#
#   make verify     repository self-check (provenance + Python + README links)
#   make core       cargo metadata + tests for the hosted Rust core (offline)
#   make module     C math host test + textual module lint (needs gcc + make)
#   make kernel     freestanding x86_64 kernel image (needs nightly + rust-src)
#   make c-kernel   32-bit C microkernel (needs gcc -m32)
#   make check      verify + core (the checks that need no extra toolchain)
#
# Component Makefiles are hash-locked by PROVENANCE.json and are not edited.
# `make kernel` deliberately does not call weave-os-kernel/Makefile: that
# Makefile omits --target and -Z build-std, which makes the build fail with a
# panic-strategy mismatch (see docs/REVIEW.md F-03). These are the flags that
# were verified to produce a linked ELF.
#
# NOTE: `make kernel` requires a standalone clone. Inside the enclosing
# WeaveSummer tree the excluded kernel crate is not a member of any workspace,
# so cargo walks up and exits with "current package believes it's in a
# workspace when it's not" (docs/REVIEW.md F-01).

# `python3` is the portable name on Linux CI and WSL; override on hosts where
# only `python` exists (make verify PYTHON=python).
PYTHON ?= python3
CARGO  ?= cargo

KERNEL_DIR    := weave-os-kernel
KERNEL_TARGET := x86_64-weaveos.json
KERNEL_ELF    := $(KERNEL_DIR)/target/x86_64-weaveos/release/weave-os-kernel
KERNEL_BOOT   := $(CURDIR)/$(KERNEL_DIR)/boot.o
KERNEL_RUSTFLAGS := -C link-arg=-Tlinker.ld -C link-arg=-nostdlib \
                    -C link-arg=-static -C link-arg=$(KERNEL_BOOT) \
                    -C force-frame-pointers=yes

.PHONY: all verify core module kernel c-kernel check clean

all: check

verify:
	$(PYTHON) verify.py

core:
	$(CARGO) metadata --offline --format-version 1 > /dev/null
	$(CARGO) test --offline

module:
	$(MAKE) -C kernel_module lint-text host-test build-status

kernel:
	cd $(KERNEL_DIR) && as --64 boot.S -o boot.o
	cd $(KERNEL_DIR) && RUSTFLAGS="$(KERNEL_RUSTFLAGS)" \
	  $(CARGO) +nightly build --release --target $(KERNEL_TARGET) \
	    -Zjson-target-spec -Zbuild-std=core,panic_abort
	cd $(KERNEL_DIR) && objcopy -O binary \
	  target/x86_64-weaveos/release/weave-os-kernel kernel.bin
	@echo "built $(KERNEL_ELF) and $(KERNEL_DIR)/kernel.bin"

c-kernel:
	$(MAKE) -C weave_os_kernel

check: verify core

clean:
	-$(CARGO) clean
	-$(MAKE) -C kernel_module clean-host
	-$(MAKE) -C weave_os_kernel clean
	-rm -f $(KERNEL_DIR)/boot.o $(KERNEL_DIR)/kernel.bin

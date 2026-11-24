# Makefile — Kuramoto OS / Tri-Domain OS kernel module build
#
# Builds three loadable kernel modules:
#   kuramoto_sched.ko     — sched_class port (kuramoto_sched.c + kuramoto_math.c)
#   tridomain_bridge.ko   — Tri-Domain Bridge + syscalls 100-105 (tridomain_bridge.c + cpbl_kernel.c)
#   kuramoto_test.ko      — self-test module (test_module.c)
#
# The math and CPBL cores are compiled into their parent modules via
# textual #include (kuramoto_sched.c includes kuramoto_math.c; tridomain_bridge.c
# includes cpbl_kernel.c; test_module.c includes both).  This keeps each .ko
# self-contained while preserving separate .c files for inspection.

# Module objects
obj-m += kuramoto_sched.o
obj-m += tridomain_bridge.o
obj-m += kuramoto_test.o

# Kernel build directory (override with: make KDIR=/path/to/kernel/build)
KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

# Extra compiler flags: treat the research code as out-of-tree, allow
# forward declarations that vary across kernel versions.
ccflags-y := -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

# FIX-K19b: `clean` used to unconditionally recurse into $(KDIR), so on any
# machine without a kernel build tree it failed before removing the host
# artefacts it is supposed to remove.  Remove local artefacts first, then
# recurse only if a kernel tree is actually present.
clean: clean-host
	@if [ -d "$(KDIR)" ]; then \
	  $(MAKE) -C $(KDIR) M=$(PWD) clean; \
	else \
	  echo "KERNEL_CLEAN_SKIPPED KDIR=$(KDIR) absent"; \
	fi

clean-host:
	rm -f $(HOST_TEST_BIN) host_tests/.hostcc_probe.c \
	      host_tests/.hostcc_probe$(EXE_SUFFIX)

# ── Verification targets ───────────────────────────────────────────
#
# FIX-K11 (KERNEL_DEEP_DIVE.md): the old `make check` ran
# validate_kernel_module.py, which is textual/regex inspection only —
# no compiler is ever invoked — yet KERNEL_EVIDENCE_AUDIT.md cited its
# "48/48 PASS" alongside genuine build evidence.  The name overstated
# what was proven (it is exactly how K15/K17, two P0 numeric defects,
# survived "48/48 PASS").
#
# So: `check` now really compiles and runs something, and the purely
# textual pass has been renamed `lint-text` to say what it is.
#
#   make lint-text   — textual inspection (fast, no compiler)
#   make compile     — really compile the fixed-point math core
#   make host-test   — compile AND execute it (23 assertions)
#   make build-status— report honestly whether a .ko build is possible

EXE_SUFFIX := $(if $(filter Windows_NT,$(OS)),.exe,)
HOST_CFLAGS ?= -O1 -std=gnu99 -Wall -Wextra
HOST_TEST_SRC := host_tests/kuramoto_math_host_test.c
HOST_TEST_BIN := host_tests/kuramoto_math_host_test$(EXE_SUFFIX)

# FIX-K19 (KERNEL_DEEP_DIVE.md §6.2): HOST_CC used to be hard-coded to `gcc`.
# That assumes the first `gcc` on PATH can actually build a hosted binary.
# It often cannot: on Windows the first `gcc` is frequently a binutils-only
# install with no libc headers, so the compile dies with
#   fatal error: stdio.h: No such file or directory
# and the verification looks broken even though the code is fine.
#
# Rather than hard-code one machine's path, probe the candidates and use the
# first one that can really compile a trivial program.  Override explicitly
# with: make host-test HOST_CC=/path/to/gcc
HOST_CC_CANDIDATES ?= gcc cc clang
HOST_CC ?= $(shell for c in $(HOST_CC_CANDIDATES); do \
	  printf 'int main(void){return 0;}\n' > host_tests/.hostcc_probe.c; \
	  if "$$c" $(HOST_CFLAGS) -o host_tests/.hostcc_probe$(EXE_SUFFIX) \
	       host_tests/.hostcc_probe.c >/dev/null 2>&1; then \
	    echo "$$c"; break; \
	  fi; \
	done; rm -f host_tests/.hostcc_probe.c host_tests/.hostcc_probe$(EXE_SUFFIX))

lint-text:
	@python3 validate_kernel_module.py || python validate_kernel_module.py

compile:
	@if [ -z "$(HOST_CC)" ]; then \
	  echo "HOST_CC_UNAVAILABLE  none of ($(HOST_CC_CANDIDATES)) can compile"; \
	  echo "HOST_CC_HINT         make host-test HOST_CC=/path/to/working/gcc"; \
	  exit 1; \
	fi
	@echo "using HOST_CC=$(HOST_CC)"
	$(MAKE) --no-print-directory $(HOST_TEST_BIN)

$(HOST_TEST_BIN): $(HOST_TEST_SRC) kuramoto_math.c kuramoto_math.h
	$(HOST_CC) $(HOST_CFLAGS) -I host_tests/stub -I . -o $@ $(HOST_TEST_SRC) -lm

host-test: compile
	$(HOST_TEST_BIN)

# build-status — emit a machine-greppable marker so CI can distinguish
# "the module builds and passes" from "the module was never built here".
build-status:
	@if [ -d "$(KDIR)" ]; then \
		echo "KERNEL_BUILD_AVAILABLE KDIR=$(KDIR)"; \
	else \
		echo "KERNEL_BUILD_SKIPPED   KDIR=$(KDIR) absent"; \
		echo "KERNEL_BUILD_REASON    sched_class internals (struct rq,"; \
		echo "                       resched_curr, DEQUEUE_SLEEP) are not"; \
		echo "                       exported to out-of-tree modules; see"; \
		echo "                       FIX-K10 in KERNEL_DEEP_DIVE.md"; \
	fi

check: lint-text host-test build-status

.PHONY: all modules clean clean-host check lint-text compile host-test build-status

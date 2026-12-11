# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The QNX-Sentinel Authors
#
# QNX-Sentinel build system (QNX SDP 8.0, qcc toolchain).
#
#   source ~/qnx800/qnxsdp-env.sh     # sets QNX_HOST / QNX_TARGET / PATH
#   make                              # x86_64 (QEMU) build
#   make ARCH=aarch64le               # Raspberry Pi 4/5 or other ARMv8 targets
#   make WERROR=1                     # treat warnings as errors (CI)
#   make deploy                       # QEMU: build, boot, scp to /tmp
#   make autotest                     # QEMU: end-to-end test (selftest, hang, secpol)
#   make run                          # QEMU: live dashboard + hang scenario
#   (set QNX_VM_IP=<addr> to use an already running target)
#
# Output: build/<arch>/{sentinel_resmgr,sentinel_cli,demo_workload}

ARCH     ?= x86_64
WERROR   ?= 0
DEBUG    ?= 0

ifeq ($(ARCH),x86_64)
  QCC_VARIANT := gcc_ntox86_64
else ifeq ($(ARCH),aarch64le)
  QCC_VARIANT := gcc_ntoaarch64le
else
  $(error Unsupported ARCH '$(ARCH)': use ARCH=x86_64 or ARCH=aarch64le)
endif

CC       := qcc
BUILDDIR := build/$(ARCH)
OBJDIR   := $(BUILDDIR)/obj

# gnu17 = ISO C17 + GNU extensions; _QNX_SOURCE exposes the full QNX API
# (sys/neutrino.h, procfs debug structures, resmgr/iofunc layer).
CSTD     := -std=gnu17 -D_QNX_SOURCE
WARN     := -Wall -Wextra -Wshadow -Wformat=2 -Wstrict-prototypes \
            -Wmissing-prototypes -Wpointer-arith -Wcast-qual -Wundef
ifeq ($(WERROR),1)
  WARN   += -Werror
endif
ifeq ($(DEBUG),1)
  OPT    := -O0 -g3
else
  OPT    := -O2 -g
endif

CFLAGS   := -V$(QCC_VARIANT) $(CSTD) $(OPT) $(WARN) -Iinclude -MMD -MP
LDFLAGS  := -V$(QCC_VARIANT)
# Everything we use (resmgr/dispatch/iofunc, pthreads, procfs, ClockCycles)
# lives in QNX libc. No -lsocket: QNX-Sentinel never touches the network stack.
LDLIBS   :=

BINS := $(BUILDDIR)/sentinel_resmgr $(BUILDDIR)/sentinel_cli $(BUILDDIR)/demo_workload

RESMGR_OBJS := $(OBJDIR)/sentinel_resmgr.o $(OBJDIR)/proc_inspector.o
CLI_OBJS    := $(OBJDIR)/sentinel_cli.o    $(OBJDIR)/proc_inspector.o
DEMO_OBJS   := $(OBJDIR)/demo_workload.o   $(OBJDIR)/proc_inspector.o

.PHONY: all clean check-env deploy run autotest info

all: check-env $(BINS)

check-env:
	@command -v $(CC) >/dev/null 2>&1 || { \
	  echo "error: '$(CC)' not found. Run: source <SDP>/qnxsdp-env.sh" >&2; exit 1; }
	@test -n "$(QNX_TARGET)" || { \
	  echo "error: QNX_TARGET is not set. Run: source <SDP>/qnxsdp-env.sh" >&2; exit 1; }

$(OBJDIR)/%.o: src/%.c | $(OBJDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILDDIR)/sentinel_resmgr: $(RESMGR_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILDDIR)/sentinel_cli: $(CLI_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILDDIR)/demo_workload: $(DEMO_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(OBJDIR):
	@mkdir -p $@

deploy: all
	./scripts/run_qemu_demo.sh --deploy-only --arch $(ARCH)

run: all
	./scripts/run_qemu_demo.sh --demo --arch $(ARCH)

autotest: all
	./scripts/run_qemu_demo.sh --auto-test --arch $(ARCH)

info:
	@echo "ARCH=$(ARCH) VARIANT=$(QCC_VARIANT)"
	@echo "QNX_HOST=$(QNX_HOST)"
	@echo "QNX_TARGET=$(QNX_TARGET)"

clean:
	rm -rf build

-include $(wildcard $(OBJDIR)/*.d)

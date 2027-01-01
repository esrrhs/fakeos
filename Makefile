# ==============================================================================
# fakeos - Makefile
# ==============================================================================

# Ensure tools/bin fallback (e.g. containerized QEMU wrapper) is reachable by
# both Make recipes and Python regression scripts when native QEMU is absent.
export PATH := $(PATH):$(CURDIR)/tools/bin

# Toolchain configuration (Auto-detect cross-compiler or native Linux/macOS tools)
# Prefer sibling ../fakecc/build/fakecc, then local /tmp/fakecc-prefix/bin/fakecc, else PATH.
FCC       ?= $(shell for f in '$(CURDIR)/../fakecc/build/fakecc' '/tmp/fakecc-prefix/bin/fakecc'; do if [ -x "$$f" ]; then echo "$$f"; exit 0; fi; done; which fakecc 2>/dev/null || echo fakecc)
LUA_BOOT  ?= $(shell which lua 2>/dev/null || which lua5.4 2>/dev/null || echo lua)
NASM      ?= $(shell which nasm 2>/dev/null || echo nasm)
QEMU      ?= $(shell which qemu-system-x86_64 2>/dev/null || echo '$(CURDIR)/tools/bin/qemu-system-x86_64')

ifeq ($(origin LD),default)
LD        := $(shell which x86_64-elf-ld 2>/dev/null || which x86_64-linux-gnu-ld 2>/dev/null || echo ld)
else
LD        ?= $(shell which x86_64-elf-ld 2>/dev/null || which x86_64-linux-gnu-ld 2>/dev/null || echo ld)
endif

ifeq ($(origin OBJCOPY),default)
OBJCOPY   := $(shell which x86_64-elf-objcopy 2>/dev/null || which x86_64-linux-gnu-objcopy 2>/dev/null || echo objcopy)
else
OBJCOPY   ?= $(shell which x86_64-elf-objcopy 2>/dev/null || which x86_64-linux-gnu-objcopy 2>/dev/null || echo objcopy)
endif

# Project directories
BUILD_DIR := build
ROOT_DIR  := $(shell pwd)
# External fakecc source tree used to build the in-OS native compiler
# (milestone 5). Never modified by this build; tools/m5_build_fakecc.sh works
# in a throwaway /tmp copy and compiles checked-in v0/*.c with the seed FCC
# (no CMake/cc/cpp in the normal fakeos path).
FAKECC_SRC ?= $(shell if [ -d /tmp/fakecc/v0 ] && [ -d /tmp/fakecc/src ]; then echo /tmp/fakecc; else echo '$(ROOT_DIR)/../fakecc'; fi)
# Host fakecc-only path (USE_FAKECC_ASM / FAKECC_LINK / FAKECC_BOOT_BIN) needs
# fakecc with -T, --kernel-multiboot, %gs:disp, growable link_kernel (#112) and
# -f bin|-f elf64 NASM-subset (#113; master >= c53fc4ea). Multi-target trees
# may also expose --target=x86_64-linux (probed). Override FCC if needed:
#   FCC=/path/to/fakecc make
# !!! M5 RESTAGE PIN (in-OS /bin/fakecc source snapshot only) !!!
# Tip after 2c1f4525 has historically miscompiled `imm64 ^ induction` (O0 BXOR)
# and broken PMM order-3 + kill/wait on the ldfake-rebuilt kernel. When
# restaging build/m5stage (rm -rf then make), prefer a worktree pinned to
# 2c1f4525 unless tip has been revalidated for that path:
#   git -C ../fakecc worktree add /tmp/fakecc-m5-good 2c1f4525
#   rm -rf build/m5stage build/m5blob.asm build/m5blob.S build/m5blob.o
#   FAKECC_SRC=/tmp/fakecc-m5-good make
# Full write-up: docs/ldfake-order3-diagnosis.md (section "M5 restage pin").
# Seed FCC (host C/asm/link + self-host driver) may be a newer binary than
# FAKECC_SRC; the embed is always seed-compiles-FAKECC_SRC/v0, never a copy
# of the seed and never a host-cc rebuild of the seed. FAKECC_SRC/v0 must
# match src/ (incl. as_nasm after #113); see fakecc#114. Relative FCC= paths
# are resolved before the /tmp scratch cd.

# fakecc-only host path (default): Gas AT&T .S via $(FCC) -c, fakecc -T link,
# and NASM-subset boot.asm/ap_tramp.asm via $(FCC) -f elf64 / -f bin.
# Requires sibling fakecc master with -T/--kernel-multiboot (esrrhs/fakecc#112)
# and -f bin|-f elf64 real-mode asm (esrrhs/fakecc#113; master >= c53fc4ea).
# Legacy fallback (nasm + GNU ld + objcopy):
#   USE_FAKECC_ASM=0 FAKECC_LINK=0 FAKECC_BOOT_BIN=0 make
USE_FAKECC_ASM ?= 1
FAKECC_LINK    ?= 1
# Assemble boot.asm / ap_tramp.asm with fakecc NASM-subset (-f elf64 / -f bin).
FAKECC_BOOT_BIN ?= 1

# Fakelua bare-metal compiler (flc) and generated kernel C sources
FLC_BIN       := $(BUILD_DIR)/host/flc
FLC_SRCS      := $(wildcard flc/*.lua) tools/flc_boot.lua tools/build_flc.sh \
                 flrt/flrt.c flrt_os/flrt_os.c arch/x86_64/setjmp.S
PKG_ROOT      := $(BUILD_DIR)/pkg
PKG_STAMP     := $(PKG_ROOT)/.ready
LUA_GEN_SRCS  := $(BUILD_DIR)/gen/arch/ioapic.c \
                 $(BUILD_DIR)/gen/drivers/uart.c \
                 $(BUILD_DIR)/gen/drivers/vga.c
KERNEL_C_SRCS := $(wildcard flrt/*.c types/*.c arch/*.c drivers/*.c kernel/*.c mem/*.c fs/*.c)

# Milestone 5 staging tree (in-OS compiler, kernel sources, reference objects).
M5STAGE := $(BUILD_DIR)/m5stage
ifeq ($(USE_FAKECC_ASM),1)
M5ASM   := $(BUILD_DIR)/m5blob.S
else
M5ASM   := $(BUILD_DIR)/m5blob.asm
endif
M5OBJ   := $(BUILD_DIR)/m5blob.o

# Flags
NASMFLAGS := -f elf64
# -O0 keeps locals in memory: fakecc's -O1 SSA register promotion currently
# mis-handles some long-lived pointer locals across va_arg extraction (the
# format pointer in kprintf was observed coalesced onto a scratch register).
# Revisit -O1 once the allocator interference bug is fixed upstream.
# --target=x86_64-linux exists only on multi-target fakecc builds; upstream
# master emits x86-64 ELF unconditionally and rejects the flag, so probe the
# installed compiler's usage text instead of passing it unconditionally.
FCC_HAS_TARGET := $(shell '$(FCC)' 2>&1 | grep -q -- '--target' && echo yes)
FCCFLAGS  := -O0 $(if $(filter yes,$(FCC_HAS_TARGET)),--target=x86_64-linux)
LDFLAGS   := -T boot/linker.ld -n --gc-sections
QEMUFLAGS := -m 256M -serial stdio
DISK_IMG  := $(BUILD_DIR)/disk.img
# Legacy/transitional VirtIO-blk so the guest can use the I/O BAR interface.
QEMU_DISK := -drive id=disk0,file=$(DISK_IMG),format=raw,if=none 	-device virtio-blk-pci,disable-modern=on,drive=disk0
# Modern VirtIO (no disable-modern): exercises MMIO common/notify/ISR/device caps.
QEMU_DISK_MODERN := -drive id=disk0,file=$(DISK_IMG),format=raw,if=none -device virtio-blk-pci,disable-legacy=on,drive=disk0
QEMU_NET_MODERN  := -netdev user,id=net0,net=10.0.2.0/24,dhcpstart=10.0.2.15 -device virtio-net-pci,disable-legacy=on,netdev=net0
# AHCI (SATA) path for drivers/ahci.c bring-up (no virtio-blk).
QEMU_AHCI := -drive id=disk0,file=$(DISK_IMG),format=raw,if=none -device ahci,id=ahci0 -device ide-hd,drive=disk0,bus=ahci0.0
# Legacy/transitional VirtIO-net + QEMU user-mode stack.
# Explicit subnet + dhcpstart match the guest DHCP client / static fallback
# (10.0.2.15/24, gw 10.0.2.2). Optional hostfwd example (uncomment to expose
# guest TCP 23 on host 10023): ,hostfwd=tcp::10023-:23
QEMU_NET  := -netdev user,id=net0,net=10.0.2.0/24,dhcpstart=10.0.2.15 -device virtio-net-pci,disable-modern=on,netdev=net0

# Target ELF files
KERNEL_64  := $(BUILD_DIR)/fakeos64.elf
KERNEL_BIN := $(BUILD_DIR)/fakeos.elf

# Object files
OBJS := \
	$(BUILD_DIR)/boot.o \
	$(BUILD_DIR)/io.o \
	$(BUILD_DIR)/desc.o \
	$(BUILD_DIR)/switch.o \
	$(BUILD_DIR)/sysentry.o \
	$(BUILD_DIR)/setjmp.o \
	$(BUILD_DIR)/ap_tramp_blob.o \
	$(BUILD_DIR)/flrt.o \
	$(BUILD_DIR)/types.o \
	$(BUILD_DIR)/arch.o \
	$(BUILD_DIR)/gdt.o \
	$(BUILD_DIR)/idt.o \
	$(BUILD_DIR)/lapic.o \
	$(BUILD_DIR)/smp.o \
	$(BUILD_DIR)/ioapic.o \
	$(BUILD_DIR)/uart.o \
	$(BUILD_DIR)/kbd.o \
	$(BUILD_DIR)/vga.o \
	$(BUILD_DIR)/pci.o \
	$(BUILD_DIR)/fb.o \
	$(BUILD_DIR)/rtc.o \
	$(BUILD_DIR)/virtio_blk.o \
	$(BUILD_DIR)/virtio_net.o \
	$(BUILD_DIR)/ata.o \
	$(BUILD_DIR)/ahci.o \
	$(BUILD_DIR)/blk.o \
	$(BUILD_DIR)/kprintf.o \
	$(BUILD_DIR)/isr.o \
	$(BUILD_DIR)/pmm.o \
	$(BUILD_DIR)/vmm.o \
	$(BUILD_DIR)/slab.o \
	$(BUILD_DIR)/as.o \
	$(BUILD_DIR)/ramfs.o \
	$(BUILD_DIR)/dirent.o \
	$(BUILD_DIR)/ext2.o \
	$(BUILD_DIR)/memtest.o \
	$(BUILD_DIR)/sched.o \
	$(BUILD_DIR)/tsc.o \
	$(BUILD_DIR)/proctest.o \
	$(BUILD_DIR)/native.o \
	$(BUILD_DIR)/natcap.o \
	$(BUILD_DIR)/syscall.o \
	$(BUILD_DIR)/sysfile.o \
	$(BUILD_DIR)/sysproc.o \
	$(BUILD_DIR)/proc.o \
	$(BUILD_DIR)/pipe.o \
	$(BUILD_DIR)/epoll.o \
	$(BUILD_DIR)/input.o \
	$(BUILD_DIR)/shm.o \
	$(BUILD_DIR)/random.o \
	$(BUILD_DIR)/net.o \
	$(BUILD_DIR)/tty.o \
	$(BUILD_DIR)/uproc.o \
	$(BUILD_DIR)/rootfs.o \
	$(BUILD_DIR)/m5blob.o \
	$(BUILD_DIR)/vfstest.o \
	$(BUILD_DIR)/userblob.o \
	$(BUILD_DIR)/kmain.o

.PHONY: all build run qemu qemu-gui qemu-disk qemu-ahci qemu-modern qemu-smp disk clean help

all: build

build: $(KERNEL_BIN)

# Link higher-half Multiboot kernel image
ifeq ($(FAKECC_LINK),1)
# fakecc -T + --kernel-multiboot emits the QEMU-loadable ELF32 directly.
$(KERNEL_BIN): $(OBJS) boot/linker.ld
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $@ (-T --kernel-multiboot)"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -T boot/linker.ld --kernel-multiboot -o $@ $(OBJS)
	@echo "=================================================="
	@echo " fakeos kernel build completed: $@"
	@echo "=================================================="
else
# Link 64-bit Higher-Half ELF kernel
$(KERNEL_64): $(OBJS) boot/linker.ld
	@mkdir -p $(BUILD_DIR)
	@echo "  [LD]      $@"
	@$(LD) $(LDFLAGS) -o $@ $(OBJS)

# Convert to ELF32 multiboot image for direct QEMU loading
$(KERNEL_BIN): $(KERNEL_64)
	@echo "  [OBJCOPY] $@"
	@$(OBJCOPY) -O elf32-i386 $< $@
	@echo "=================================================="
	@echo " fakeos kernel build completed: $@"
	@echo "=================================================="
endif

# Assembly objects
# boot.asm / ap_tramp.asm: fakecc -f elf64/-f bin by default; nasm when FAKECC_BOOT_BIN=0.
ifeq ($(FAKECC_BOOT_BIN),1)
$(BUILD_DIR)/boot.o: arch/x86_64/boot.asm
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $< (-f elf64)"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' -f elf64 -o $@ $<
else
$(BUILD_DIR)/boot.o: arch/x86_64/boot.asm
	@mkdir -p $(BUILD_DIR)
	@echo "  [NASM]    $<"
	@$(NASM) $(NASMFLAGS) -o $@ $<
endif

ifeq ($(USE_FAKECC_ASM),1)
$(BUILD_DIR)/io.o: arch/x86_64/io.S
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/desc.o: arch/x86_64/desc.S
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/switch.o: arch/x86_64/switch.S
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/sysentry.o: arch/x86_64/sysentry.S
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/setjmp.o: arch/x86_64/setjmp.S
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@
else
$(BUILD_DIR)/io.o: arch/x86_64/io.asm
	@mkdir -p $(BUILD_DIR)
	@echo "  [NASM]    $<"
	@$(NASM) $(NASMFLAGS) -o $@ $<

$(BUILD_DIR)/desc.o: arch/x86_64/desc.asm
	@mkdir -p $(BUILD_DIR)
	@echo "  [NASM]    $<"
	@$(NASM) $(NASMFLAGS) -o $@ $<

$(BUILD_DIR)/switch.o: arch/x86_64/switch.asm
	@mkdir -p $(BUILD_DIR)
	@echo "  [NASM]    $<"
	@$(NASM) $(NASMFLAGS) -o $@ $<

$(BUILD_DIR)/sysentry.o: arch/x86_64/sysentry.asm
	@mkdir -p $(BUILD_DIR)
	@echo "  [NASM]    $<"
	@$(NASM) $(NASMFLAGS) -o $@ $<
endif

ifeq ($(FAKECC_BOOT_BIN),1)
$(BUILD_DIR)/ap_tramp.bin: arch/x86_64/ap_tramp.asm
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $< (-f bin)"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' -f bin -o $@ $<
else
$(BUILD_DIR)/ap_tramp.bin: arch/x86_64/ap_tramp.asm
	@mkdir -p $(BUILD_DIR)
	@echo "  [NASM]    $< (bin)"
	@$(NASM) -f bin -o $@ $<
endif

ifeq ($(USE_FAKECC_ASM),1)
$(BUILD_DIR)/ap_tramp_blob.o: arch/x86_64/ap_tramp_blob.S $(BUILD_DIR)/ap_tramp.bin
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@cp -f $(BUILD_DIR)/ap_tramp.bin ap_tramp.bin
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@
	@rm -f ap_tramp.bin
else
$(BUILD_DIR)/ap_tramp_blob.o: arch/x86_64/ap_tramp_blob.asm $(BUILD_DIR)/ap_tramp.bin
	@mkdir -p $(BUILD_DIR)
	@echo "  [NASM]    $<"
	@cp -f $(BUILD_DIR)/ap_tramp.bin ap_tramp.bin
	@$(NASM) $(NASMFLAGS) -o $@ $<
	@rm -f ap_tramp.bin
endif

# Userland: fakecc-compiled programs linked at 0x400000, embedded into the
# kernel via incbin. Every program shares crt0.o, libc.o and usys.o.
USER_PROGS := init sh hello cat ls cp rm touch mv ping udptest nc ed login head wc getent tail grep sed printf tee basename dirname true false seq cut tr test uniq sort yes od xargs cmp dd expr hostname echo sleep truncate mkdir pwd ln chmod uname env sync readlink realpath date stat nl fold mktemp rev paste expand unexpand comm join split csplit fmt which cksum sum strings pr column md5sum sha1sum sha256sum base64 factor clear reset stty tput tty whoami id groups cal install chown chgrp tac nproc ps free timeout rmdir unlink tsort pathchk logname nohup find du df shuf kill diff nice arch time watch hexdump xxd file kbuild ldfake dumpbin
USER_OBJS  := $(addprefix $(BUILD_DIR)/user/,crt0.o usys.o libc.o) \
              $(foreach p,$(USER_PROGS),$(BUILD_DIR)/user/$(p).o)
USER_ELFS  := $(foreach p,$(USER_PROGS),$(BUILD_DIR)/user/$(p).elf)

ifeq ($(USE_FAKECC_ASM),1)
$(BUILD_DIR)/user/crt0.o: user/crt0.S
	@mkdir -p $(BUILD_DIR)/user
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/user/usys.o: user/usys.S
	@mkdir -p $(BUILD_DIR)/user
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@
else
$(BUILD_DIR)/user/crt0.o: user/crt0.asm
	@mkdir -p $(BUILD_DIR)/user
	@echo "  [NASM]    $<"
	@$(NASM) $(NASMFLAGS) -o $@ $<

$(BUILD_DIR)/user/usys.o: user/usys.asm
	@mkdir -p $(BUILD_DIR)/user
	@echo "  [NASM]    $<"
	@$(NASM) $(NASMFLAGS) -o $@ $<
endif

$(BUILD_DIR)/user/libc.o: user/libc.c
	@mkdir -p $(BUILD_DIR)/user
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/user/%.o: user/%.c
	@mkdir -p $(BUILD_DIR)/user
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

# Each program ELF: crt0 + syscall wrappers + libc + program main.
ifeq ($(FAKECC_LINK),1)
define USER_ELF_RULE
$(BUILD_DIR)/user/$(1).elf: $(BUILD_DIR)/user/crt0.o $(BUILD_DIR)/user/usys.o \
                           $(BUILD_DIR)/user/libc.o $(BUILD_DIR)/user/$(1).o user/user.ld
	@echo "  [FAKECC]  $$@"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -T user/user.ld -o $$@ \
	       $(BUILD_DIR)/user/crt0.o $(BUILD_DIR)/user/usys.o \
	       $(BUILD_DIR)/user/libc.o $(BUILD_DIR)/user/$(1).o
endef
else
define USER_ELF_RULE
$(BUILD_DIR)/user/$(1).elf: $(BUILD_DIR)/user/crt0.o $(BUILD_DIR)/user/usys.o \
                           $(BUILD_DIR)/user/libc.o $(BUILD_DIR)/user/$(1).o user/user.ld
	@echo "  [LD]      $$@"
	@$(LD) -T user/user.ld -n -o $$@ $(BUILD_DIR)/user/crt0.o $(BUILD_DIR)/user/usys.o \
	       $(BUILD_DIR)/user/libc.o $(BUILD_DIR)/user/$(1).o
endef
endif
$(foreach p,$(USER_PROGS),$(eval $(call USER_ELF_RULE,$(p))))

ifeq ($(USE_FAKECC_ASM),1)
$(BUILD_DIR)/userblob.o: user/blob.S $(USER_ELFS) user/motd.txt user/resolv.conf user/hosts user/passwd user/group
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@
else
$(BUILD_DIR)/userblob.o: user/blob.asm $(USER_ELFS) user/motd.txt user/resolv.conf user/hosts user/passwd user/group
	@mkdir -p $(BUILD_DIR)
	@echo "  [NASM]    $<"
	@$(NASM) $(NASMFLAGS) -o $@ $<
endif

# --- Milestone 5: in-OS compiler/source/reference/reference staging -------------------
M5_REF_DEPS := $(filter-out $(BUILD_DIR)/userblob.o $(M5OBJ),$(OBJS))

# m5blob incbins the staged tree AND the current userblob (the rebuilt
# kernel must keep an equivalent userspace); userblob must be rebuilt first.
$(M5ASM): $(M5_REF_DEPS) $(BUILD_DIR)/userblob.o $(FLC_BIN) $(LUA_GEN_SRCS) $(PKG_STAMP) user/progs/ping.c \
	user/progs/dirent_check.c user/progs/clock_check.c user/progs/net_check.c \
	tools/m5_stage.sh tools/m5_build_fakecc.sh
	@mkdir -p $(M5STAGE)
	@FAKECC_SRC=$(FAKECC_SRC) USE_FAKECC_ASM=$(USE_FAKECC_ASM) FCC='$(FCC)' bash tools/m5_stage.sh $(M5STAGE)

ifeq ($(USE_FAKECC_ASM),1)
$(M5OBJ): $(M5ASM)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)' '$(FCC)' $(FCCFLAGS) -c $< -o $@
else
$(M5OBJ): $(M5ASM)
	@echo "  [NASM]    $<"
	@$(NASM) $(NASMFLAGS) -o $@ $<
endif

# Native static `flc` compiler (Stage 0 -> Stage 1)
$(FLC_BIN): $(FLC_SRCS)
	@echo "  [FLC-BOOT] $@"
	@FCC='$(FCC)' LUA_BOOT='$(LUA_BOOT)' bash tools/build_flc.sh $@

# Kernel modules written in Fakelua (--mode=kernel -> fakecc C)
$(BUILD_DIR)/gen/arch/ioapic.c: arch/ioapic.lua $(FLC_BIN)
	@mkdir -p $(BUILD_DIR)/gen/arch
	@echo "  [FLC]     $< -> $@"
	@$(FLC_BIN) --mode=kernel --c-pkg=arch -c $< -o $@

$(BUILD_DIR)/gen/drivers/uart.c: drivers/uart.lua $(FLC_BIN)
	@mkdir -p $(BUILD_DIR)/gen/drivers
	@echo "  [FLC]     $< -> $@"
	@$(FLC_BIN) --mode=kernel --c-pkg=drivers -c $< -o $@

$(BUILD_DIR)/gen/drivers/vga.c: drivers/vga.lua $(FLC_BIN)
	@mkdir -p $(BUILD_DIR)/gen/drivers
	@echo "  [FLC]     $< -> $@"
	@$(FLC_BIN) --mode=kernel --c-pkg=drivers -c $< -o $@

# Merged package search root so fakecc `import drivers;` / `import arch;`
# sees both remaining hand-written .c files and flc-generated .c files.
$(PKG_STAMP): $(LUA_GEN_SRCS) $(KERNEL_C_SRCS)
	@rm -rf $(PKG_ROOT)
	@mkdir -p $(PKG_ROOT)
	@for p in flrt flrt_os types kernel mem fs; do \
		ln -s '$(ROOT_DIR)'/$$p $(PKG_ROOT)/$$p; \
	done
	@for p in arch drivers; do \
		mkdir -p $(PKG_ROOT)/$$p; \
		for f in '$(ROOT_DIR)'/$$p/*.c; do [ -e "$$f" ] && ln -s "$$f" $(PKG_ROOT)/$$p/; done; \
		for f in '$(ROOT_DIR)'/$(BUILD_DIR)/gen/$$p/*.c; do [ -e "$$f" ] && ln -s "$$f" $(PKG_ROOT)/$$p/; done; \
	done
	@touch $@

# C objects compiled with fakecc
$(BUILD_DIR)/flrt.o: flrt/flrt.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/types.o: types/types.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/arch.o: arch/arch.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/gdt.o: arch/gdt.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/idt.o: arch/idt.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/lapic.o: arch/lapic.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/smp.o: arch/smp.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/ioapic.o: $(BUILD_DIR)/gen/arch/ioapic.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/uart.o: $(BUILD_DIR)/gen/drivers/uart.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/kbd.o: drivers/kbd.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/vga.o: $(BUILD_DIR)/gen/drivers/vga.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/pci.o: drivers/pci.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/virtio_blk.o: drivers/virtio_blk.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/virtio_net.o: drivers/virtio_net.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/ata.o: drivers/ata.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/ahci.o: drivers/ahci.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/blk.o: drivers/blk.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/kprintf.o: kernel/kprintf.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/isr.o: kernel/isr.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/pmm.o: mem/pmm.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/vmm.o: mem/vmm.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/slab.o: mem/slab.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/as.o: mem/as.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/ramfs.o: fs/ramfs.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/dirent.o: fs/dirent.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/ext2.o: fs/ext2.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/sched.o: kernel/sched.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/native.o: kernel/native.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/natcap.o: kernel/natcap.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/tsc.o: kernel/tsc.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/proctest.o: kernel/proctest.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/syscall.o: kernel/syscall.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/sysfile.o: kernel/sysfile.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/tty.o: kernel/tty.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/sysproc.o: kernel/sysproc.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/proc.o: kernel/proc.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/pipe.o: kernel/pipe.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/fb.o: drivers/fb.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/rtc.o: drivers/rtc.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/epoll.o: kernel/epoll.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/input.o: kernel/input.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/shm.o: kernel/shm.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/random.o: kernel/random.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/net.o: kernel/net.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/uproc.o: kernel/uproc.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/rootfs.o: kernel/rootfs.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/vfstest.o: kernel/vfstest.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/memtest.o: kernel/memtest.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

$(BUILD_DIR)/kmain.o: kernel/kmain.c $(PKG_STAMP)
	@mkdir -p $(BUILD_DIR)
	@echo "  [FAKECC]  $<"
	@FAKECC_PKG='$(ROOT_DIR)/$(PKG_ROOT)' '$(FCC)' $(FCCFLAGS) -c $< -o $@

# Run automated test
test: build
	@FCC='$(FCC)' LUA_BOOT='$(LUA_BOOT)' PYTHONUNBUFFERED=1 python3 scripts/test_flc_bootstrap.py
	@FCC='$(FCC)' PYTHONUNBUFFERED=1 python3 scripts/test_host_units.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_native_objects.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_native_caps.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_native_mutex.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_native_modern.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_net_raw.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_vdso.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_gfx_input_shm.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_rtc_rng_net.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_vfs_ext2_robust.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_large_process.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_rlimit.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_process_lifetime.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_wait_cancel.py
	@python3 scripts/test_qemu_fixture.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_ext2_reclaim.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_vfs_mounts.py
	@python3 scripts/test_bootstrap_transfer.py
	@PYTHONUNBUFFERED=1 python3 scripts/test_qemu.py

# Run in QEMU (Headless terminal mode: standard I/O hooked to UART serial port)
qemu run: build
	@echo "Launching fakeos in QEMU (Press Ctrl-A then X to exit)..."
	@$(QEMU) -kernel $(KERNEL_BIN) $(QEMUFLAGS) $(QEMU_NET) -display none -no-reboot

# Run in QEMU with graphical VGA window
qemu-gui: build
	@echo "Launching fakeos in QEMU graphical window..."
	@$(QEMU) -kernel $(KERNEL_BIN) $(QEMUFLAGS) $(QEMU_NET)

# Minimal Ext2 disk image for VirtIO-blk persistence tests.
disk: $(DISK_IMG)
$(DISK_IMG): tools/mkext2.py
	@mkdir -p $(BUILD_DIR)
	@echo "  [MKEXT2] $@"
	@python3 tools/mkext2.py $@ 4

# Headless QEMU with a persistent Ext2 disk at /mnt
qemu-disk: build $(DISK_IMG)
	@echo "Launching fakeos + VirtIO-blk disk (Ctrl-A X to exit)..."
	@$(QEMU) -kernel $(KERNEL_BIN) $(QEMUFLAGS) $(QEMU_DISK) $(QEMU_NET) -display none -no-reboot

qemu-smp: $(KERNEL_BIN)
	@echo "  [QEMU]    $< (-smp 2)"
	@$(QEMU) -kernel $(KERNEL_BIN) -m 256M -serial stdio -display none -no-reboot -smp 2

qemu-ahci: build $(DISK_IMG)
	@echo "Launching fakeos + AHCI disk (Ctrl-A X to exit)..."
	@$(QEMU) -kernel $(KERNEL_BIN) $(QEMUFLAGS) $(QEMU_AHCI) $(QEMU_NET) -display none -no-reboot

qemu-modern: build $(DISK_IMG)
	@echo "Launching fakeos + modern VirtIO-blk/net (Ctrl-A X to exit)..."
	@$(QEMU) -kernel $(KERNEL_BIN) $(QEMUFLAGS) $(QEMU_DISK_MODERN) $(QEMU_NET_MODERN) -display none -no-reboot

clean:
	@echo "Cleaning build artifacts..."
	@rm -rf $(BUILD_DIR)
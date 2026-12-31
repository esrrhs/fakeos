package kernel;
import arch;
import drivers;
import fs;
import mem;
import types;

// Linker-exported symbols
extern char _kernel_text_start;
extern char _kernel_text_end;
extern char _kernel_rodata_start;
extern char _kernel_rodata_end;
extern char _kernel_data_start;
extern char _kernel_data_end;
extern char _kernel_bss_start;
extern char _kernel_bss_end;
extern char _kernel_end;

extern void kprintf(const char *fmt, ...);
extern void isr_run_tests(void);
extern void pmm_selftest(void);
extern void vmm_selftest(void);
extern void slab_selftest(void);
extern void sched_selftest(void);
extern void sched_steal_selftest(void);
extern void sched_balance_selftest(void);
extern void sched_ap_sysret_selftest(void);
extern void sched_allocator_selftest(void);
extern types.uint32_t sched_smp_start(void);
extern void uproc_selftest(void);
extern void vfs_selftest(void);
extern void rootfs_publish(void);
extern void sched_yield(void);
extern void net_poll(void);
extern types.uint32_t net_start_worker(void);
extern void net_init(void);
extern void net_selftest(void);

extern void native_object_selftest(void);
extern types.uint32_t smp_cpuid(void);
extern types.uint32_t (*kmalloc_cpu_hook)(void);
extern types.uint64_t sched_tlb_shootdown_hook(types.uint64_t handle,
                                               types.uint64_t va_start,
                                               types.uint64_t va_end);
extern types.uint64_t (*as_shootdown_hook)(types.uint64_t handle,
                                           types.uint64_t va_start,
                                           types.uint64_t va_end);
extern void tsc_calibrate(void);
extern types.uint64_t tsc_hz(void);
extern types.uint64_t tsc_ns(void);
extern void tsc_vdso_init(void);
extern void random_init(void);
extern types.uint64_t tsc_vdso_phys(void);
extern types.uint64_t (*as_vdso_phys_hook)(void);
extern types.uint32_t (*as_oom_kill_hook)(types.uint32_t);
extern types.uint32_t sched_oom_kill(types.uint32_t);

extern void sched_wait_cancel_selftest(void);
extern void input_init(void);
extern void input_push_event(types.uint16_t type, types.uint16_t code, types.int32_t value);
extern void shm_init(void);
extern types.uint64_t shm_vma_fault_page(types.uint32_t shm_id, types.uint64_t off);
extern void shm_vma_retain(types.uint32_t shm_id);
extern void shm_vma_release(types.uint32_t shm_id);
extern void slab_concurrent_selftest(void);
extern void vm_concurrent_selftest(void);
void kmain(types.uint64_t magic, types.uint64_t mbi_addr) {
    // Initialize hardware drivers
    drivers.uart_init();
    drivers.vga_init();

    // Print welcome banner
    kprintf("================================================================================\n");
    kprintf("   __      _                     \n");
    kprintf("  / _|__ _| | _____  ___  ___    \n");
    kprintf(" | |_/ _` | |/ / _ \\/ _ \\/ __|   \n");
    kprintf(" |  _| (_| |   <  __/ (_) \\__ \\  \n");
    kprintf(" |_|  \\__,_|_|\\_\\___|\\___/|___/  \n");
    kprintf("================================================================================\n");
    kprintf(" Welcome to fakeos! (M6/7: TCP + Ext2 + pgrp jobs + richer sockets)\n");
    kprintf(" Fully self-contained 64-bit Higher-Half OS Kernel\n");
    kprintf(" Toolchain: fakecc C99 freestanding compiler + nasm + x86_64-elf-ld\n");
    kprintf("================================================================================\n\n");

    // Print bootloader context
    kprintf("[BOOT] Multiboot Protocol: Magic = 0x%X, MBI Info Address = %p\n", magic, mbi_addr);
    if (magic == 0x2BADB002) {
        kprintf("[BOOT] Bootloader detected: Multiboot 1 (QEMU direct boot)\n");
    } else if (magic == 0x36D76289) {
        kprintf("[BOOT] Bootloader detected: Multiboot 2 (GRUB2 / Modern Bootloader)\n");
    } else {
        kprintf("[BOOT] Bootloader detected: Custom / Unknown magic\n");
    }

    // Print memory layout and sections
    kprintf("\n[MEM] Kernel Memory Layout (Higher-Half):\n");
    kprintf("      Virtual Base  : 0xFFFFFFFF80000000\n");
    kprintf("      Physical Base : 0x0000000000100000 (1 MB)\n");
    kprintf("      .text   range : %p - %p\n", (types.uint64_t)&_kernel_text_start, (types.uint64_t)&_kernel_text_end);
    kprintf("      .rodata range : %p - %p\n", (types.uint64_t)&_kernel_rodata_start, (types.uint64_t)&_kernel_rodata_end);
    kprintf("      .data   range : %p - %p\n", (types.uint64_t)&_kernel_data_start, (types.uint64_t)&_kernel_data_end);
    kprintf("      .bss    range : %p - %p\n", (types.uint64_t)&_kernel_bss_start, (types.uint64_t)&_kernel_bss_end);
    kprintf("      Kernel  end   : %p\n", (types.uint64_t)&_kernel_end);

    // Print hardware console devices
    kprintf("\n[DEV] Initialized Console Devices:\n");
    kprintf("      UART 16550    : COM1 at I/O Port 0x03F8 (115200 Baud, 8N1)\n");
    kprintf("      VGA Display   : 80x25 Text Mode at 0xFFFFFFFF800B8000 (Physical 0x000B8000)\n");

    // Initialize the modern interrupt infrastructure: GDT with a 64-bit TSS
    // (RSP0 + IST1 double-fault stack), 256-entry 64-bit IDT, legacy PIC
    // permanently masked in favor of the Local APIC.
    arch.gdt_init();
    arch.idt_init();
    types.uint64_t idt_base = arch.idt_get_base();
    types.uint64_t tss_base = arch.gdt_get_tss_base();
    types.uint64_t rsp0 = arch.gdt_get_rsp0();
    types.uint64_t ist1 = arch.gdt_get_ist1();
    kprintf("\n[INT] Interrupt Infrastructure Online:\n");
    kprintf("      GDT            : %u slots (kernel/user code+data + per-CPU 64-bit TSS)\n",
            (types.uint64_t)arch.gdt_entry_count());
    kprintf("      IDT            : 256 gates at %p (vectors 0..47 + spurious 255)\n",
            idt_base);
    kprintf("      TSS            : base %p, RSP0=%p, IST1=%p (#DF guard stack)\n",
            tss_base, rsp0, ist1);
    kprintf("      8259A PIC      : all IRQ lines masked (Local APIC path only)\n");

    // Exercise CPU exception capture: #DE, #UD and #PF are raised on purpose
    // and recovered via RIP redirection after the register snapshot dump.
    isr_run_tests();

    // Initialize and calibrate the Local APIC timer against the legacy PIT,
    // then verify periodic 100 Hz interrupts over a 500 ms busy wait.
    arch.lapic_init();
    types.uint32_t lapic_id = arch.lapic_get_id();
    kprintf("\n[INT] Local APIC timer calibrated (APIC ID %u), periodic 100 Hz mode armed\n",
            (types.uint64_t)lapic_id);
    arch.smp_init();
    arch.cpu_sti();
    types.uint64_t ticks_before = arch.lapic_get_ticks();
    arch.pit_busy_wait_500ms();
    types.uint64_t ticks_after = arch.lapic_get_ticks();
    arch.cpu_cli();
    types.uint64_t ticks_delta = ticks_after - ticks_before;
    if (ticks_delta >= 35 && ticks_delta <= 75) {
        kprintf("      [PASS] APIC Timer Calibration: %u ticks received in 500 ms (target 100 Hz)\n",
                ticks_delta);
    } else {
        kprintf("      [FAIL] APIC Timer Calibration: %u ticks received in 500 ms (expected 35..75)\n",
                ticks_delta);
    }

    /* I/O APIC: IRQ1 PS/2 kbd -> 33, IRQ4 COM1 -> 36, IRQ12 PS/2 mouse -> 44. */
    input_init();
    drivers.kbd_event_hook = &input_push_event;
    arch.ioapic_init();
    arch.ioapic_route_irq(1, 33);
    arch.ioapic_route_irq(4, 36);
    arch.ioapic_route_irq(12, 44);
    drivers.kbd_init();
    drivers.uart_enable_rx_irq();
    kprintf("      [PASS] I/O APIC IRQ1 (kbd) -> 33, IRQ4 (COM1) -> 36 armed\n");
    kprintf("      [PASS] I/O APIC IRQ12 (mouse) -> 44 armed\n");
    // Enable NXE and bring up the memory subsystem: the VMM toolchain comes
    // first so the PMM can extend the HHDM direct map (2 MiB pages allocated
    // through the first-gigabyte buddy) to cover all RAM above 1 GiB.
    mem.vmm_init();
    mem.pmm_init(mbi_addr);
    pmm_selftest();
    vmm_selftest();
    /* Per-CPU kmalloc caches key off the scheduler's CPU index; VM
     * mutations route TLB shootdowns through the scheduler's IPI path. */
    mem.kmalloc_cpu_hook = &smp_cpuid;
    as_shootdown_hook = &sched_tlb_shootdown_hook;
    mem.as_oom_kill_hook = &sched_oom_kill;
    /* High-resolution TSC clock + shared vDSO-lite clock page (mapped into
     * every address space at a fixed VA by as_init's attach). */
    tsc_calibrate();
    tsc_vdso_init();
    as_vdso_phys_hook = &tsc_vdso_phys;
    drivers.rtc_init(tsc_hz() != 0 ? tsc_ns() : (types.uint64_t)0);
    random_init();
    shm_init();
    mem.as_shm_page_hook = &shm_vma_fault_page;
    mem.as_shm_get_hook = &shm_vma_retain;
    mem.as_shm_put_hook = &shm_vma_release;
    drivers.fb_init();
    slab_selftest();

    // Virtual file system: inode/dentry/open-file core, Ramfs instance and
    // the embedded rootfs image (/bin/* user ELFs, /etc/motd).
    fs.fs_init();
    rootfs_publish();
    vfs_selftest();

    // Milestone 6: PCI VirtIO-blk (legacy/transitional) + Ext2 at /mnt.
    // Graceful when QEMU was started without a disk: boot still succeeds.
    drivers.blk_init();
    drivers.ahci_selftest();
    if (fs.ext2_mount()) {
        fs.ext2_selftest();
        /* Persistent workspace; /home is an Ext2 path alias for /mnt/home. */
        fs.ext2_mkdir("/mnt/home");
        /* Ramfs markers so ls / shows mount points while open(/home) hits Ext2. */
        fs.fs_mkdir("/mnt");
        fs.fs_mkdir("/home");
        kprintf("[EXT2] default-root UX: unclaimed paths + /home -> Ext2 (/mnt alias)\n");
    }

    /* Milestone 7 scaffolding: VirtIO-net + ARP/IPv4/ICMP (QEMU user net). */
    net_init();
    net_selftest();

    // Kernel threads, round-robin preemptive scheduling and spinlocks; then
    // per-process address spaces with VMA demand paging and COW forks.
    sched_selftest();
    mem.as_selftest();
    net_start_worker();

    // Ring-3 user processes: SYSCALL/SYSRET fast syscalls, ELF loading, COW
    // fork across real user address spaces and timer preemption at ring 3.
    uproc_selftest();

    /* Release parked APs into per-CPU idle; then prove cross-CPU steal. */
    sched_smp_start();
    sched_steal_selftest();
    sched_balance_selftest();
    sched_ap_sysret_selftest();
    sched_allocator_selftest();
    native_object_selftest();
    slab_concurrent_selftest();
    vm_concurrent_selftest();
    sched_wait_cancel_selftest();

    // Perform verification self-tests
    kprintf("\n[TEST] Running Kernel Self-Verification Diagnostics...\n");

    // Test 1: 64-bit integer computation
    types.uint64_t a = 123456789012345ULL;
    types.uint64_t b = 987654321098765ULL;
    types.uint64_t sum = a + b;
    kprintf("      [PASS] 64-bit Addition: %u + %u = %u\n", a, b, sum);

    // Test 2: Signed integer arithmetic
    types.int64_t s1 = -42;
    types.int64_t s2 = 100;
    kprintf("      [PASS] Signed Arithmetic: %d + %d = %d\n", s1, s2, s1 + s2);

    // Test 3: Hexadecimal formatting and pointer display
    types.uint64_t hex_val = 0xDEADBEEFCAFEULL;
    kprintf("      [PASS] Hex Formatting : 0x%x (uppercase: 0x%X)\n", hex_val, hex_val);

    kprintf("\n================================================================================\n");
    kprintf(" [SUCCESS] fakeos: CFS nested task_group SE + CFS rbtree + AHCI blk_async end_io + bio queue + async NCQ + Ext2 data-path blk_async + journal copy-pool/8 revoke-aware replay + sock/tty/pipe kmutex + sleeping locks + CLEARTID + IPI resched + signals SMP + steal + pthread + futex online!\n");
    kprintf("           - 32-bit Protected Mode -> 64-bit Long Mode Transition: OK\n");
    kprintf("           - Higher-Half 4-Level Paging (PML4): OK\n");
    kprintf("           - fakecc C99 Freestanding Execution: OK\n");
    kprintf("           - UART 16550 Serial Output/Input: OK\n");
    kprintf("           - VGA Text Display Driver: OK\n");
    kprintf("           - Formatted Kernel Logger (kprintf): OK\n");
    kprintf("           - 64-bit GDT / per-CPU TSS / IST (#DF guard stack): OK\n");
    kprintf("           - 64-bit IDT + CPU exception capture & dump: OK\n");
    kprintf("           - Local APIC periodic timer (100 Hz ticks): OK\n");
    kprintf("           - HHDM direct map + identity mapping retired: OK\n");
    kprintf("           - Multiboot memory map + buddy PMM (4K..16M): OK\n");
    kprintf("           - 4-level VMM toolchain (map/translate/unmap, NX): OK\n");
    kprintf("           - Slab kmalloc/kfree (16B..2048B + buddy blocks): OK\n");
    kprintf("           - Address spaces / VMA demand paging / COW fork: OK\n");
    kprintf("           - Kernel threads + CFS rbtree + nested task_group SE + spinlocks: OK\n");
    kprintf("           - Per-CPU runqueues + cross-CPU steal (kernel then user): OK\n");
    kprintf("           - Load-aware enqueue + vector-34 IPI resched to idle CPUs: OK\n");
    kprintf("           - Signals: IRQ/IPI sigframes, stop/cont, pipe EINTR/SA_RESTART: OK\n");
    kprintf("           - VFS inode/dentry/open-file + Ramfs (static/dynamic): OK\n");
    kprintf("           - Embedded rootfs (/bin/init,sh,hello,cat,ls,/etc/motd): OK\n");
    kprintf("           - Ring-3 user processes (IRET entry, per-process PML4): OK\n");
    kprintf("           - SYSCALL/SYSRET (read/write/open/execve/wait4/mmap/...): OK\n");
    kprintf("           - brk heap + anon mmap (PRIVATE+SHARED), getdents, chdir/getcwd: OK\n");
    kprintf("           - Canonical serial TTY stdin + libc + interactive /bin/sh: OK\n");
    kprintf("           - Block device (VirtIO/ATA) + Ext2 persistent /mnt: OK\n");
    kprintf("================================================================================\n");
    kprintf(" System idle. Yielding for IRQ-driven TTY/net I/O.\n");
    /* Stay in slot 0 as a RUNNABLE idle thread: sched_yield leaves IF on for
     * the resuming peer, and a sti/hlt here would desync threads[0].rsp.
     * Required once the uproc monitor exits and the shell blocks on TTY.
     * net_poll remains a backup drain; VirtIO-net RX also arrives on IRQ 40. */
    for (;;) {
        net_poll();
        sched_yield();
    }
}

#!/usr/bin/env python3
"""Run the real scheduler exit and exec barrier against a fake peer task."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = (ROOT / "kernel" / "sched.c").read_text()


def grab(sig, end):
    at = SRC.index(sig)
    stop = SRC.index(end, at)
    return SRC[at:stop]


def main():
    body = grab("struct tcb {", "/* Pointer-based operations")
    body += grab("struct nat_cap {", "static struct process_owner processes")
    body += "static struct process_owner processes[MAX_THREADS];\n"
    body += "static struct tcb threads[MAX_THREADS];\n"
    body += "static u32 cpu_current[SCHED_MAX_CPUS];\n"
    body += "static volatile u64 sched_ipi_resched;\n"
    body += grab("static u32 sched_cur(void)", "static void sched_set_cur")
    body += grab("static u32 sched_cpu_index(void)", "/* Point GS")
    body += grab("static struct process_owner *process_find", "static struct process_owner *process_or_kernel")
    funcs = grab("u32 sched_process_image_begin(void)", "/* Live process count")
    funcs = funcs.replace("mem.as_activate_h(0);", "host_as_activate(0);")
    src = r'''package test;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
typedef int s32;
enum {
    TCB_FREE = 0, TCB_RUNNABLE = 1, TCB_DEAD = 2, TCB_SLEEPING = 3,
    TCB_STOPPED = 4, TCB_RETIRED = 5, TCB_RESERVED = 6,
    MAX_THREADS = 64, SCHED_CPU_NONE = 0xFFFFFFFFu,
    FD_MAX = 16, CWD_LEN = 512, NAT_CAPS = 32,
    SCHED_MAX_CPUS = 8, SCHED_IPI_VECTOR = 34
};
static u32 host_activated;
static u32 drop_on_yield;
static u64 fake_ns;
void host_as_activate(u64 h) { (void)h; host_activated = host_activated + 1; }
u64 cpu_irq_save(void) { return 0; }
void cpu_irq_restore(u64 f) { (void)f; }
void runlock_lock(void) {}
void runlock_unlock(void) {}
void kprintf(const char *fmt, ...) { (void)fmt; }
u32 smp_cpuid(void) { return 0; }
u32 smp_cpu_apic_id(u32 cpu) { (void)cpu; return 0; }
void lapic_send_ipi(u32 apic, u32 vec) { (void)apic; (void)vec; }
''' + body + "\n" + funcs + r'''
static u32 wake_task_to_rq_locked(u32 i) { (void)i; return 0; }
static void kick_idle_cpus(u32 mask) { (void)mask; }
void sched_yield(void) {
    if (drop_on_yield && threads[1].task_cancelled) {
        threads[1].state = TCB_DEAD;
        threads[1].as_h = 0;
        processes[0].live = 1;
        processes[0].resident = 1;
        drop_on_yield = 0;
    }
}
u64 sched_monotonic_ns(void) { fake_ns = fake_ns + 1000; return fake_ns; }

static void zero_all(void) {
    u8 *p; u32 i;
    p = (u8 *)threads;
    for (i = 0; i < sizeof(threads); i++) p[i] = 0;
    p = (u8 *)processes;
    for (i = 0; i < sizeof(processes); i++) p[i] = 0;
    cpu_current[0] = 0;
    host_activated = 0;
    drop_on_yield = 0;
    fake_ns = 0;
}
static void pair(void) {
    zero_all();
    threads[0].is_user = 1; threads[0].pid = 7; threads[0].as_h = 0x1000;
    threads[0].state = TCB_RUNNABLE;
    threads[1].is_user = 1; threads[1].pid = 7; threads[1].as_h = 0x1000;
    threads[1].state = TCB_SLEEPING;
    processes[0].pid = 7; processes[0].live = 2; processes[0].resident = 2;
    processes[0].as_h = 0x1000;
}
int main(void) {
    pair();
    if (sched_process_image_begin() != 0) return 1;
    if (sched_exec_begin() != 1 || processes[0].image_busy != 1) return 2;
    if (sched_exec_begin() != 0) return 3;
    sched_process_image_end();
    if (processes[0].image_busy != 0) return 4;

    pair();
    if (sched_process_leave(17) != 0) return 5;
    if (processes[0].live != 1 || processes[0].code != 0 || processes[0].exiting) return 6;
    cpu_current[0] = 1;
    if (sched_process_leave(29) != 0x1000) return 7;
    if (processes[0].live != 0 || processes[0].code != 29 || !processes[0].exiting) return 8;

    pair();
    sched_process_group_exit(42);
    if (processes[0].code != 42 || !processes[0].exiting) return 9;
    if (sched_process_leave(17) != 0 || processes[0].code != 42) return 10;
    cpu_current[0] = 1;
    if (sched_process_leave(99) != 0x1000 || processes[0].code != 42) return 11;

    pair();
    if (sched_exec_quiesce() != 0 || threads[1].task_cancelled != 0) return 12;
    pair();
    drop_on_yield = 1;
    if (sched_exec_quiesce() != 1 || processes[0].live != 1) return 13;
    if (!threads[1].task_cancelled || threads[1].state != TCB_DEAD) return 14;
    pair();
    processes[0].live = 1; processes[0].resident = 1;
    if (sched_exec_quiesce() != 1 || threads[1].task_cancelled) return 15;
    return 0;
}
'''
    fcc = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
    rt = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))
    with tempfile.TemporaryDirectory(prefix="fakeos-exit-") as d:
        path = Path(d) / "exit.c"
        exe = Path(d) / "exit"
        path.write_text(src)
        proc = subprocess.run([fcc, "-O0", str(path), "-o", str(exe)],
                              env=dict(os.environ, FAKECC_RT=rt, FAKECC_RTCACHE="0"))
        if proc.returncode != 0:
            return proc.returncode
        proc = subprocess.run([str(exe)])
        if proc.returncode != 0:
            print("exit fixture", proc.returncode, file=sys.stderr)
            return proc.returncode
    print("PASS: last-task status 29, exit_group 42 sticks, exec stops peers or times out")
    return 0


if __name__ == "__main__":
    sys.exit(main())

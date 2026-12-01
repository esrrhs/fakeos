#!/usr/bin/env python3
"""Run the real ITIMER_REAL arm, fire, rearm, and disarm paths."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = (ROOT / "kernel" / "sched.c").read_text()


def extract(sig):
    start = 0
    while True:
        at = SRC.find(sig, start)
        if at < 0:
            raise SystemExit("missing " + sig)
        brace = SRC.find("{", at)
        semi = SRC.find(";", at)
        if semi != -1 and semi < brace:
            start = semi + 1
            continue
        depth = 0
        i = brace
        while i < len(SRC):
            depth += (SRC[i] == "{") - (SRC[i] == "}")
            i += 1
            if depth == 0:
                return SRC[at:i]
        raise SystemExit("unclosed " + sig)


def main():
    body = extract("struct tcb {") + ";\n"
    body += "\nstatic struct tcb threads[MAX_THREADS];\n"
    body += "static u32 cpu_current[SCHED_MAX_CPUS];\n"
    body += extract("static u32 sched_cur(void)")
    body += "\n" + extract("static u32 sched_cpu_index(void)")
    body += "\n" + extract("u32 sched_itimer_set(")
    body += "\n" + extract("void sched_itimer_get(")
    body += "\n" + extract("void sched_itimer_disarm(void)")
    body += "\n" + extract("static void sched_fire_itimers(void)")
    src = r'''package test;
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;
typedef int s32;
enum {
    TCB_FREE=0, TCB_RUNNABLE=1, TCB_DEAD=2, TCB_SLEEPING=3, TCB_STOPPED=4,
    TCB_RETIRED=5, MAX_THREADS=64, SCHED_CPU_NONE=0xFFFFFFFFu,
    FD_MAX=16, SCHED_MAX_CPUS=8, SCHED_IPI_VECTOR=34, SIGALRM_N=14
};
static u64 fake_ns;
static u32 kicks;
static u32 wakes;
static volatile u32 sched_itimer_armed;
static volatile u64 sched_ipi_resched;
u64 cpu_irq_save(void) { return 0; }
void cpu_irq_restore(u64 f) { (void)f; }
void runlock_lock(void) {}
void runlock_unlock(void) {}
u32 smp_cpuid(void) { return 0; }
u64 sched_monotonic_ns(void) { return fake_ns; }
u32 smp_cpu_apic_id(u32 cpu) { (void)cpu; return 1; }
void lapic_send_ipi(u32 apic, u32 vec) { (void)apic; (void)vec; }
static u32 wake_task_to_rq_locked(u32 i) {
    wakes = wakes + 1;
    threads[i].state = TCB_RUNNABLE;
    return 1u << 0;
}
static void kick_idle_cpus(u32 mask) { (void)mask; kicks = kicks + 1; }
''' + body + r'''
int main(void) {
    u64 prev = 1;
    u64 interval = 0;
    u64 remaining = 0;
    u8 *p = (u8 *)threads;
    u32 i;
    for (i = 0; i < sizeof(threads); i++) p[i] = 0;
    cpu_current[0] = 0;
    threads[0].state = TCB_RUNNABLE;
    sched_itimer_armed = 0;
    fake_ns = 1000;
    if (!sched_itimer_set(2000000000ULL, 5000000000ULL, &prev) || prev != 0) return 1;
    if (sched_itimer_armed != 1) return 13;
    sched_itimer_get(&interval, &remaining);
    if (interval != 2000000000ULL || remaining != 5000000000ULL) return 2;
    fake_ns = 1000 + 5000000000ULL;
    sched_fire_itimers();
    if ((threads[0].pending_sigs & (1u << SIGALRM_N)) == 0) return 3;
    if (threads[0].itimer_deadline_ns != fake_ns + 2000000000ULL) return 4;
    if (sched_itimer_armed != 1) return 14;
    threads[0].pending_sigs = 0;
    sched_fire_itimers();
    if (threads[0].pending_sigs != 0) return 5;
    threads[0].itimer_interval_ns = 0;
    threads[0].itimer_deadline_ns = fake_ns;
    sched_fire_itimers();
    if (threads[0].itimer_deadline_ns != 0) return 6;
    if ((threads[0].pending_sigs & (1u << SIGALRM_N)) == 0) return 7;
    if (sched_itimer_armed != 0) return 15;
    threads[1].state = TCB_SLEEPING;
    threads[1].itimer_deadline_ns = fake_ns;
    threads[1].itimer_interval_ns = 0;
    threads[1].deadline_ns = 99;
    sched_itimer_armed = 1;
    wakes = 0; kicks = 0;
    sched_fire_itimers();
    if (threads[1].state != TCB_RUNNABLE || threads[1].deadline_ns != 0) return 8;
    if (wakes != 1 || kicks != 1) return 9;
    if (sched_itimer_armed != 0) return 16;
    fake_ns = ~0ULL - 10ULL;
    threads[0].itimer_deadline_ns = 50;
    sched_itimer_armed = 1;
    if (sched_itimer_set(0, 100, &prev)) return 10;
    if (threads[0].itimer_deadline_ns != 50) return 11;
    sched_itimer_disarm();
    if (threads[0].itimer_deadline_ns != 0 || threads[0].itimer_interval_ns != 0) return 12;
    if (sched_itimer_armed != 0) return 17;
    return 0;
}
'''
    fcc = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
    rt = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))
    with tempfile.TemporaryDirectory(prefix="fakeos-itimer-") as d:
        path = Path(d) / "itimer.c"
        exe = Path(d) / "itimer"
        path.write_text(src)
        proc = subprocess.run([fcc, "-O0", str(path), "-o", str(exe)],
                              env=dict(os.environ, FAKECC_RT=rt, FAKECC_RTCACHE="0"))
        if proc.returncode != 0:
            return proc.returncode
        proc = subprocess.run([str(exe)])
        if proc.returncode != 0:
            print("itimer fixture", proc.returncode, file=sys.stderr)
            return proc.returncode
    print("PASS: ITIMER_REAL arms, fires SIGALRM, rearms, wakes, and rejects overflow")
    return 0


if __name__ == "__main__":
    sys.exit(main())

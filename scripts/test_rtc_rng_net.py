#!/usr/bin/env python3
"""Block 2 foundation E2E test:
1. CMOS RTC real UTC wall clock (CLOCK_REALTIME + gettimeofday + monotonic advance)
2. Kernel ChaCha20 CSPRNG (VirtIO-RNG + RDRAND + RTC/TSC fallback; getrandom + /dev/urandom)
3. TCP multi-connection (8 concurrent) + 144 KiB large-stream + non-blocking epoll + reclaim
"""
import argparse, json, re, tempfile

import sys


def dump_serial_tail(out, label):
    """Print the last 80 serial lines to stderr after an assertion failure."""
    text = out or ""
    lines = text.replace("\r\n", "\n").replace("\r", "\n").splitlines()
    tail = lines[-80:]
    print(f"----- {label}: serial tail ({len(tail)} of {len(lines)} lines) -----", file=sys.stderr, flush=True)
    for line in tail:
        print(line, file=sys.stderr, flush=True)
    print(f"----- end {label} serial tail -----", file=sys.stderr, flush=True)

from pathlib import Path
from test_qemu import VM


def run_cpu(cpus, evidence_dir):
    captured = {"out": ""}
    try:
        return _run_cpu(cpus, evidence_dir, captured)
    except AssertionError:
        dump_serial_tail(captured["out"], f"SMP{cpus} test_rtc_rng_net.py")
        raise


def _run_cpu(cpus, evidence_dir, captured):
    with tempfile.TemporaryDirectory(prefix='rrn-', dir='build') as d:
        # Attach VirtIO-RNG PCI device + VirtIO-net user-net so both RNG hardware
        # path and full TCP/epoll stack are exercised under SMP.
        vm = VM('build/fakeos.elf', mem='256M',
                extra_args=[
                    '-smp', str(cpus),
                    '-device', 'virtio-rng-pci,disable-modern=on',
                    '-netdev', 'user,id=n0',
                    '-device', 'virtio-net-pci,netdev=n0,disable-modern=on',
                ])
        out = ''
        try:
            out += vm.wait_for('System idle. Yielding', 300,
                               failure_markers=('[PANIC]', '[EXCEPTION]'))
            assert re.search(r'\[RTC\] CMOS UTC 20\d\d-\d\d-\d\d \d\d:\d\d:\d\d \(epoch=\d+\)', out), (
                'CMOS RTC boot log missing')
            assert '[RNG] VirtIO-RNG PCI' in out, 'VirtIO-RNG PCI probe missing'
            assert '[RNG] ChaCha20 pool ready (virtio_rng=yes' in out, 'ChaCha20 pool init missing'
            got_login = False
            for _ in range(4):
                vm.send('root')
                out += vm.wait_for('Password:', 30, failure_markers=('[PANIC]',))
                if 'Password:' in out:
                    got_login = True
                    break
            assert got_login, 'login prompt never appeared'
            vm.send('root')
            out += vm.wait_for('Welcome root', 60)
            vm.send('/bin/init --rtc-rng-net; echo __RRN_RC=$?; echo __RRN_DONE__')
            out += vm.wait_for('__RRN_DONE__', 180, failure_markers=('[PANIC]', '[EXCEPTION]'))
        finally:
            out += vm.read_available(2.0)
            vm.close()
            (evidence_dir / f'smp{cpus}.serial.log').write_text(out)
        captured["out"] = out
        assert '__RRN_RC=0' in out, f'rtc-rng-net probe failed on SMP{cpus}'
        assert '[RTC] PASS CLOCK_REALTIME + gettimeofday monotonic UTC wall clock' in out
        assert '[RNG] PASS getrandom + /dev/urandom entropy + epoll + fork + fault checks' in out
        assert '[NET] PASS 8-conn concurrent + 144KiB large-stream + nonblock epoll EPOLLIN/OUT/RDHUP + 20-cycle reclaim' in out
        assert '[RTC-RNG-NET] PASS all Block 2 foundation checks' in out
        assert '[FAIL]' not in out, f'unexpected [FAIL] in SMP{cpus} boot/probe log'
        return {'cpus': cpus, 'pass': True}


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--evidence', default='build/rtc-rng-net')
    a = p.parse_args()
    e = Path(a.evidence)
    e.mkdir(parents=True, exist_ok=True)
    rows = []
    for cpus in (2, 1):
        rows.append(run_cpu(cpus, e))
        print(f'SMP{cpus} PASS: CMOS RTC + ChaCha20 RNG (VirtIO-RNG/getrandom/urandom) + TCP 8-conn/144KiB/epoll',
              flush=True)
    (e / 'results.json').write_text(json.dumps(rows, indent=2) + '\n')


if __name__ == '__main__':
    main()

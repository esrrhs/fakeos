#!/usr/bin/env python3
"""Block 1 foundation E2E test:
1. Bochs/QEMU BGA PCI 1234:1111 linear framebuffer (/dev/fb0 ioctl + mmap + teardown)
2. PS/2 mouse (IRQ12) + unified /dev/input event stream (O_NONBLOCK + epoll wakeup)
3. Inter-process shared memory (/dev/shm/<name> MAP_SHARED independent zero-copy + SIGKILL + reclaim)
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
        dump_serial_tail(captured["out"], f"SMP{cpus} test_gfx_input_shm.py")
        raise


def _run_cpu(cpus, evidence_dir, captured):
    with tempfile.TemporaryDirectory(prefix='gfx-', dir='build') as d:
        # -vga std exposes QEMU Bochs BGA PCI 1234:1111 while staying headless (-display none).
        vm = VM('build/fakeos.elf', mem='256M',
                extra_args=['-smp', str(cpus), '-nic', 'none', '-vga', 'std'])
        out = ''
        try:
            out += vm.wait_for('System idle. Yielding', 300,
                               failure_markers=('[PANIC]', '[EXCEPTION]'))
            assert '[KBD] PS/2 keyboard (IRQ1) + mouse (IRQ12) armed' in out, (
                'PS/2 mouse IRQ12 init missing')
            assert re.search(r'\[FB\] Bochs BGA \d+:\d+\.\d+ id=0xb0c[0-5] LFB phys=0x[0-9a-fA-F]+', out), (
                'Bochs BGA PCI 1234:1111 probe missing')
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
            vm.send('/bin/init --gfx-input-shm; echo __GFX_RC=$?; echo __GFX_DONE__')
            out += vm.wait_for('__GFX_DONE__', 180, failure_markers=('[PANIC]', '[EXCEPTION]'))
        finally:
            out += vm.read_available(2.0)
            vm.close()
            (evidence_dir / f'smp{cpus}.serial.log').write_text(out)
        captured["out"] = out
        assert '__GFX_RC=0' in out, f'gfx-input-shm probe failed on SMP{cpus}'
        assert '[GFX] PASS /dev/fb0 Bochs BGA ioctl + mmap pixel readback + teardown' in out
        assert '[INPUT] PASS /dev/input O_NONBLOCK + epoll wakeup + 16B event stream' in out
        assert '[SHM] PASS /dev/shm MAP_SHARED independent zero-copy + SIGKILL + 20-cycle reclaim' in out
        assert '[GFX-INPUT-SHM] PASS all Block 1 foundation checks' in out
        assert '[FAIL]' not in out, f'unexpected [FAIL] in SMP{cpus} boot/probe log'
        return {'cpus': cpus, 'pass': True}


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--evidence', default='build/gfx-input-shm')
    a = p.parse_args()
    e = Path(a.evidence)
    e.mkdir(parents=True, exist_ok=True)
    rows = []
    for cpus in (2, 1):
        rows.append(run_cpu(cpus, e))
        print(f'SMP{cpus} PASS: /dev/fb0 BGA + PS/2 mouse IRQ12 /dev/input epoll + /dev/shm MAP_SHARED',
              flush=True)
    (e / 'results.json').write_text(json.dumps(rows, indent=2) + '\n')


if __name__ == '__main__':
    main()

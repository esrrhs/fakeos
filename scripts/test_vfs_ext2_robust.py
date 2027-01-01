#!/usr/bin/env python3
"""Block 3 foundation E2E test:
1. open-after-unlink (ramfs + Ext2): dup/multi-fd/write-grow/fork + deferred reclaim
2. Atomic rename (ramfs + Ext2): overwrite open target, cross-dir move + '..', error codes
3. *at dirfd syscall family: openat, mkdirat, unlinkat (AT_REMOVEDIR), renameat, fstatat (AT_SYMLINK_NOFOLLOW)
4. Ext2 cold-reboot persistence + on-disk superblock/BGDT/bitmap/orphan consistency check
"""
import argparse, json, struct, subprocess, tempfile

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


def verify_ext2_image(disk_path):
    """Parse Ext2 superblock, BGDT, block/inode bitmaps, and inode table to
    verify strict metadata consistency with zero leaked blocks or orphan inodes."""
    data = Path(disk_path).read_bytes()
    sb = data[1024:2048]
    (inodes_count, blocks_count, _r_blocks, free_blocks_count, free_inodes_count,
     first_data_block, log_block_size, _log_frag, blocks_per_group, _frags_per_group,
     inodes_per_group) = struct.unpack_from('<11I', sb, 0)
    magic, state = struct.unpack_from('<HH', sb, 56)
    inode_size = struct.unpack_from('<H', sb, 88)[0] or 128
    assert magic == 0xEF53, f'bad ext2 magic: {magic:#x}'
    assert state == 1, f'ext2 s_state not clean (EXT2_VALID_FS=1): got {state}'

    block_size = 1024 << log_block_size
    groups_count = (blocks_count - first_data_block + blocks_per_group - 1) // blocks_per_group
    bg_block = 2 if block_size == 1024 else 1

    def read_blk(b):
        return data[b * block_size:(b + 1) * block_size]

    def bit_set(bm, idx):
        return (bm[idx >> 3] >> (idx & 7)) & 1

    total_fb = 0
    total_fi = 0
    orphan_inodes = []
    descs_per = block_size // 32

    for g in range(groups_count):
        bg_blk = read_blk(bg_block + g // descs_per)
        off = (g % descs_per) * 32
        b_bm_blk, i_bm_blk, i_tbl_blk, bg_fb, bg_fi = struct.unpack_from('<IIIHH', bg_blk, off)

        # Verify block bitmap free count
        bbm = read_blk(b_bm_blk)
        base = first_data_block + g * blocks_per_group
        lim = min(base + blocks_per_group, blocks_count)
        actual_fb = 0
        for blk in range(base, lim):
            local = blk if groups_count == 1 else (blk - base)
            if not bit_set(bbm, local):
                actual_fb += 1
        assert actual_fb == bg_fb, f'group {g}: block bitmap free={actual_fb} != bg.free_blocks={bg_fb}'
        total_fb += actual_fb

        # Verify inode bitmap free count and check no allocated inode has i_links==0
        ibm = read_blk(i_bm_blk)
        start_ino = g * inodes_per_group + 1
        end_ino = min(start_ino + inodes_per_group - 1, inodes_count)
        actual_fi = 0
        ipb = block_size // inode_size
        for ino in range(start_ino, end_ino + 1):
            bit = (ino - 1) % inodes_per_group
            if not bit_set(ibm, bit):
                actual_fi += 1
            elif ino >= 11:
                iblk = read_blk(i_tbl_blk + bit // ipb)
                ioff = (bit % ipb) * inode_size
                imode = struct.unpack_from('<H', iblk, ioff + 0)[0]
                ilinks = struct.unpack_from('<H', iblk, ioff + 26)[0]
                if imode != 0 and ilinks == 0:
                    orphan_inodes.append(ino)
        assert actual_fi == bg_fi, f'group {g}: inode bitmap free={actual_fi} != bg.free_inodes={bg_fi}'
        total_fi += actual_fi

    assert total_fb == free_blocks_count, f'sb.free_blocks={free_blocks_count} != sum(bg)={total_fb}'
    assert total_fi == free_inodes_count, f'sb.free_inodes={free_inodes_count} != sum(bg)={total_fi}'
    assert not orphan_inodes, f'leaked orphan inodes (i_links==0): {orphan_inodes}'
    return {
        'groups': groups_count,
        'free_blocks': total_fb,
        'free_inodes': total_fi,
        's_state': state,
    }


def run_boot(cpus, disk, cmd, marker, log_path):
    captured = {"out": ""}
    try:
        return _run_boot(cpus, disk, cmd, marker, log_path, captured)
    except AssertionError:
        dump_serial_tail(captured["out"], f"SMP{cpus} {cmd}")
        raise


def _run_boot(cpus, disk, cmd, marker, log_path, captured):
    vm = VM('build/fakeos.elf', mem='256M',
            extra_args=[
                '-smp', str(cpus),
                '-drive', f'id=disk0,file={disk},format=raw,if=none',
                '-device', 'virtio-blk-pci,disable-modern=on,drive=disk0',
            ])
    out = ''
    try:
        out += vm.wait_for('System idle. Yielding', 300,
                           failure_markers=('[PANIC]', '[EXCEPTION]'))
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
        vm.send(f"{cmd}; echo __VFS_RC=$?; sync; printf '\\n__VFS_%s__\\n' DONE")
        out += vm.wait_for('\n__VFS_DONE__', 180, failure_markers=('[PANIC]', '[EXCEPTION]'))
    finally:
        out += vm.read_available(2.0)
        vm.close()
        log_path.write_text(out)
        captured["out"] = out
    assert '__VFS_RC=0' in out, f'{cmd} failed on SMP{cpus}'
    assert marker in out, f'missing marker {marker!r} on SMP{cpus}'
    assert '[VFS-EXT2][FAIL]' not in out, f'unexpected [VFS-EXT2][FAIL] on SMP{cpus}'


def run_cpu(cpus, evidence_dir):
    with tempfile.TemporaryDirectory(prefix=f'vfs-ext2-smp{cpus}-', dir='build') as d:
        disk = str(Path(d) / 'disk.img')
        subprocess.check_call(['python3', 'tools/mkext2.py', disk, '16'])
        run_boot(cpus, disk, '/bin/init --vfs-ext2-robust',
                 '[VFS-EXT2] PASS all Block 3 boot1 checks',
                 evidence_dir / f'smp{cpus}.boot1.serial.log')
        fsck1 = verify_ext2_image(disk)
        run_boot(cpus, disk, '/bin/init --vfs-ext2-verify',
                 '[VFS-EXT2] PASS all Block 3 reboot persistence checks',
                 evidence_dir / f'smp{cpus}.boot2.serial.log')
        fsck2 = verify_ext2_image(disk)
        return {'cpus': cpus, 'boot1_fsck': fsck1, 'boot2_fsck': fsck2, 'pass': True}


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--evidence', default='build/vfs-ext2-robust')
    a = p.parse_args()
    e = Path(a.evidence)
    e.mkdir(parents=True, exist_ok=True)
    rows = []
    for cpus in (2, 1):
        row = run_cpu(cpus, e)
        rows.append(row)
        print(f"SMP{cpus} PASS: open-after-unlink + atomic rename + *at dirfd + Ext2 reboot persistence & fsck {row['boot2_fsck']}",
              flush=True)
    (e / 'results.json').write_text(json.dumps(rows, indent=2) + '\n')


if __name__ == '__main__':
    main()

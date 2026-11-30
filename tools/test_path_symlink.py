#!/usr/bin/env python3
"""Run the real path walker: cross-mount links follow, nofollow/create do not."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEXT = (ROOT / "kernel" / "sysfile.c").read_text()


def grab(sig, end):
    at = TEXT.index(sig)
    return TEXT[at:TEXT.index(end, at)]


def main():
    body = grab("static u32 kstr_len(", "/* Copy a NUL-terminated")
    body += grab("static u32 path_join_raw(", "/* 0 missing")
    body += grab("static u32 path_physical(", "u32 copy_user_path_follow")
    src = r'''package test;
typedef unsigned int u32;
typedef unsigned long u64;
enum { PATH_KMAX = 512, SYMLOOP_MAX_CWD = 8 };
static int eq(const char *a, const char *b){while(*a && *a==*b){a++;b++;}return *a==*b;}
static void copy(char *d, const char *s){while((*d++=*s++));}
static u64 k_readlink(const char *path, char *kbuf, u64 bufsiz) {
    const char *t = 0;
    u32 i;
    (void)bufsiz;
    if(eq(path,"/tmp/link")) t="/mnt/dir";
    else if(eq(path,"/tmp/to-ram")) t="/etc/motd";
    else if(eq(path,"/tmp/loop")) t="/tmp/loop";
    else if(eq(path,"/mnt/back")) t="/tmp/ram-file";
    if(!t) return (u64)-1;
    for(i=0;t[i];i++) kbuf[i]=t[i];
    return i;
}
static u32 path_dir_state(const char *path) {
    if(eq(path,"/tmp")||eq(path,"/mnt")||eq(path,"/mnt/dir")||eq(path,"/etc")) return 1;
    if(eq(path,"/etc/motd")||eq(path,"/mnt/dir/file")||eq(path,"/tmp/ram-file")) return 2;
    return 0;
}
''' + body + r'''
static int check(const char *in, u32 follow, const char *want) {
    char out[512];
    u32 i;
    for(i=0;i<512;i++) out[i]=1;
    if(!path_physical(in, out, 512, follow)) return 0;
    return eq(out, want);
}
int main(void) {
    if(!check("/tmp/link", 1, "/mnt/dir")) return 1;
    if(!check("/tmp/link", 0, "/tmp/link")) return 2;
    if(!check("/tmp/link", 2, "/tmp/link")) return 3;
    if(!check("/tmp/link/new", 0, "/mnt/dir/new")) return 4;
    if(!check("/tmp/to-ram", 1, "/etc/motd")) return 5;
    if(!check("/mnt/back", 1, "/tmp/ram-file")) return 6;
    if(!check("/tmp/link/", 2, "/mnt/dir")) return 7;
    if(!check("/tmp/brand-new", 0, "/tmp/brand-new")) return 8;
    if(path_physical("/tmp/loop", (char[512]){0}, 512, 1)) return 9;
    if(!check("/tmp/link/../kept", 1, "/mnt/kept")) return 10;
    return 0;
}
'''
    # fakecc may not accept a compound literal. Use a buffer.
    src = src.replace(
        'if(path_physical("/tmp/loop", (char[512]){0}, 512, 1)) return 9;',
        'char loopb[512]; if(path_physical("/tmp/loop", loopb, 512, 1)) return 9;')
    fcc = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
    rt = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))
    with tempfile.TemporaryDirectory(prefix="fakeos-path-") as d:
        path = Path(d) / "path.c"
        exe = Path(d) / "path"
        path.write_text(src)
        proc = subprocess.run([fcc, "-O0", str(path), "-o", str(exe)],
                              env=dict(os.environ, FAKECC_RT=rt, FAKECC_RTCACHE="0"))
        if proc.returncode != 0:
            return proc.returncode
        proc = subprocess.run([str(exe)])
        if proc.returncode != 0:
            print("path fixture", proc.returncode, file=sys.stderr)
            return proc.returncode
    print("PASS: cross-mount links follow; nofollow and create leave the final name")
    return 0


if __name__ == "__main__":
    sys.exit(main())
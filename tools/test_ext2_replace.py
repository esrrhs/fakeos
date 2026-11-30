#!/usr/bin/env python3
"""Run real Ext2 retarget/remove and symlink create rollback."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEXT = (ROOT / "fs" / "ext2.c").read_text()


def grab(sig, end):
    at = TEXT.index(sig)
    return TEXT[at:TEXT.index(end, at)]


def main():
    dirs = grab("static u32 name_eq(", "/* File-data")
    dirs += grab("static u32 dir_add(", "static const char *persist_rel")
    link = grab("u32 ext2_symlink(", "/* link(2)")
    src = r'''package test;
typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32; typedef unsigned long u64;
enum {
    NAME_MAX=255, EXT2_ROOT_INO=2, EXT2_S_IFMT=0xF000, EXT2_S_IFDIR=0x4000, EXT2_S_IFREG=0x8000,
    EXT2_S_IFLNK=0xA000, EXT2_FT_REG=1, EXT2_FT_DIR=2, EXT2_FT_SYMLINK=7,
    SYMLINK_FAST_MAX=60, I_MODE=0, I_SIZE_LO=4, I_LINKS=26, I_BLOCKS=28, I_BLOCK=40
};
struct super { u32 mounted; u32 block_size; };
static struct super sb;
static u8 ino_raw[128], inode[128], blk_buf[1024], disk[4][1024];
static int bwrite_fail, inode_write_fail, dir_add_fail, alloc_block_fail;
static int freed_ino, freed_blk, dir_adds;
static u16 rd16(const u8 *p){return (u16)(p[0]|((u16)p[1]<<8));}
static u32 rd32(const u8 *p){return p[0]|((u32)p[1]<<8)|((u32)p[2]<<16)|((u32)p[3]<<24);}
static void wr16(u8 *p,u16 n){p[0]=(u8)n;p[1]=(u8)(n>>8);}
static void wr32(u8 *p,u32 n){wr16(p,(u16)n);wr16(p+2,(u16)(n>>16));}
static int inode_read(u32 n,u8 *p){(void)n;u32 i;for(i=0;i<128;i++)p[i]=inode[i];return 1;}
static int inode_write(u32 n,u8 *p){(void)n;u32 i;if(inode_write_fail)return 0;for(i=0;i<128;i++)inode[i]=p[i];return 1;}
static u32 inode_map(u8 *p,u32 f,int create){(void)p;(void)create;if(f>=4)return 0;return f+1;}
static u32 inode_get_block(u8 *p,u32 f){(void)p;if(f>=4)return 0;return f+1;}
static int bread(u32 n,u8 *p){u32 i;for(i=0;i<1024;i++)p[i]=disk[n-1][i];return 1;}
static int bwrite(u32 n,u8 *p){u32 i;if(bwrite_fail)return 0;for(i=0;i<1024;i++)disk[n-1][i]=p[i];return 1;}
''' + dirs + r'''
static int same_disk(u8 a[1024], u8 b[1024]) { u32 i; for(i=0;i<1024;i++) if(a[i]!=b[i]) return 0; return 1; }
static void seed(void) {
    u32 i;
    for(i=0;i<1024;i++) disk[0][i]=0;
    wr16(inode, EXT2_S_IFDIR|0755); wr32(inode+I_SIZE_LO, 1024);
    sb.block_size=1024; sb.mounted=1;
    wr32(disk[0], 5); wr16(disk[0]+4, 16); disk[0][6]=3; disk[0][7]=1;
    disk[0][8]='s'; disk[0][9]='r'; disk[0][10]='c';
    wr32(disk[0]+16, 9); wr16(disk[0]+20, 1008); disk[0][22]=3; disk[0][23]=1;
    disk[0][24]='d'; disk[0][25]='s'; disk[0][26]='t';
}
int test_replace(void) {
    u8 snap[1024]; u32 i, junk;
    seed();
    if(!dir_retarget(2,"dst",3,5,1)) return 1;
    if(rd32(disk[0]+16)!=5 || disk[0][24]!='d' || rd32(disk[0])!=5) return 2;
    if(!dir_retarget(2,"dst",3,9,1)) return 3;
    for(i=0;i<1024;i++) snap[i]=disk[0][i];
    if(!dir_retarget(2,"dst",3,5,1)) return 4;
    bwrite_fail=1;
    if(dir_remove(2,"src",3,&junk)) return 5;
    bwrite_fail=0;
    if(!dir_retarget(2,"dst",3,9,1)) return 6;
    if(!same_disk(disk[0], snap)) return 7;
    if(!dir_retarget(2,"dst",3,5,1) || !dir_remove(2,"src",3,&junk)) return 8;
    if(rd32(disk[0])!=0 || rd32(disk[0]+16)!=5 || disk[0][24]!='d') return 9;
    return 0;
}
''' + r'''
static const char *persist_rel(const char *p){return p;}
static u32 walk_rel_from_flags(u32 a,const char *b,u32 c,u32 d,u32 e){(void)a;(void)b;(void)c;(void)d;(void)e;return 0;}
static u32 walk_parent(const char *rel,char *last,u32 *n){(void)rel;last[0]='l';last[1]=0;*n=1;return 2;}
static void jl_begin(void){}
static void jl_commit(void){}
static u32 alloc_inode_num(void){return 40;}
static u16 ext2_creat_mode(u32 t,u32 m){return (u16)(t|m);}
static void ext2_stamp_new(u8 *p){(void)p;}
static u32 alloc_block(void){return alloc_block_fail?0:7;}
static void free_inode_bit(u32 n){(void)n;freed_ino++;}
static void free_block_bit(u32 n){(void)n;freed_blk++;}
static u32 real_dir_add(u32 a,const char *b,u32 c,u32 d,u8 e){(void)a;(void)b;(void)c;(void)d;(void)e;dir_adds++;return dir_add_fail?0:1;}
''' 
    # The extracted dir_add is named dir_add. ext2_symlink also calls dir_add.
    # Rename the directory primitive so the symlink stub can fail independently.
    src = src.replace("static u32 dir_add(", "static u32 ext2_dir_add(", 1)
    src = src.replace("u32 ext2_symlink(", "static u32 ext2_dir_add_unused(void);\n" + "u32 ext2_symlink(")
    # symlink must call the stub, not ext2_dir_add. The body says dir_add(.
    src += link.replace("dir_add(", "real_dir_add(")
    src += r'''
int test_symlink(void) {
    char big[80]; u32 i;
    freed_ino=0; freed_blk=0; dir_adds=0; dir_add_fail=0; inode_write_fail=0; alloc_block_fail=0;
    if(!ext2_symlink("target","/mnt/link") || dir_adds!=1 || freed_ino) return 20;
    dir_add_fail=1; freed_ino=0; dir_adds=0;
    if(ext2_symlink("target","/mnt/link") || !freed_ino || dir_adds!=1) return 21;
    dir_add_fail=0; inode_write_fail=1; freed_ino=0; freed_blk=0; dir_adds=0;
    for(i=0;i<70;i++) big[i]='a'; big[70]=0;
    if(ext2_symlink(big,"/mnt/link") || freed_ino!=1 || freed_blk!=1 || dir_adds) return 22;
    inode_write_fail=0; bwrite_fail=1; freed_ino=0; freed_blk=0;
    if(ext2_symlink(big,"/mnt/link") || freed_ino!=1 || freed_blk!=1) return 23;
    bwrite_fail=0; alloc_block_fail=1; freed_ino=0; freed_blk=0;
    if(ext2_symlink(big,"/mnt/link") || freed_ino!=1 || freed_blk) return 24;
    return 0;
}
int main(void) {
    int rc = test_replace();
    if(rc) return rc;
    return test_symlink();
}
'''
    fcc = os.environ.get("FCC", "/tmp/fakecc-p1-build/fakecc")
    rt = os.environ.get("FAKECC_RT", str(ROOT.parent / "fakecc" / "runtime"))
    with tempfile.TemporaryDirectory(prefix="fakeos-ext2-") as d:
        path = Path(d) / "rep.c"
        exe = Path(d) / "rep"
        path.write_text(src)
        proc = subprocess.run([fcc, "-O0", str(path), "-o", str(exe)],
                              env=dict(os.environ, FAKECC_RT=rt, FAKECC_RTCACHE="0"))
        if proc.returncode != 0:
            return proc.returncode
        proc = subprocess.run([str(exe)])
        if proc.returncode != 0:
            print("ext2 fixture", proc.returncode, file=sys.stderr)
            return proc.returncode
    print("PASS: Ext2 replace keeps the name, rolls back a failed remove, and frees a failed symlink")
    return 0


if __name__ == "__main__":
    sys.exit(main())

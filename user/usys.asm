; ==============================================================================
; fakeos userland - raw SYSCALL/SYSRET wrappers (SysV AMD64 args, nr in RAX)
; ==============================================================================

[bits 64]
default rel

global u_read
global u_write
global u_open
global u_close
global u_dup2
global u_lseek
global u_mmap
global u_munmap
global u_mprotect
global u_brk
global u_exit
global u_getpid
global u_getppid
global u_uname
global u_nanosleep
global u_clock_gettime
global u_nice
global u_yield
global u_fork
global u_execve
global u_wait4
global u_chdir
global u_mkdir
global u_getcwd
global u_getdents
global u_rename
global u_unlink
global u_link
global u_symlink
global u_readlink
global u_rmdir
global u_pipe
global u_sync
global u_fsync
global u_fdatasync
global u_openat
global u_mkdirat
global u_unlinkat
global u_renameat
global u_ping
global u_socket
global u_bind
global u_connect
global u_sendto
global u_recvfrom
global u_listen
global u_accept
global u_kill
global u_setpgid
global u_getpgid
global u_setsid
global u_getsid
global u_shutdown
global u_getsockname
global u_getpeername
global u_tty_setfg
global u_tcsetpgrp
global u_tcgetpgrp
global u_setsockopt
global u_getsockopt
global u_select
global u_poll
global u_ioctl
global u_rt_sigaction
global u_rt_sigreturn
global u_sig_restorer
global u_ftruncate
global u_stat
global u_fstat
global u_lstat
global u_newfstatat
global u_chmod
global u_umask
global u_chown
global u_getuid
global u_geteuid
global u_getgid
global u_getegid
global u_setuid
global u_setgid
global u_setreuid
global u_setregid
global u_getgroups
global u_setgroups
global u_futex
global u_gettid
global u_clone
global u_arch_prctl
global u_set_tid_address
global u_utimensat
global u_statfs

section .text

; Syscall ABI: number in RAX, args in RDI, RSI, RDX, R10, R8, R9.
; RCX/R11 are destroyed by the CPU (return RIP/RFLAGS); RCX is therefore
; unusable for the 4th argument, which the kernel reads from R10 instead.

%macro USYSC1 2
align 16
%1:
    mov     eax, %2
    syscall
    ret
%endmacro

; long u_read(long fd, void *buf, unsigned long len)
USYSC1 u_read, 0

; long u_write(long fd, const void *buf, unsigned long len)
USYSC1 u_write, 1

; long u_open(const char *path, long flags, long mode)
USYSC1 u_open, 2

; long u_close(long fd)
USYSC1 u_close, 3

; long u_dup2(long oldfd, long newfd)
USYSC1 u_dup2, 33

; long u_lseek(long fd, long off, long whence)
USYSC1 u_lseek, 8

; long u_mmap(addr,len,prot,flags,fd,off) - 4th C arg arrives in RCX, which
; SYSCALL overwrites with the return RIP; move it to R10 (kernel's 4th slot).
align 16
u_mmap:
    mov     r10, rcx
    mov     eax, 9
    syscall
    ret

; long u_mprotect(void *addr, unsigned long len, long prot) -- Linux nr 10
USYSC1 u_mprotect, 10

; long u_munmap(void *addr, unsigned long len) -- Linux nr 11
USYSC1 u_munmap, 11

; unsigned long u_brk(unsigned long addr)
USYSC1 u_brk, 12

; long u_getpid(void)
USYSC1 u_getpid, 39

; long u_getppid(void) -- Linux nr 110
USYSC1 u_getppid, 110

; long u_uname(void *buf) -- Linux nr 63
USYSC1 u_uname, 63

; long u_nanosleep(const void *req, void *rem) -- Linux nr 35
USYSC1 u_nanosleep, 35

; long u_getitimer(long which, void *curr) -- Linux nr 36
global u_getitimer
USYSC1 u_getitimer, 36

; long u_alarm(long seconds) -- Linux nr 37
global u_alarm
USYSC1 u_alarm, 37

; long u_setitimer(long which, const void *newv, void *oldv) -- Linux nr 38
global u_setitimer
USYSC1 u_setitimer, 38

; long u_clock_gettime(long clockid, void *tp) -- Linux nr 228
USYSC1 u_clock_gettime, 228

; long u_nice(long inc) -- fakeos-specific nr 503 (Linux has no nice)
USYSC1 u_nice, 503
USYSC1 u_nat_channel_create, 504
USYSC1 u_nat_send, 505
USYSC1 u_nat_recv, 506
USYSC1 u_nat_dup, 507
USYSC1 u_nat_close, 508
USYSC1 u_raw_create, 509
USYSC1 u_raw_map, 510
USYSC1 u_raw_tx_kick, 511
USYSC1 u_raw_close, 512
USYSC1 u_nat_mutex_create, 513
USYSC1 u_nat_mutex_lock, 514
USYSC1 u_nat_mutex_unlock, 515
USYSC1 u_nat_mutex_consistent, 516
USYSC1 u_nat_mutex_stat, 517
USYSC1 u_nat_send_timed, 518
USYSC1 u_nat_recv_timed, 519
USYSC1 u_nat_mutex_lock_timed, 520
USYSC1 u_nat_chan_send_msg, 521
USYSC1 u_nat_chan_recv_msg, 522
USYSC1 u_nat_wait_any, 523
USYSC1 u_nat_process_spawn, 524
USYSC1 u_nat_task_exit, 526
USYSC1 u_nat_exec_wait, 527
USYSC1 u_nat_exec_cancel, 528

global u_nat_task_spawn
align 16
u_nat_task_spawn:
    mov     r10, rcx
    mov     eax, 525
    syscall
    ret


; long u_yield(void)
USYSC1 u_yield, 24

; long u_fork(void)
USYSC1 u_fork, 57

; long u_execve(const char *path, char **argv, char **envp)
USYSC1 u_execve, 59

; long u_wait4(long pid, long *status, long options, long *rusage)
USYSC1 u_wait4, 61

; long u_chdir(const char *path)
USYSC1 u_chdir, 80

; long u_mkdir(const char *path)
USYSC1 u_mkdir, 83

; long u_getcwd(char *buf, unsigned long len)
USYSC1 u_getcwd, 79

; long u_getdents(long fd, void *buf, unsigned long len)
USYSC1 u_getdents, 217

; long u_rename(const char *oldpath, const char *newpath)
USYSC1 u_rename, 82

; long u_unlink(const char *path)
USYSC1 u_unlink, 87

; long u_link(const char *oldpath, const char *newpath) -- Linux nr 86
USYSC1 u_link, 86

; long u_symlink(const char *target, const char *linkpath) -- Linux nr 88
USYSC1 u_symlink, 88

; long u_readlink(const char *path, char *buf, unsigned long bufsiz) -- Linux nr 89
USYSC1 u_readlink, 89

; long u_rmdir(const char *path)
USYSC1 u_rmdir, 84

; long u_pipe(int *pipefd)
USYSC1 u_pipe, 22

; long u_sync(void)
USYSC1 u_sync, 162

; long u_fsync(long fd)
USYSC1 u_fsync, 74
USYSC1 u_fdatasync, 75
USYSC1 u_mkdirat, 258
USYSC1 u_unlinkat, 263

align 16
u_openat:
    mov     r10, rcx
    mov     eax, 257
    syscall
    ret

align 16
u_renameat:
    mov     r10, rcx
    mov     eax, 264
    syscall
    ret

; long u_ping(unsigned int ip_host_order)
USYSC1 u_ping, 500

; long u_socket(long domain, long type, long protocol)
USYSC1 u_socket, 41

; long u_bind(long fd, const void *addr, unsigned long len)
USYSC1 u_bind, 49

; long u_connect(long fd, const void *addr, unsigned long len)
USYSC1 u_connect, 42

; long u_sendto(fd,buf,len,flags,addr,addrlen) - 4th C arg RCX -> R10
align 16
u_sendto:
    mov     r10, rcx
    mov     eax, 44
    syscall
    ret

; long u_recvfrom(fd,buf,len,flags,addr,addrlen)
align 16
u_recvfrom:
    mov     r10, rcx
    mov     eax, 45
    syscall
    ret

; long u_listen(long fd, long backlog)
USYSC1 u_listen, 50

; long u_accept(long fd, void *addr, unsigned int *alen)
USYSC1 u_accept, 43

; long u_kill(long pid, long sig)
USYSC1 u_kill, 62

; long u_setpgid(long pid, long pgid)
USYSC1 u_setpgid, 109

; long u_getpgid(long pid)
USYSC1 u_getpgid, 121

; long u_setsid(void)
USYSC1 u_setsid, 112

; long u_getsid(long pid)
USYSC1 u_getsid, 124

; long u_shutdown(long fd, long how)
USYSC1 u_shutdown, 48

; long u_getsockname(long fd, void *addr, unsigned int *alen)
USYSC1 u_getsockname, 51

; long u_getpeername(long fd, void *addr, unsigned int *alen)
USYSC1 u_getpeername, 52

; long u_tty_setfg(long pgid) - alias of tcsetpgrp (fg pgid; 0 clears)
USYSC1 u_tty_setfg, 501

; long u_tcsetpgrp(long fd, long pgid) - fd ignored (single console); pgid in RSI
; Linux uses ioctl; we keep custom nr 501 with pgid in RDI for tty_setfg
; and also accept (fd,pgid) via this wrapper that moves RSI->RDI.
align 16
u_tcsetpgrp:
    mov     rdi, rsi
    mov     eax, 501
    syscall
    ret

; long u_tcgetpgrp(long fd) - returns fg pgid (custom nr 502)
USYSC1 u_tcgetpgrp, 502

; long u_setsockopt(fd,level,optname,optval,optlen) - 4th RCX -> R10
align 16
u_setsockopt:
    mov     r10, rcx
    mov     eax, 54
    syscall
    ret

; long u_getsockopt(fd,level,optname,optval,optlen)
align 16
u_getsockopt:
    mov     r10, rcx
    mov     eax, 55
    syscall
    ret

; long u_select(nfds, readfds, writefds, exceptfds, timeout)
align 16
u_select:
    mov     r10, rcx
    mov     eax, 23
    syscall
    ret

; long u_poll(struct pollfd *fds, unsigned long nfds, long timeout_ms)
align 16
u_poll:
    mov     eax, 7
    syscall
    ret

; long u_ioctl(long fd, unsigned long req, unsigned long arg)
align 16
u_ioctl:
    mov     eax, 16
    syscall
    ret

; long u_rt_sigaction(sig, act, old, setsize) -- 4th arg RCX to R10
align 16
u_rt_sigaction:
    mov     r10, rcx
    mov     eax, 13
    syscall
    ret


; Signal trampoline: installed as sa_restorer. After the handler `ret`s here,
; RSP points at sigframe[1]; do rt_sigreturn with no nested call so the kernel
; can find the frame at RSP-8.
align 16
u_sig_restorer:
    mov     eax, 15
    syscall
    ud2

; long u_rt_sigreturn(void) -- Linux nr 15
align 16
u_rt_sigreturn:
    mov     eax, 15
    syscall
    ret

; long u_ftruncate(long fd, unsigned long length)
USYSC1 u_ftruncate, 77

; long u_stat(const char *path, void *statbuf) -- Linux nr 4
USYSC1 u_stat, 4

; long u_fstat(long fd, void *statbuf) -- Linux nr 5
USYSC1 u_fstat, 5

; long u_lstat(const char *path, void *statbuf) -- Linux nr 6 (nofollow)
USYSC1 u_lstat, 6

; long u_chmod(const char *path, long mode) -- Linux nr 90
USYSC1 u_chmod, 90

; long u_umask(long mask) -- Linux nr 95
USYSC1 u_umask, 95

; long u_chown(const char *path, long uid, long gid) -- Linux nr 92
USYSC1 u_chown, 92

; long u_getuid(void) -- Linux nr 102
USYSC1 u_getuid, 102

; long u_geteuid(void) -- Linux nr 107
USYSC1 u_geteuid, 107

; long u_getgid(void) -- Linux nr 104
USYSC1 u_getgid, 104

; long u_getegid(void) -- Linux nr 108
USYSC1 u_getegid, 108

; long u_setuid(long uid) -- Linux nr 105
USYSC1 u_setuid, 105

; long u_setgid(long gid) -- Linux nr 106
USYSC1 u_setgid, 106

; long u_setreuid(long ruid, long euid) -- Linux nr 113; -1 = unchanged
USYSC1 u_setreuid, 113

; long u_setregid(long rgid, long egid) -- Linux nr 114; -1 = unchanged
USYSC1 u_setregid, 114

; long u_getgroups(long size, unsigned int *list) -- Linux nr 115
USYSC1 u_getgroups, 115

; long u_setgroups(long size, const unsigned int *list) -- Linux nr 116
USYSC1 u_setgroups, 116

; long u_newfstatat(long dfd, const char *path, void *statbuf, long flags)
; 4th C arg RCX -> R10
align 16
u_newfstatat:
    mov     r10, rcx
    mov     eax, 262
    syscall
    ret

; long u_gettid(void)
USYSC1 u_gettid, 186

; long u_clone(unsigned long flags, void *stack, void *fn, void *arg)
; 4th C arg is RCX; SYSCALL clobbers RCX with return RIP → move to R10.
align 16
u_clone:
    mov     r10, rcx
    mov     eax, 56
    syscall
    ret

; long u_futex(uaddr, op, val, timeout, uaddr2, val3) -- 4th C arg RCX -> R10
align 16
u_futex:
    mov     r10, rcx
    mov     eax, 202
    syscall
    ret


; long u_arch_prctl(long code, unsigned long addr) -- Linux nr 158
USYSC1 u_arch_prctl, 158

; long u_set_tid_address(int *tidptr) -- Linux nr 218
USYSC1 u_set_tid_address, 218

; void u_exit(long code) - does not return
align 16
u_exit:
    mov     eax, 60
    syscall
.hang:
    hlt
    jmp     .hang

; void u_exit_group(long code) - process status, cancels peers
align 16
global u_exit_group
u_exit_group:
    mov     eax, 231
    syscall
.hang_group:
    hlt
    jmp     .hang_group

; ---- userland atomics (for pthread_mutex on futex) -----------------------
; unsigned int atomic_xchg(volatile unsigned int *p [RDI], unsigned int v [ESI])
; returns previous *p
global atomic_xchg

; long u_utimensat(long dfd, const char *path, const void *times, long flags)
align 16
u_utimensat:
    mov     r10, rcx
    mov     eax, 280
    syscall
    ret

; long u_statfs(const char *path, void *buf)
USYSC1 u_statfs, 137

align 16
atomic_xchg:
    mov     eax, esi
    xchg    dword [rdi], eax
    ret

; unsigned int atomic_cmpxchg(volatile unsigned int *p [RDI],
;                             unsigned int expected [ESI],
;                             unsigned int desired [EDX])
; returns previous *p (compare-and-swap with LOCK CMPXCHG)
global atomic_cmpxchg
align 16
atomic_cmpxchg:
    mov     eax, esi
    lock cmpxchg dword [rdi], edx
    ret

section .note.GNU-stack noalloc noexec nowrite progbits

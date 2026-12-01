;/* fakeos / flrt - Freestanding setjmp/longjmp and SMP atomic primitives
 * (Gas AT&T subset for fakecc).
 *
 * fakecc's .S assembler silently drops the `lock` prefix on `cmpxchg`, so
 * SMP compare-and-swap and fetch-add are encoded with verified machine bytes.
 */
    .text
    .globl fl_setjmp, fl_longjmp
    .globl fl_atomic_xchg32, fl_atomic_xchg64
    .globl fl_atomic_cmpxchg32, fl_atomic_cmpxchg64
    .globl fl_atomic_add64, fl_mfence

/* int fl_setjmp(u64 *jb):
 * jb[0]=rbx, jb[1]=rbp, jb[2]=r12, jb[3]=r13, jb[4]=r14, jb[5]=r15,
 * jb[6]=caller rsp, jb[7]=return rip. Returns 0 on direct call. */
fl_setjmp:
    mov %rbx, 0(%rdi)
    mov %rbp, 8(%rdi)
    mov %r12, 16(%rdi)
    mov %r13, 24(%rdi)
    mov %r14, 32(%rdi)
    mov %r15, 40(%rdi)
    lea 8(%rsp), %rdx
    mov %rdx, 48(%rdi)
    mov (%rsp), %rcx
    mov %rcx, 56(%rdi)
    xor %eax, %eax
    ret

/* void fl_longjmp(u64 *jb, long long val):
 * Restores callee-saved registers + caller rsp and jumps to saved rip
 * with non-zero return value (1 if val == 0). */
fl_longjmp:
    mov %rsi, %rax
    test %rax, %rax
    jnz .Lval_ok
    mov $1, %eax
.Lval_ok:
    mov 0(%rdi), %rbx
    mov 8(%rdi), %rbp
    mov 16(%rdi), %r12
    mov 24(%rdi), %r13
    mov 32(%rdi), %r14
    mov 40(%rdi), %r15
    mov 48(%rdi), %rsp
    mov 56(%rdi), %rcx
    jmp *%rcx

/* u32 fl_atomic_xchg32(u32 *ptr, u32 val) */
fl_atomic_xchg32:
    mov %esi, %eax
    xchg %eax, (%rdi)
    ret

/* u64 fl_atomic_xchg64(u64 *ptr, u64 val) */
fl_atomic_xchg64:
    mov %rsi, %rax
    xchg %rax, (%rdi)
    ret

/* u32 fl_atomic_cmpxchg32(u32 *ptr, u32 expected, u32 desired) -> old *ptr */
fl_atomic_cmpxchg32:
    mov %esi, %eax
    /* lock cmpxchgl %edx, (%rdi) */
    .byte 0xf0, 0x0f, 0xb1, 0x17
    ret

/* u64 fl_atomic_cmpxchg64(u64 *ptr, u64 expected, u64 desired) -> old *ptr */
fl_atomic_cmpxchg64:
    mov %rsi, %rax
    /* lock cmpxchgq %rdx, (%rdi) */
    .byte 0xf0, 0x48, 0x0f, 0xb1, 0x17
    ret

/* u64 fl_atomic_add64(u64 *ptr, i64 delta) -> old *ptr */
fl_atomic_add64:
    mov %rsi, %rax
    /* lock xaddq %rax, (%rdi) */
    .byte 0xf0, 0x48, 0x0f, 0xc1, 0x07
    ret

/* void fl_mfence(void) */
fl_mfence:
    .byte 0x0f, 0xae, 0xf0
    ret

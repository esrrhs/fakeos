/* fakeos userland C runtime entry (Gas AT&T for fakecc) */
    .text
    .globl _start
    .extern main
    .extern u_exit_group

_start:
    xor %ebp, %ebp
    mov (%rsp), %rdi
    lea 8(%rsp), %rsi
    call main
    /* main's return is the process status. exit_group fixes that code and */
    /* cancels sibling tasks. raw task exit would let the last peer publish */
    /* a different status. */
    mov %rax, %rdi
    call u_exit_group
.hang:
    hlt
    jmp .hang

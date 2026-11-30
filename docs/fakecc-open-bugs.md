# fakecc 未修复缺陷（fakeos 开发中仍在绕开的）

**状态**：上游 `f5bea59f` 未修。下面两条在 2026-11-30 用 `/tmp/fakecc-repro/fakecc`（11:45，3,157,632 字节）复现。
本地工作树 `/datanew/project/fakecc` 已修：`rdtsc` / `lock` / `addl` 会编码，不认识的 `.S` 指令失败而不是丢掉，`;` 是语句分隔符，naked 不再把参数写进调用者栈帧。`test/unit/test_as_s`（201 项）和 `test/e2e/cases/codegen/naked_caller_frame.c` 已过。`v0/` 已按 `src/` 重生成，并由 `v0/check_src_sync.sh` 自动校验。
**报告来源**：fakeos。已修复、不必再开的条目在文末。

两条都是「编译成功、机器码是错的」。fakeos 现在用 `.byte` 和自旋锁绕开，没有改 fakecc。

---

## 1. 汇编器静默丢掉不认识的指令，`lock` 前缀整行消失

`src/iasm.c` 的 `emit_line()` 遇到不认识的助记符直接 `return 1`。
`iasm_assemble_body()` 还把 `emit_line()` 的失败丢掉（`(void)emit_line(...)`）。
所以 `.S` 和 `asm` 都会编过，输出里少了指令。

不认识的指令里包括 fakeos 需要的 `rdtsc` 和 `lock cmpxchg`。
`lock` 本身也不是前缀：`lock addl`、`lock xchg` 整行被跳过，连后面那条本来会编码的指令都不剩。
无前缀的 `xchg` 是好的。

### 复现

```bash
export FAKECC_RT=/path/to/fakecc/runtime
cat > /tmp/drop.S << 'EOF'
.globl rdtsc_fn
rdtsc_fn:
    rdtsc
    ret
.globl cas_fn
cas_fn:
    lock cmpxchg %ecx, (%rdi)
    ret
.globl locked_add
locked_add:
    lock addl $1, (%rdi)
    ret
.globl plain_xchg
plain_xchg:
    xchg %eax, (%rdi)
    ret
EOF
fakecc -c /tmp/drop.S -o /tmp/drop.o
objdump -d /tmp/drop.o
```

2026-11-30 的实际输出：

```
rdtsc_fn:    ret
cas_fn:      ret
locked_add:  ret
plain_xchg:  xchg %eax,(%rdi); ret
```

内联汇编同样丢掉 `rdtsc`，只留下 `ret`：

```c
package main;
__attribute__((naked)) void t(void) {
    __asm__ volatile("rdtsc; ret");
}
int main(void) { return 0; }
```

### 同一汇编器的另一处：`.S` 不把 `;` 当语句分隔

gas 里 `;` 是下一条指令的分隔符。`iasm_emit_x86()`（内联汇编）按 `;` 切开，
`iasm_assemble_body()`（`.S`）不切。`.byte` 解析遇到非逗号就停，后面整行丢掉。

```asm
byte_semi:
    .byte 15; .byte 49; ret
```

实际只发出 `0x0f`。分成三行的 `.byte 15` / `.byte 49` / `ret` 是对的（`0f 31 c3`）。
内联里写 `.byte 15; .byte 49; .byte 195` 也是对的。

### 期望

- 不认识的助记符、前缀报错并让编译失败，不要生成少了指令的 `.o`。
- 至少实现 `rdtsc`（`0F 31`）和 `lock` 前缀（后面跟已支持的 `cmpxchg` / `xchg` / `add` / `xadd`）。
- `.S` 与内联汇编一样，把 `;` 当成下一条指令。

### fakeos 现在怎么绕

- `kernel/tsc.c` 的 `tsc_read`、`user/init.c` 的 `vd_tsc`：一条 `__asm__` 里只放一个逗号分隔的 `.byte`。
- 页引用计数不用 `lock cmpxchg`，改成叶子自旋锁 `ref_lock`（`docs/evidence/vm-shootdown-20261121/RESULT.md`）。

---

## 2. `__attribute__((naked))` 仍把参数写进调用者的栈帧

`src/codegen.c` 对 naked 函数跳过了 `push %rbp` / `mov %rsp,%rbp`（约 7104 行），
也跳过了自己的 `ret`（约 12294 行）。参数落栈没有跳过，落点仍是 `%rbp` 相对地址。
naked 函数自己没有帧，这个 `%rbp` 是调用者的，写入会改掉调用者的局部变量。

### 复现

```bash
export FAKECC_RT=/path/to/fakecc/runtime
cat > /tmp/naked.c << 'EOF'
package main;
__attribute__((naked)) int raw(int x) {
    __asm__ volatile("mov %edi, %eax; ret");
}
int main(void) {
    int local = 0x11111111;
    int r = raw(7);
    if (local != 0x11111111) return 2;
    return r == 7 ? 0 : 1;
}
EOF
fakecc -O0 /tmp/naked.c -o /tmp/naked
/tmp/naked; echo exit:$?
objdump -d /tmp/naked
```

2026-11-30 的结果：进程退出码 **2**（`local` 被改掉）。`raw` 的机器码：

```
mov %edi, -0x8(%rbp)    ; 写进调用者的帧
mov %edi, %eax
ret
mov $0x0, %esi          ; ret 之后还有编译器塞进来的指令
```

用户写的两条指令本身是对的。前面那条 `mov %edi,-8(%rbp)` 和 `ret` 后面的 `mov $0,%esi` 都不是用户写的。

无参数、只有一条 `.byte` 的 naked 函数（`tsc_read` 那种）调用结果碰巧是对的，
但函数体末尾同样多出 `mov $0,%esi`。

### 期望

naked 函数只发出用户的汇编：

- 不给参数分配栈槽，也不要 `mov %reg,-N(%rbp)`。
- 不在汇编后面再补指令。
- 参数按进入函数时的寄存器使用（SysV：第一个整数参数在 `%edi`/`%rdi`）。

### fakeos 现在怎么绕

计时读 TSC 的 naked 函数不声明参数，机器码收成一条 `.byte`。
需要 CAS 的路径不走 naked 汇编，改用自旋锁。见 `docs/evidence/vm-shootdown-20261121/RESULT.md` 和 `docs/evidence/tsc-vdso-20261121/RESULT.md`。

---

## 已核对、当前编译器上不再复现

这些以前在 fakeos 里出过问题。2026-11-30 的最小用例已经通过，**不要当作未修复缺陷重开**。
fakeos 源码里可能还留着绕开写法，那是历史代码，不是当前编译器仍坏的证据。

| 旧问题 | 现状 |
|---|---|
| `src/sema.c` 自举 use-after-free，stage0/stage1 差 5 字节 | [fakecc#92](https://github.com/esrrhs/fakecc/pull/92) `b2cac2ca` 已修。记录在 `docs/fakecc-bootstrap-nondeterminism.md` |
| 索引 dword RMW 吃掉 load/ALU，把下标寄存器当存储地址（pipe 偏移 444、信号、CFS 计数） | [fakecc#116](https://github.com/esrrhs/fakecc/pull/116) `dfb1c7b6` 已修。`a[i].f \|= m` 最小用例退出码 0 |
| O0 下 `imm64 ^ k` 用了循环上界寄存器（`docs/ldfake-order3-diagnosis.md`，钉 `2c1f4525`） | `p[k] = 0x5151C0DEC0DEULL ^ k`、`k < 4096` 退出码 0 |
| 第 5 个整数参数在 `%r8` 里是垃圾（`0xfffffff442d31e80`） | `take5(...)` 与「4 个 `unsigned long` + 比较得到的 int」退出码都是 0 |
| 函数指针参数解析失败 | `int apply(int (*fp)(int), int x)` 编译并运行通过 |
| `volatile` 结构体成员、二维结构体数组报 incomplete element type | `struct Box { volatile int x; }` 的 `grid[2][2]` 编译并运行通过 |
| arm64-darwin 分支上 Linux 目标 `fopen("w")` 标志位错 | 只在 `arm64-macos-backend`，不是 master。记录在 `docs/fakecc-arm64-port-fopen-flags.md` |

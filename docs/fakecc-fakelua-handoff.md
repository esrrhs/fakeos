# fakecc / fakelua 交接：裸机 fakelua 内核还卡在这两边的缺口

> 读者：fakecc、fakelua 两个仓库的实现者。  
> 对照提交：fakeos `dbaa91b`（`master`）。fakecc 以 fakeos CI 钉住的 `42439c8f60c27872bfa191cfa9dd91c135034fae` 为复现基线，修复落到主干，并保证从该提交到主干这条回归一直绿。  
> 背景设计：`docs/fakelua-os-design.md`。

fakeos 自己写裸机编译器 `flc`、微运行时 `flrt`，再把内核和用户态改成 `.lua`。两边不要接这个重写。下面只列已经在钉住的 fakecc 上撞到、而且 fakeos 不该继续用绕法盖住的缺口。

做完后 fakeos 会改钉、把 `arch/x86_64/setjmp.S` 里的机器码换回汇编助记符。内核侧的 `fl_cvar_t` 保持 `u64`，不改回 16 字节结构体。

---

## 1. fakecc

### 1.1 `.S` 汇编器：`lock` 前缀和 `cmpxchg` / `xadd` / `mfence`

`src/iasm.c` 的 `emit_line` 把一行的第一个标识符当成助记符，没有前缀位。助记符表里有 `xchg`，没有 `lock`、`cmpxchg`、`xadd`、`mfence`。认不出的助记符直接 `return 1` 丢掉整行，不报错。

因此下面两行都不会进目标文件：

```
lock cmpxchgl %edx, (%rdi)
mfence
```

`lock` 不是“前缀被剥掉、后面的 `cmpxchg` 还在”。整条指令消失。SMP 的比较交换如果编成这样，锁是空的。fakeos 现在在 `arch/x86_64/setjmp.S` 里用 `.byte` 硬编码。

验收：把下列 AT&T 编进 `.text`，字节必须是这一列，函数体不能是空的。

| 源 | 字节 |
|---|---|
| `lock cmpxchgl %edx, (%rdi)` | `f0 0f b1 17` |
| `lock cmpxchgq %rdx, (%rdi)` | `f0 48 0f b1 17` |
| `lock xaddq %rax, (%rdi)` | `f0 48 0f c1 07` |
| `mfence` | `0f ae f0` |

`rep` / `repz` 同样要有前缀位，不要再把第一个词当成助记符。已有的无 `lock` 的 `xchg` 保持不动。

### 1.2 SysV x86-64：16 字节整数聚合的传参和返回

钉住的 `42439c8f` 上，把 16 字节结构体当参数传入、再当返回值传出，值是坏的。当时的类型是：

```c
struct fl_cvar { int tag; int flags; long long v; }; /* 16 字节 */
```

调用形态是 `return neg(box(1))`，也就是返回 `-1`。被调函数看到的不是 SysV 规定的两个八字节（入参 `rdi`+`rsi`，返回 `rax`:`rdx`），结构被拆进了更多通用寄存器。`src/ir.c` 里已有把整数双八字节写回槽位的路径（`direct_ret_slot`），这条路径在该提交上没有保住这个类型。

这不是 fakelua 的 `CVar` 专属问题。内核里按值传递的 16 字节对象（virtio descriptor 这一类）走同一条 ABI。fakeos 把运行时值改成了 `typedef u64 fl_cvar_t`，只是绕开返回值，没有修编译器。

验收：下面三个函数对任意 `a/b/c` 都得原样或按注释返回，嵌套调用不能把字段摊进额外参数寄存器。

```c
struct S { int a; int b; long long c; };
struct S id(struct S s) { return s; }
struct S neg(struct S s) { s.c = -s.c; return s; }
struct S nest(struct S s) { return neg(id(s)); }

struct P { long long x; long long y; };
struct P idp(struct P p) { return p; }
```

`id` / `idp` 只使用 `rdi`+`rsi` 入参、`rax`:`rdx` 返回。再加一个“结构体是第 3 个参数、前面两个是 `long long`”的用例，确认寄存器分界没有把后半个八字节写进 XMM 或栈上的错位。

### 1.3 静态聚合的对齐

C 规定 `struct { unsigned long long hdr; unsigned char b[n]; }` 的对齐是 8，跟 `n` 无关。`flc/cgen.lua` 现在把 `b[]` 长度补成 8 的倍数再发出去，避免下一个静态对象落到非 8 对齐的地址上。运行时用指针低 3 位做类型标签，字符串对象必须 8 对齐。

补齐之后没有仍能复现的错位地址，不要按某一个旧符号地址去找。验收是这条本身：

```c
static const struct { unsigned long long hdr; unsigned char b[1]; } a = { 1, { 2 } };
static const struct { unsigned long long hdr; unsigned char b[3]; } c = { 3, { 4, 5, 6 } };
```

`a` 和 `c` 的地址都 8 对齐，`b` 的偏移都是 8。测试绿了之后 fakeos 可以继续补齐，也可以拆掉补齐，两边都正确。

### 1.4 包限定的类型名

包类型现在不能到处当类型用。已经看到的诊断：

- `struct flrt.fl_str` → `expected variable name but got '.'`
- 在静态声明里直接写带点的 typedef → `expected ';' but got '{'`

`typedef flrt.fl_cvar_t fl_cvar_t;` 这种先起本地别名的写法可以通过（`flrt_os/flrt_os.c` 就是这么写的）。

验收：`struct pkg.Name` 和已经 `typedef` 的 `pkg.Alias` 在参数、返回值、静态局部、结构体字段里都合法，不要求每个编译单元再起一次别名。

### 1.5 已有修复，做成永久回归，不要再退

`docs/ldfake-order3-diagnosis.md` 记过两处。`2c1f4525` 修过，该分支后续提交又把第一处编坏过。fakeos 的代码生成仍在躲这两种形状。

- 循环里 `p[k] = 0x5151C0DEC0DEULL ^ k` 必须写成 `常量 ^ k`。编成 `常量 ^ 循环上界` 就是错的。
- `arr[i].field |= x` 必须改 `arr[i]` 这个元素。下标不能被编译器存成别的值。

这两条在 `42439c8f` 和主干上都要有测试。测试绿了，fakeos 才会停止躲它们。

### 1.6 不要做

- 不要查 `flc: fakelua allocation size overflow`。Stage-1 的 `flc -c flc/tok.lua` 仍以这个字符串退出。没有缩小成单文件 C 之前，这是 fakeos 的 `flrt` / `flc` 问题。
- 不要改 `__syscall` 的参数顺序。现有 `mmap` 增长路径是通的。
- 不要为了这条链路去编译 C++，也不要改 fakelua 的宿主 JIT。

---

## 2. fakelua

裸机编译器是 fakeos 的 `flc/*.lua`，用 PUC Lua 5.4 做 Stage-0，不走 C++ `flua`。`flua` 的 TinyCC、sqlite、inih、Boost 依赖不用为操作系统去裁。

要守住的是语言契约，不是再写一个编译器。

### 2.1 把裸机子集写成规范，并配上编译失败测试

下面几条 `flc` 已经按 fakelua 现有规则实现。写进语法说明，并各留一个必须编译失败的测试，避免以后改语义把内核源码编坏：

- 文件第一条非空语句是 `package "Name"` 或 `package = "Name"`。跨包调用写 `pkg.func(...)`，没有 `require`。
- 文件顶层只有 `package`、`local` / 静态声明、`function` / `local function`。顶层调用、赋值、`return` 编译失败。
- 未声明名字编译失败，没有隐式全局。
- 定参函数实参个数必须与形参一致。变参必须写成 `...`。
- 算术和位运算不把字符串隐式转成数。拼接只用 `..`。整除是 `//`。
- `function T:f()` 和 `obj:f()` 插入 `self`。

另外加一个显式的内核 profile（名字用 `--mode=kernel` 即可）：拒绝浮点字面量，拒绝 `/`。内核路径不能为了这个 profile 去保存 XMM。宿主 JIT 的默认模式不用跟着禁浮点。

### 2.2 宿主 C 后端不要当成裸机后端

`src/compile/c_runtime_header.h` 进不了内核：

- `CVar` 是 16 字节，`union` 里有 `double`，并且有 `sizeof(CVar) == 16` 的编译期断言。
- 运行时是一串 `FL_*` 宏，依赖宿主 JIT 和带 GC/arena 的状态。

fakecc 也编不了这套 C++。裸机后端就是 fakeos 的 `flc`：输出没有 `#include`、没有 `#define`、没有 libc 的 fakecc `package`。在 fakelua 文档里写明这一点。

宿主 `CVar` 保持现在的 16 字节布局。等 fakecc 第 1.2 节的测试通过，宿主 JIT 可以继续用它。fakeos 内核不会改回这个布局：内核值是一个寄存器宽的 `u64`，低 3 位是标签，指针必须 8 对齐，联合体里没有 `double`。两边不要合成同一种表示。

可选，不做也不阻塞内核：如果希望 fakelua 自己长一个裸机后端，验收与 `flc` 相同。`--mode=kernel` 的 C 里没有浮点、没有宏、没有 `#include`；标成系统函数的导出是普通 C 整数/指针 ABI（`kmain`、`syscall_dispatch`、`isr_dispatch` 这种名字）；跨包调用发出完整的 `extern` 原型，让 `fakecc -c` 不必再扫兄弟目录。不要在 fakeos 里平行再维护第二套。

### 2.3 不要做

- 不要把 `flc` 或 `flrt` 迁回 fakelua 仓库。
- 不要为了 OS 去改 Stage-0。引导器是 `tools/flc_boot.lua` 加上系统里的 Lua 5.4。
- 不要改宿主 `CVar` 的大小或字段去凑 fakeos 的 tag-box。

---

## 3. 交回 fakeos 的方式

fakecc 把第 1 节的测试加进自己的回归，给出包含这些测试的提交号。fakelua 把第 2.1 节的失败测试和一段裸机 profile 说明加进仓库，给出提交号。

fakeos 收到提交号之后只做三件事：把 CI 和 `FAKECC_SRC` 的钉改到新 fakecc；用助记符替换 `setjmp.S` 里的 `.byte` 原子指令；对照第 2.1 节核对 `flc` 的报错是否还覆盖同一批程序。内核重写和 `flc` 的 Stage-1 不动点仍留在 fakeos。

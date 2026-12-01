# Fakelua-OS 总体架构设计方案与实施计划

> **文档状态**：正式工程实施蓝图（Baseline: `233cffb`）  
> **目标终态**：将 `fakelua` 打造为兼具高级表达力与零开销裸机控制力的系统编程语言，用 `.lua` 全量重写 `fakeos` 的**自举编译器（`flc`）、内核本体、硬件驱动、网络协议栈、用户态基础库、交互式 Shell/REPL 与全部用户态工具**，仅保留极薄 CPU 特权级汇编桩与裸机微运行时，并在运行中的 Fakelua-OS 内部完成全栈 `.lua -> fakecc C -> ELF64 -> Multiboot 内核` 的逐字节一致自举与二次 QEMU 引导验证。

---

## 1. 核心设计哲学：为什么用 `fakelua` 写裸机操作系统？

传统高级动态语言（标准 Lua、Python、Java、Go、Lisp）进入 Ring-0 内核时，普遍受困于三大顽疾：**Stop-the-World GC 停顿引起的调度与中断抖动**、**动态装箱与哈希查找导致的热路径性能塌陷**、以及**缺乏确定性的裸机物理内存与特权指令控制**。

`fakelua` 的核心设计与操作系统内核的底层运行规律存在天然同构性：

1. **无 GC 的帧级碰撞分配（Arena Bump Allocation）同构于内核“陷入帧（Trap / Syscall / IRQ Frame）”**：
   - 操作系统内核并非单一无限增长的长函数，而是由海量有界短事务驱动的状态机：一次 `SYSCALL`、一次缺页异常 `#PF`、一次外设硬中断 `IRQ`、或一次守护线程轮询迭代。
   - 在 `fakelua-sys` 中，我们将标准 `fakelua` 的单状态帧池升级为 **基于水位线栈（Watermark Discipline）的 Per-Task / Per-CPU IRQ 双层无 GC Arena**。在系统调用或命令循环中构造路径字符串、解析协议头、拼装目录项时，直接以 $O(1)$ 指针碰撞分配临时字符串与表；事务出口仅需一条指针回退指令即可释放全部瞬态内存——**零 GC 停顿、零 `kfree` 碎片、零悬垂泄漏**。
2. **静态效应分析与双轨代码生成（Effect-Typed Dual-Track Codegen）**：
   - 通过全程序调用图效应推导（`EFFECT_ARENA` / `EFFECT_BOXED`），将纯 64 位整数运算、位操作、页表遍历、自旋锁、MMIO 驱动热路径直接编译为 **零装箱、无运行时上下文依赖的原生 64 位机器函数**，可直接被汇编中断入口、早期引导代码（PMM/Slab 尚未上线前）及 `#DF` 独立异常栈安全调用。
   - 将涉及字符串处理、动态表、闭包与多返回值的控制面逻辑（如 VFS 路径规范化、`/proc` 快照生成、Shell 语法执行、自举编译器 `flc`）自动接入 `FlCtx` 帧级 Arena 快路径。
3. **三位一体全自研工具链闭环（`flc` + `fakecc` + `ldfake`）**：
   - 摒弃宿主机 C++23 / Boost / Flex / Bison / GNU ld 依赖，**直接用 `fakelua` 语言编写裸机自举编译器 `flc`**，输出无宏、无头文件的 `fakecc` 原生 `package` 代码，交由自研 `fakecc`（SSA 后端与汇编器）及用 `.lua` 重写的 `ldfake` 链接生成高半核 Multiboot 镜像，实现从语言前端、中后端优化、汇编器、链接器到多核操作系统的 100% 自主闭环。

---

## 2. 总体系统分层与构建自举流水线

### 2.1 运行时架构分层图

```
+================================================================================+
|                         Ring-3 User Space (100% .lua)                          |
|  +--------------------------------------------------------------------------+  |
|  | Self-Hosting Toolchain : /bin/flc (flc/*.lua) | kbuild.lua | ldfake.lua  |  |
|  | Interactive Lua-Shell  : /bin/sh (POSIX 管线/作业控制 + Fakelua REPL)     |  |
|  | Coreutils & Daemons    : init / login / ls / grep / sed / ed / nc / ping |  |
|  +--------------------------------------------------------------------------+  |
|  | Userspace Runtime      : ulib.lua + flrt_user (usys.S + crt0.S 极薄入口) |  |
+================================================================================+
                        ▲  SYSCALL / SYSRET (MSR_LSTAR) & vDSO  ▼
+================================================================================+
|                    Ring-0 Higher-Half Kernel (95%+ .lua)                       |
|  +--------------------------------------------------------------------------+  |
|  | Syscall & Native Core  : syscall / sysfile / sysproc / native / natcap   |  |
|  | Execution & SMP Sched  : sched (Per-CPU CFS rbtree) / proc / uproc / tsc |  |
|  | VFS, Storage & IPC     : ramfs / dirent / ext2 (Ordered JL) / pipe / tty |  |
|  | Network Stack          : net (Zero-Copy Raw + ARP/IPv4/ICMP/DHCP/UDP/TCP)|  |
|  | Device Drivers         : uart / vga / kbd / pci / virtio_blk·net / ahci  |  |
|  | Memory Subsystem       : pmm (Buddy) / vmm (PML4) / slab (Per-CPU) / as  |  |
|  | Arch Control Plane     : arch / gdt / idt / isr / lapic / ioapic / smp   |  |
|  +--------------------------------------------------------------------------+  |
|  | Bare-Metal Micro-RT    : flrt (Watermark Arena / CVar / String / Table)  |  |
|  | Privileged ASM HAL     : boot.asm / ap_tramp.asm / sysentry.S / switch.S |  |
|  | (< 5% TCB)               desc.S / io.S / setjmp.S                        |  |
+================================================================================+
|                       x86-64 Hardware (SMP / APIC / VirtIO / AHCI)             |
+================================================================================+
```

### 2.2 四阶段自举闭环（Stage 0 → Stage 3）

```
[Stage 0: 宿主引导]
  Host Lua 5.4 / flua ──运行──► flc/*.lua ──编译 flc/*.lua──► build/stage0/flc_*.c
                                                                  │ (fakecc 静态链接)
                                                                  ▼
                                                          build/host/flc (Stage-1 原生编译器)

[Stage 1: 宿主自举不动点校验]
  build/host/flc ──重编 flc/*.lua──► build/stage1/flc_*.c ──(fakecc)──► build/host/flc-stage2
  门禁断言: SHA256(stage0/*.c) == SHA256(stage1/*.c) 且 cmp(flc, flc-stage2) 逐字节一致！

[Stage 2: 全系统交叉构建]
  build/host/flc ──编译内核 43 个 .lua 模块──► build/gen/kernel/*.c ──(fakecc -c)──► *.o
  build/host/flc ──编译用户态 ~116 个 .lua──► build/gen/user/*.c   ──(fakecc)────► /bin/* ELFs
  fakecc -T boot/linker.ld --kernel-multiboot ──链接──► build/fakeos.elf

[Stage 3: Fakelua-OS 内部原生自举与二次引导]
  QEMU 启动 build/fakeos.elf (SMP 1/2/4)
    └─► /bin/kbuild (kbuild.lua)
          ├─► 调用 /bin/flc 将 /src/**/*.lua 编译为 /mnt/gen/**/*.c
          ├─► 调用 /bin/fakecc 编译为 .o，并与 /ref/**/*.o 逐字节比对 (100% identical)
          ├─► 调用 /bin/ldfake (ldfake.lua) 链接产出 /mnt/fakeos-new
          └─► 调用 /bin/dumpbin (dumpbin.lua) 串口导出镜像 ──► 第二个 QEMU 实例引导验证全绿！
```

---

## 3. `fakelua-sys` 语言规范与裸机扩展契约

`flc` 严格继承并执行 `fakelua` 的核心工程约束，杜绝动态脚本隐患，同时提供零开销裸机系统扩展：

### 3.1 严格保留的 `fakelua` 核心规则
1. **显式包声明**：每个 `.lua` 文件首条非空语句必须为 `package "pkg_name"`（或 `package = "pkg_name"`）。跨包调用直接写 `pkg_name.func_name(...)`，无需 `require`，由编译器静态绑定符号。
2. **受控文件级作用域**：文件顶层仅允许 `package` 声明、`local` 常量/静态存储声明及 `function` / `local function` 定义；禁止顶层裸执行语句。
3. **禁止隐式全局变量**：所有局部变量必须以 `local` 显式声明；读写未声明标识符直接在编译期报错。
4. **严格函数元数检查（Strict Arity）**：定参函数调用实参数量必须与形参完全一致，缺失或多传均在编译期拒绝；可变参数必须显式声明 `...`。
5. **禁止隐式类型转换**：算术与位运算符（`+ - * // % & | ~ << >>`）严禁将字符串隐式转为数值；字符串拼接专用 `..`。
6. **控制流增强**：完整支持 `if/elseif/else`、`while`、`repeat/until`、数值 `for`、泛型 `for ... in`、`break`、`continue`、`goto` / `::label::`、多返回值解构 `local a, b = fn()` 以及闭包捕获。

### 3.2 编译模式与内核无浮点铁律（`--mode=kernel | user`）
- **`--mode=kernel`（Ring-0 裸机模式）**：
  - 编译期静态禁止浮点数字面量（如 `3.14`）与浮点除法 `/`（必须使用整除 `//` 與 64 位整数运算）；
  - 内核态 `CVar` 联合体剥离 `double` 字段，生成的 C 代码绝不触发任何 `xmm` / `x87` 指令，保证系统调用与硬中断路径无需每次保存/恢复 512 字节 FPU 状态即可绝对安全。
- **`--mode=user`（Ring-3 用户态模式）**：
  - 允许整数与完整的字符串/表/文件/系统调用标准库，支撑 Shell、文本处理工具与自举编译器 `flc` 高速运行。

### 3.3 裸机系统内建原语（Zero-Overhead Compiler Intrinsics）

以下内建模块在 `flc` 代码生成阶段**直接内联展开为原生 C 表达式或极薄汇编调用**，不产生动态函数查找与 `CVar` 装箱：

#### (1) `mem.*` —— 物理/虚拟内存直访与静态 `.bss` 分配
- **编译期静态存储（解决 PMM/Slab 初始化前的早期引导内存需求）**：
  - `local buf = mem.bss(size_bytes, align_bytes)`：在生成的 C 包中发射对齐的静态 `.bss` 数组 `static unsigned char _fl_bss_N[size]`，运行时直接求值为其 64 位虚拟首地址（`int64`）。GDT、IDT、TSS、IST 异常栈、早期页表、PMM 伙伴阶表、Slab 元数据、64 槽 `TCB` 与 `process_owner` 池全部通过 `mem.bss` 零分配静态就位。
  - `local ro = mem.rodata(str_literal)` / `mem.cstr(str_literal)`：获取零结尾只读字节串首地址与长度。
- **标量指针解引用（直接生成强类型指针读写）**：
  - 无符号读取：`mem.r8(addr)`、`mem.r16(addr)`、`mem.r32(addr)`、`mem.r64(addr)`
  - 有符号读取：`mem.s8(addr)`、`mem.s16(addr)`、`mem.s32(addr)`
  - 标量写入：`mem.w8(addr, val)`、`mem.w16(addr, val)`、`mem.w32(addr, val)`、`mem.w64(addr, val)`
- **MMIO `volatile` 设备寄存器直访（专供 LAPIC、IOAPIC、PCI/VirtIO Modern Cap、AHCI ABAR、VGA）**：
  - `mem.vr8/vr16/vr32/vr64(addr)` 与 `mem.vw8/vw16/vw32/vw64(addr, val)`
- **结构体字段偏移辅助（编译期常量折叠）**：
  - 配合文件级 `local OFF_TCB_RSP = 16` 常量，通过 `mem.r64(tcb + OFF_TCB_RSP)` / `mem.w64(tcb + OFF_TCB_RSP, rsp)` 实现确定性字节级内存布局控制（亦可声明 `mem.struct` 自动计算对齐偏移）。
- **块操作与原子原语**：
  - `mem.copy(dst, src, len)`、`mem.move(dst, src, len)`、`mem.fill(dst, byte_val, len)`、`mem.cmp(a, b, len)`
  - `mem.atomic_xchg32(addr, val)`、`mem.atomic_xchg64(addr, val)`、`mem.atomic_cmpxchg32(addr, expected, desired)`、`mem.atomic_cmpxchg64(addr, expected, desired)`、`mem.atomic_add64(addr, delta)`、`mem. compiler_barrier()`、`mem.mfence()`
  - *注*：鉴于 `fakecc` 内置 `.S` 汇编器会静默丢弃 `lock cmpxchg` 前缀，所有 `atomic_*` 统一在 `arch/x86_64/io.S` 中使用精确校验过的机器码序列（`.byte 0xf0, ...` / `xchg` 隐式锁）实现，杜绝 SMP 竞态。

#### (2) `hal.*` —— CPU 特权指令与链接器符号桥接
- **端口 I/O**：`hal.inb(port)`、`hal.outb(port, val)`、`hal.inw(port)`、`hal.outw(port, val)`、`hal.inl(port)`、`hal.outl(port, val)`、`hal.io_wait()`
- **中断与核心控制**：`hal.cli()`、`hal.sti()`、`hal.irq_save()`、`hal.irq_restore(flags)`、`hal.pause()`、`hal.hlt()`、`hal.sti_hlt()`
- **控制寄存器与页表刷新**：`hal.rcr2()`、`hal.rcr3()`、`hal.wcr3(phys)`、`hal.rcr0()`、`hal.wcr0(v)`、`hal.rcr4()`、`hal.wcr4(v)`、`hal.invlpg(va)`
- **MSR 与时间戳**：`hal.rdmsr(msr)`、`hal.wrmsr(msr, val)`、`hal.rdtsc()`、`hal.cpuid_eax(leaf, sub)`、`hal.cpuid_ebx(...)`、`hal.cpuid_ecx(...)`、`hal.cpuid_edx(...)`
- **描述符与上下文切换**：`hal.lgdt(gdtr_ptr)`、`hal.lidt(idtr_ptr)`、`hal.ltr(sel)`、`hal.switch_to(old_rsp_ptr, new_rsp)`、`hal.enter_user_iret(rip, rsp, rflags, cs, ss)`
- **符号地址与函数指针调用**：
  - `hal.sym("_kernel_text_start")`：获取链接脚本或汇编全局符号地址；
  - `hal.fn_ptr(pkg.fn)`：获取无装箱系统函数的原生函数指针（供 `kthread_create`、中断门派发、异步块 I/O 完成回调使用）；
  - `hal.call_fn1(fn_ptr, a0)` / `hal.call_fn2(...)` / `hal.call_fn3(...)`：间接调用原生函数指针。

#### (3) `cabi.*` —— 与汇编入口和渐进迁移期的 C ABI 精确绑定
- 在模块中通过 `function cabi.export_kmain(magic, mbi_addr)` 或顶层标注 `--@export kmain` 声明的函数，`flc` 除了生成包内符号外，还会发射精确匹配的 C 全局导出符号（如 `kmain`、`isr_dispatch`、`syscall_dispatch`、`smp_ap_main`），使汇编入口桩无需任何额外手工胶水即可直接调用 `.lua` 内核入口。

---

## 4. 裸机微运行时 `flrt` 与双层无 GC 内存架构

### 4.1 为什么不复用宿主 `c_runtime_header.h`？
宿主 `fakelua` 的 `c_runtime_header.h` 长达 3,350 行，依赖 `#include <math.h>`、大量多层嵌套 `#define` 宏、全局静态 `static State *_S` 以及 C++23 `HeapAllocator`。在 `fakecc`（无预处理器宏）与 4 核抢占式 SMP 内核环境下，必须设计全新的 **纯 `fakecc` 包形态微运行时 `flrt`（`flrt/flrt.c`，约 800~1,200 行）**。

### 4.2 双层内存模型（Dual-Tier Memory Model）

```
Per-Task / Per-CPU Execution Context (FlCtx, 64 Bytes, 嵌入 TCB 及 Per-CPU IRQ 槽)
┌──────────────────────────────────────────────────────────────────────────────┐
│ arena_base : u64   │ arena_curr : u64   │ arena_end : u64   │ err_jmp : ptr │
└─────────┬────────────────────┬────────────────────┬──────────────────────────┘
          │                    │                    │
          ▼                    ▼ (Watermark M)      ▼
          [ 已分配帧内对象区    | 新一轮循环/子调用区 | 空闲碰撞空间 ...        ]
```

1. **Tier 1：Watermark Frame Arena（瞬态帧池，服务动态 `VarString` / `VarTable` / `VarMulti` / `VarClosure`）**
   - **内核态绑定**：
     - 每个内核线程 / 用户进程内核态栈旁挂接独立的 **Task Arena**（默认按需绑定 buddy 页，如 `32 KiB`）；当线程在 `syscall` 内因 `wait_queue` / `futex` / 磁盘 I/O 睡眠切走时，`FlCtx` 随 `TCB` 一起挂起，唤醒后继续使用同一 Arena，直到 `syscall_dispatch` 返回用户态前统一回退到 `0`。
     - 每个物理 CPU 独立拥有静态预留的 **Per-CPU IRQ Arena**（`16 KiB` `.bss`）；硬中断入口切换到 `irq_ctx`，中断退出立即归零，绝不污染被抢占线程的 `Task Arena`。
   - **用户态绑定**：
     - 进程启动时通过 `mmap` / `brk` 建立可扩展连续 Arena（如 `1 MiB ~ 16 MiB`，供 `sh.lua`、`flc` 编译器等使用）。
   - **显式水位线原语（解决长循环内存回收）**：
     - `local mark = flrt.mark()`：读取当前 `arena_curr`；
     - `flrt.release(mark)`：将 `arena_curr` $O(1)$ 回退至 `mark`。
     - 在 `sh.lua` 主循环、`net_worker` 守护循环以及 `flc` 多文件顺序编译循环中，每轮迭代包裹 `mark/release`，即可在保持跨轮状态不丢失的前提下实现 **100% 零内存增长、零 GC 停顿**。

2. **Tier 2：Persistent Kernel / Host Storage（跨帧持久存储）**
   - 内核核心数据结构（`TCB[64]`、`process_owner[64]`、`nc_objects[64]`、页表帧、Slab 对象、Ext2 元数据缓存、TCP Socket 表）全部存放在 **`mem.bss` 静态池** 或 **`mem/slab.lua` / `mem/pmm.lua` 管理的物理/内核堆内存** 中，通过 64 位整数句柄/地址与 `mem.r*/w*`（或结构体访问器）直接操作，生命周期完全独立于 Frame Arena。

### 4.3 SMP 安全的当前上下文获取
- 在内核态，`flrt_ctx()` 通过读取 `%gs` Per-CPU 结构中的 `current_fl_ctx` 指针获取当前执行体的 `FlCtx*`（早期单核 `gs` 就绪前自动回退至 `bsp_boot_ctx` 静态缓冲）。
- 纯系统函数（`EFFECT_ARENA == 0`）在编译期被静态证明不访问 `FlCtx`，完全不生成 `flrt_ctx()` 调用。

---

## 5. 自举编译器 `flc` 内部架构设计（`flc/*.lua`）

`flc` 全部采用严格合规的 `fakelua` 子集编写，模块化拆分如下：

- `flc/tok.lua`（`package "tok"`）：手写高性能词法分析器，完整支持 Lua 5.4 长短字符串、`[[...]]`/`[=[...]=]` 多行字面量、十六进制/十进制 64 位整数字面量（含 `0xFFFFFFFF80000000` 无符号全宽常量！）、`//`、`~=`、`<<`、`>>`、`..`、`...`、`::`、注释（含 `--@export` 编译指示）及精确到行列号的诊断定位。
- `flc/ast.lua`（`package "ast"`）：紧凑 AST 节点构造与遍历器。
- `flc/parser.lua`（`package "parser"`）：递归下降语句解析 + Pratt 运算符优先级表达式解析器，覆盖全部 `fakelua` 语法（含 `continue`、`goto`、冒号方法定义与调用、多左值赋值、表构造器）。
- `flc/sema.lua`（`package "sema"`）：
  - 首行 `package` 提取与文件顶层声明合法性检查；
  - 词法作用域符号表（强制 `local` 检查、遮蔽追踪、闭包 Upvalue 捕获标记）；
  - 跨模块导出签名表加载（支持多模块接口签名交叉校验，编译期强制执行 **Strict Arity**）；
  - `--mode=kernel` 下静态拦截任何浮点字面量与浮点算子。
- `flc/infer.lua`（`package "infer"`）：
  - 不动点类型与效应推导器：识别纯整型参数/局部变量（`TYPE_INT`、`TYPE_BOOL`、`TYPE_VOID` vs `TYPE_VAR`）；
  - 推导 `Table_Spec` 静态结构体字段布局；
  - 计算调用图传递闭包上的 `EFFECT_ARENA`，自动划分 **Unboxed Native C Function** 与 **Boxed `CVar` Function**，并在两者互相调用处自动插入零歧义装箱/拆箱桥接桩。
- `flc/cgen.lua`（`package "cgen"`）：
  - 面向 `fakecc` 的无宏、无 `#include` 代码生成器；
  - 输出标准 `package <out_pkg>; import flrt; import <deps...>;`；
  - 内联展开 `mem.*`、`hal.*`、`flrt.mark/release`；
  - 主动规避 `fakecc` 历史代码生成边界（如不在结构体数组下标左值上发射复合赋值 `arr[i].f |= x`，统一发射临时指针解引用；不在循环归纳变量上构造触发旧版 O0 BXOR 缺陷的形态），确保 `-O0` / `-O1` 下机器码 100% 确定且可逐字节复现。
- `flc/main.lua`（`package "main"`）：CLI 驱动入口，支持单模块编译 `-c in.lua -o out.c`、跨包头文件/签名索引生成 `--scan`、`--mode=kernel|user`，同时兼容 Stage-0 宿主引导与 OS 内 `/bin/flc` 独立运行。

---

## 6. 全量模块重写映射表（不漏一包，彻底替换）

### 6.1 唯一保留的底层汇编与微运行时基座（`< 5%` 代码）
- `arch/x86_64/boot.asm`：Multiboot 1/2 头、32 位保护模式切入 64 位长模式、初始高半核页表、激活 SSE/NXE、跳入 `kmain`。
- `arch/x86_64/ap_tramp.asm` & `ap_tramp_blob.S`：SMP AP 核实模式启动跳板（`@ 0x8000`）。
- `arch/x86_64/io.S`：端口 I/O、控制寄存器读写、MSR 读写、`invlpg`、`cli/sti/sti_hlt`、SMP 安全的 `lock` 原子指令封装。
- `arch/x86_64/desc.S`：`lgdt`/`lidt`/`ltr`、49 个异常/中断汇编入口桩（保存全量通用寄存器与 `movdqu` XMM 快照，回调 Lua 实现的 `isr_dispatch`）。
- `arch/x86_64/switch.S`：`switch_to` 内核线程上下文切换、`kthread_entry` 跳板、`user_iret_trampoline`。
- `arch/x86_64/sysentry.S`：`SYSCALL` / `SYSRET` 纳秒级特权级切换与信号帧返回改写桩，回调 Lua 实现的 `syscall_dispatch`。
- `arch/x86_64/setjmp.S` + `flrt/flrt.c`：裸机 `fl_setjmp`/`fl_longjmp` 与无 GC 双层 Arena、`CVar`/字符串/表核心原语。
- 用户态极薄入口：`user/crt0.S` + `user/usys.S` + `flrt/flrt_user.c`。

### 6.2 内核 43 个模块全量 `.lua` 重写清单（`kern/**/*.lua`）
1. **基础与架构包（`kern/arch/`）**：
   - `types.lua`（常量、位掩码、errno、系统调用号与内核结构体偏移契约）
   - `arch.lua`、`gdt.lua`（Per-CPU 64 位 TSS + RSP0 + IST1）、`idt.lua`、`isr.lua`（`#DE`/`#UD`/`#PF`/`#GP` 捕获恢复与寄存器快照 Dump）、`lapic.lua`（PIT 校准 100Hz 周期节拍 + EOI + IPI 发送）、`ioapic.lua`、`smp.lua`（ACPI MADT 解析 + AP 唤醒握手）、`tsc.lua`（高精度 TSC 校准 + `0x50000000` vDSO 时钟页发布）
2. **驱动子系统（`kern/drivers/`）**：
   - `kprintf.lua`（双通道无锁/自旋锁格式化日志）、`uart.lua`（COM1 16550 IRQ4 环形收发）、`vga.lua`（80x25 文本 + ANSI CSI 颜色/光标/擦除）、`kbd.lua`（PS/2 Set-1 扫描码 IRQ1）、`pci.lua`（PCI 配置空间枚举、BAR64、MSI/MSI-X 多向量使能）、`virtio_blk.lua`（Legacy I/O + Modern MMIO + MSI-X）、`ata.lua`（PIO 28-bit LBA）、`ahci.lua`（SATA DMA + Async NCQ 多槽并发 + 跨调用方 Bio Queue）、`blk.lua`（统一同步/异步块层 `blk_async_rw` + 完成回调）、`virtio_net.lua`（Legacy/Modern 双队列 MSI-X 收发分离 + 零拷贝描述符翻转）
3. **现代内存管理子系统（`kern/mem/`）**：
   - `pmm.lua`（Multiboot mmap 解析、11 阶伙伴系统、NUMA 节点/热插拔模拟接口、HHDM 全物理内存 2MiB 大页扩展）、`vmm.lua`（4 级 PML4 页表映射/查询/卸载、大页支持、NX 控制）、`slab.lua`（24 尺寸类 32KiB Slab Run + Per-CPU 无锁对象缓存）、`as.lua`（进程独立 PML4、VMA 管理、全局零页按需分页、引用计数串行化 COW Fork、64 页分批 IPI TLB Shootdown、`VMA_FILE` 映射写回、`VMA_PHYS` 钉住设备页、Swap/Reclaim/OOM/Memcg/ASLR 支持）、`memtest.lua`
4. **文件系统、IPC 与终端（`kern/fs/` & `kern/io/`）**：
   - `ramfs.lua`（静态 incbin 文件 + 16MiB 动态扩容文件 + 硬/软链接 + 权限/时间戳）、`dirent.lua`、`ext2.lua`（多块组 BGDT、一/二/三重间接块、Ordered Journal + Descriptor/Revoke/Commit 环 + Meta-Copy Replay + `blk_async` 批量写）、`rootfs.lua`、`vfstest.lua`、`tty.lua`（Canonical 行编辑、历史记录、Tab/双 Tab 补全、Termios `ioctl`、前台进程组 Ctrl-C/Ctrl-Z 信号投递）、`pipe.lua`（`kmutex` + `wait_queue_sleep_unlock` 环形管道）、`epoll.lua`
5. **网络协议栈（`kern/net/`）**：
   - `net.lua`（AF_XDP 风格 `raw_create/map/tx_kick/close` 64KiB 共享 DMA 帧池、ARP 缓存与解析、IPv4 分发、ICMP Echo、DHCP Discover/Request/T1·T2 续租状态机、UDP Socket、TCP 三次握手/滑动发送/100Hz 定时重传/半关闭全双工流）
6. **多核调度、原生能力对象与系统调用核心（`kern/sched/` & `kern/sys/`）**：
   - `sched.lua`（64 槽 `TCB` 与 `process_owner` 共享资源表、Per-CPU 分片 `rq_locks[cpu]`、CFS 侵入式红黑树 + 嵌套 `task_group` 层级公平调度、跨核工作窃取与 Vector-34 IPI 负载均衡、每任务高精度单调 Deadline 定时器、Go 风格 `sched_park_prepare/commit` 可中断睡眠准入、`kmutex`/`ksem`/`wait_queue`）
   - `native.lua` + `natcap.lua`（64 对象每对象锁分片核心、48 位不回绕代数进程能力表、`0..256B` 定界消息与二阶段全有全无 `DUP`/`MOVE` 能力传递、抗死亡毒化恢复 `NC_MUTEX`、公平轮转多路复用 `nat_wait_any`、免 `fork` `nat_process_spawn` 与任务级 `nat_task_spawn/join/cancel`）
   - `proc.lua`（`/proc/self/*`、`/proc/cpuinfo`、`wait4` 与孤儿进程收养）、`uproc.lua`（ELF64 加载器、SysV 初始栈构造、`execve`）、`syscall.lua`、`sysfile.lua`、`sysproc.lua`（含 `futex`、`clone`、`arch_prctl` TLS、`rt_sigaction`/`rt_sigreturn`、`itimer`、`rlimit`）、`proctest.lua`、`kmain.lua`

### 6.3 用户态全量 `.lua` 重写清单（`user_lua/**/*.lua`）
1. **用户态基础库（`user_lua/lib/`）**：
   - `ulib.lua`：封装全部 Linux 兼容与 Fakeos Native（`500..528`）系统调用、用户态缓冲 I/O、字符串/路径/正则工具、命令行选项解析、DNS 客户端、MD5/SHA1/SHA256/CRC32/Base64/FNV-1a 算法及 `pthread` 线程/Futex 辅助。
2. **核心交互环境与自举编译器工具链**：
   - `init.lua`：PID 1 用户态全面自检驱动并切换进入 `login` / `sh`；
   - `login.lua`：`/etc/passwd` 认证与凭证初始化；
   - `sh.lua`：**Fakelua-OS 双模交互式 Shell**——既完整兼容原有 POSIX Shell 管线（`|`、`<`、`>`、`>>`、`&&`、`||`、后台 `&`、`jobs/fg/bg`、`if/for/while/until/case`、函数/`local`/别名/算术展开 `$(( ))`/历史持久化），又原生内建 **`lua <expr|file.lua>` / REPL 即时解释器引擎**（用 `fakelua` 编写的轻量解释器模块），让用户在 OS 终端直接交互式编写并运行 Fakelua 脚本操控系统调用与 Native Channel！
   - `/bin/flc`（复用同一套 `flc/*.lua` 源码直接编译为用户态静态 ELF！）；
   - `kbuild.lua`：在 OS 内驱动 `/bin/flc` -> `/bin/fakecc` 重编全部 43 个内核 `.lua` 模块，逐字节核验 `/ref/*.o`，并调用 `/bin/ldfake`；
   - `ldfake.lua`：完整纯 `.lua` 实现的 ELF64 可重定位对象解析器与高半核 Multiboot ELF32 静态链接器（支持全部 `R_X86_64_*` 重定位、合成 GOT 与 `@response` 文件）；
   - `dumpbin.lua`：长度分帧 Base64 串口镜像导出工具。
3. **全套命令行工具集（110+ 个 `.lua` 程序，保持 `/bin/*` 100% 兼容覆盖）**：
   - 文件与目录：`ls`、`cat`、`cp`、`mv`、`rm`、`mkdir`、`rmdir`、`ln`、`touch`、`chmod`、`chown`、`chgrp`、`stat`、`df`、`du`、`find`、`readlink`、`realpath`、`truncate`、`mktemp`、`install`、`sync`、`unlink`、`dd`、`file`、`pathchk`
   - 文本流处理：`head`、`tail`、`wc`、`grep`、`sed`、`ed`、`sort`、`uniq`、`cut`、`tr`、`paste`、`join`、`comm`、`diff`、`cmp`、`nl`、`fold`、`fmt`、`expand`、`unexpand`、`pr`、`column`、`split`、`csplit`、`rev`、`tac`、`shuf`、`strings`、`printf`、`echo`、`yes`
   - 编码与校验：`od`、`hexdump`、`xxd`、`base64`、`cksum`、`sum`、`md5sum`、`sha1sum`、`sha256sum`
   - 进程、系统与网络：`ps`、`free`、`kill`、`nice`、`nohup`、`timeout`、`watch`、`time`、`sleep`、`uname`、`arch`、`hostname`、`nproc`、`date`、`cal`、`id`、`whoami`、`groups`、`logname`、`getent`、`env`、`printenv`、`pwd`、`which`、`xargs`、`expr`、`factor`、`tsort`、`test`、`true`、`false`、`seq`、`tty`、`stty`、`tput`、`clear`、`reset`、`ping`、`udptest`、`nc`

---

## 7. 渐进无损实施计划与验收里程碑（Implementation Roadmap）

为确保重构全程**每一步都可编译、可引导、可跑自动化门禁验证**，绝不陷入“推倒重写后黑屏无法定位”的泥潭，采用 **同符号 ABI 混合链接、自底向上逐层绞杀旧 C 代码** 的六阶段实施计划：

### Milestone 0：工具链盘点、QEMU 验证底座与总体设计定稿（本阶段）
- 固化本设计文档 `docs/fakelua-os-design.md`；
- 校验宿主机 `seed fakecc`（基于 CI 验证基线 `42439c8f`）与 QEMU 8.2 容器透明包装脚本 `tools/qemu_wrap.sh`，确保现有测试套件可在当前机器一键稳定执行。

### Milestone 1：用 `fakelua` 实现自举编译器 `flc` 与裸机微运行时 `flrt`
- 编写 `flc/*.lua`（词法、语法、严格语义校验、64 位整数与结构体类型推导、`EFFECT_ARENA` 分析、面向 `fakecc` 的无宏 C 包代码生成器）；
- 编写宿主 Stage-0 引导加载器 `tools/flc_boot.lua`，编译产出原生 `build/host/flc`，并立即建立 **Stage-1 == Stage-2 逐字节不动点自举测试（`scripts/test_flc_bootstrap.py`）**；
- 实现 `flrt/flrt.c` + `arch/x86_64/setjmp.S`（双层 Watermark Arena、`CVar`、字符串/表操作、`mem.*` / `hal.*` 裸机原语），通过宿主机与最小 QEMU 内核冒烟测试。

### Milestone 2：用户态全面 `.lua` 化 + 双模 Fakelua Shell/REPL + `.lua` 链接工具链
- 实现 `flrt/flrt_user.c` 与 `user_lua/lib/ulib.lua`；
- 将 `ldfake.lua`、`dumpbin.lua`、`kbuild.lua`、`/bin/flc`、`init.lua`、`login.lua`、双模 `sh.lua`（含内置 Fakelua 脚本解释器/REPL）及全部 110+ 个 `/bin/*` 用户态程序全部用 `.lua` 重写并替换 `user/*.c`；
- 在现有内核上引导全 `.lua` 用户空间，跑通全部 Shell、管道、作业控制、Coreutils 与宿主对比测试（证明 `ldfake.lua` 与原 C 版产出逐字节一致镜像）。

### Milestone 3：内核驱动层与现代内存管理子系统 `.lua` 重写
- 利用 `flc` 的 `cabi` 导出机制，将 `types.lua`、`kprintf.lua`、`uart.lua`、`vga.lua`、`kbd.lua`、`pci.lua` 及内存核心 `pmm.lua`、`vmm.lua`、`slab.lua`、`as.lua`、`memtest.lua` 全部重写为 `.lua` 并删除对应 `.c` 文件；
- 跑通宿主机 Buddy/VMA/COW/NUMA/Swap 单元测试及 QEMU SMP 1/2/4 并发 VM Shootdown、Slab Per-CPU 风暴测试。

### Milestone 4：文件系统、块设备驱动与网络协议栈 `.lua` 重写
- 用 `.lua` 重写 `virtio_blk.lua`、`ata.lua`、`ahci.lua`、`blk.lua`、`ramfs.lua`、`dirent.lua`、`ext2.lua`、`rootfs.lua`、`vfstest.lua`、`tty.lua`、`pipe.lua`、`epoll.lua`、`virtio_net.lua`、`net.lua`，移除对应 `.c` 文件；
- 跑通 Ext2 多块组/三重间接/日志崩溃恢复测试、AHCI 异步 NCQ 测试、零拷贝 Raw 网络及 TCP/UDP/DHCP 全套 QEMU 测试。

### Milestone 5：多核调度器、原生能力核心、系统调用与架构层 `.lua` 收官
- 用 `.lua` 重写 `arch.lua`、`gdt.lua`、`idt.lua`、`isr.lua`、`lapic.lua`、`ioapic.lua`、`smp.lua`、`tsc.lua`、`sched.lua`、`native.lua`、`natcap.lua`、`proc.lua`、`uproc.lua`、`syscall.lua`、`sysfile.lua`、`sysproc.lua`、`proctest.lua`、`kmain.lua`；
- **彻底清空 `types/`、`arch/*.c`、`drivers/*.c`、`mem/*.c`、`fs/*.c`、`kernel/*.c`、`user/*.c` 全部旧 C 业务源码**，完成纯血 Fakelua-OS 切换！

### Milestone 6：OS 内全栈 Fakelua 自举闭环与全量门禁验收
- 更新 `tools/m5_stage.sh` 将 `/bin/flc`、`/bin/fakecc`、全量 `/src/**/*.lua` 与 `/ref/**/*.o` 打入暂存镜像；
- 在 QEMU Guest 内由 `kbuild.lua` 驱动 `/bin/flc` 编译全部内核 `.lua` 模块，经 `/bin/fakecc` 生成 `.o` 并验证 **100% 逐字节匹配 `/ref`**，再由 `ldfake.lua` 链接 `/mnt/fakeos-new`、`dumpbin.lua` 导出、第二个 QEMU 实例引导重建镜像通过全部断言；
- 全量运行 `make test`（覆盖 SMP 1/2/4 全部套件、零旧 C 残留审计、`flc` 不动点审计与二次引导自举门禁），同步更新 `README.md` 与架构证据记录。

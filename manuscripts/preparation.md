# 第00章：RVOS启动基线

U00 从一套可以启动的 RV64 CPU OS 基线开始。运行本章程序后，QEMU 会加载固件，OpenSBI 会进入 RVOS 的 S 态入口，RVOS 随后建立内核栈、进入 C 函数并通过 SBI 串口输出检查结果。

完成本章后，继续进入 [U01：PCI 枚举与六卡 BAR](part-01-device-foundation/01-pci-enumeration.md)。

## U00前驱能力

CPU OS 基线已经包含以下部分：

- QEMU `rscvos` 虚拟机及 pflash 启动方式；
- low-level boot、设备树和 OpenSBI 固件；
- RVOS 的 RV64 S 态汇编入口；
- 内核启动栈与 C 语言入口 `os_main`；
- SBI 串口字符输出；
- `memset`、`memcpy`、字符串和格式化输出等基础函数；
- 交叉编译、固件打包、QEMU 启动和结果检查脚本。

这些内容构成后续 GPGPU OS 开发所依赖的 CPU 运行环境。若希望继续了解 CPU OS 从零构建的完整过程，可以参考 rCore、xv6 或 quard-star 等开源操作系统项目。

U00 使用的主要文件如下：

| 文件 | 作用 |
|---|---|
| `rscvos/os/arch/riscv/boot/loader/start.s` | 从 pflash 装载固件和 RVOS 镜像 |
| `rscvos/os/arch/riscv/boot/loader/boot.lds` | 定义 low-level boot 的链接布局 |
| `rscvos/os/arch/riscv/boot/dts/rscvos_sbi.dts` | 定义 OpenSBI domain 与交给 RVOS 的 S 态 DTB |
| `rscvos/os/arch/riscv/kernel/entry.S` | 设置 S 态内核栈并进入 `os_main` |
| `examples/tutorial/support/tu_main.c` | 调用 U00 固定检查并输出阶段结果 |
| `examples/tutorial/support/tu_console.c` | 通过 SBI 输出字符串和数值 |
| `examples/tutorial/development/kernel/boot.c` | 检查 RVOS 的启动参数与地址模式 |
| `examples/tutorial/tests/kernel/stage00.c` | 验收正确参数和错误参数路径 |

U00 的 `tu_boot_check` 验证 `a1=0x82200000` 且 `satp=0`（Bare）。正式 RVOS 解析 `a1` 指向的 DTB，单元程序则通过 `support/tu_contract.h` 使用固定拓扑参数。

## 启动链

U00 的执行顺序是：

```text
QEMU rscvos → pflash low-level boot（M 态） → OpenSBI（M 态） → RVOS _start（S 态） → 设置内核栈 → os_main → tu_test_stage00 → tu_boot_check → SBI 串口 PASS
```

QEMU 首先从 pflash 执行 low-level boot。启动代码将 OpenSBI、设备树和 RVOS 镜像装入约定的内存位置，然后把控制权交给 OpenSBI。OpenSBI 完成机器态初始化后，以 S 态启动 RVOS。

## RVOS的S态入口

RISC-V 将软件划分到不同的特权级。本项目使用其中三个层次：

| 特权级 | 名称 | 本项目中的职责 |
|---|---|---|
| M-mode | Machine Mode | 执行 low-level boot 和 OpenSBI，配置机器级资源并完成特权级切换 |
| S-mode | Supervisor Mode | 运行 RVOS 内核，管理页表、异常、中断、任务和 GPGPU 驱动 |
| U-mode | User Mode | 运行后续章节中的 Runtime、应用程序和模型推理程序 |

CPU 复位后首先处于 M 态。M 态拥有最高硬件权限，负责早期处理器初始化、物理内存保护（PMP）、机器级中断设置和其他 hart 的启动。OpenSBI 保留在这一层，并通过监督态二进制接口（SBI）提供串口、定时器、核间中断（IPI）和系统复位等机器级服务。

RVOS 内核运行在 S 态。S 态可以配置 `satp`、`stvec`、`sstatus` 和 `sie` 等监督态寄存器，因此能够建立 Sv39 地址空间、接收异常和中断并隔离 U 态程序。机器级操作由 OpenSBI 统一处理，RVOS 通过 `ecall` 请求相应 SBI 服务。U00 的串口函数就是通过 SBI 完成字符输出。

这种分层也确定了后续 GPGPU OS 的执行边界：内核驱动（KMD）、页表管理、IRQ 处理和任务调度位于 RVOS S 态；Runtime 与应用程序位于 U 态，通过系统调用进入内核。

### 设备树指定 S 态入口

OpenSBI 从设备树读取下一级程序的入口地址、参数和目标特权级。当前 `rscvos/os/arch/riscv/boot/dts/rscvos_sbi.dts` 为 RVOS 所在 domain 配置：

```dts
next-arg1 = <0x0 0x82200000>;
next-addr = <0x0 0x80200000>;
next-mode = <0x1>;
```

三个字段的含义是：

- `next-addr=0x80200000`：RVOS S 态入口地址；
- `next-arg1=0x82200000`：low-level boot 复制到 RAM 的 S 态设备树（DTB）地址，通过寄存器 `a1` 传给 RVOS；
- `next-mode=1`：下一级程序以 S 态运行。

构建脚本将 RVOS 的 `os.bin` 放入 pflash，low-level boot 再把它复制到 `0x80200000`。同一启动代码把 S 态设备树复制到 `0x82200000`，因此传入 `a1` 的是可供 RVOS 解析的 DTB 物理地址。OpenSBI 跳转的 `next-addr` 则指向 RVOS 镜像入口。

### OpenSBI特权态交接

OpenSBI 的 `sbi_hart_switch_mode` 根据设备树配置完成切换。核心操作可以概括为：

> **示意片段**：OpenSBI特权态交接 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
val = csr_read(CSR_MSTATUS);
val = INSERT_FIELD(val, MSTATUS_MPP, next_mode);
csr_write(CSR_MSTATUS, val);
csr_write(CSR_MEPC, next_addr);
csr_write(CSR_SATP, 0);

register unsigned long a0 asm("a0") = arg0;
register unsigned long a1 asm("a1") = arg1;
asm volatile("mret" : : "r"(a0), "r"(a1));
```

`MSTATUS.MPP` 记录 `mret` 后进入的特权级，此处写入 S 态；`MEPC` 保存返回地址，此处写入 RVOS 入口 `0x80200000`。OpenSBI 同时把 hart ID 放入 `a0`、把 `next-arg1` 放入 `a1`，并将 `satp` 初始化为 0。执行 `mret` 后，CPU 从 OpenSBI 的 M 态切换到 RVOS 的 S 态，从 `0x80200000` 开始取指。

`rscvos/os/arch/riscv/kernel/entry.S` 此时在 S 态获得控制权，`a0` 保存 hart ID，`a1` 保存当前 domain 的启动参数。它设置内核栈后直接调用：

> **示意片段**：OpenSBI特权态交接 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```asm
_start:
    la   sp, boot_stack_top
    call os_main
```

按照 RISC-V 调用约定，`os_main` 的两个参数分别接收 `a0` 和 `a1`：

```c
void os_main(unsigned long hart, unsigned long next_arg1)
```

当前 QEMU 配置从 hart 0 启动 RVOS，OpenSBI 传入的 `next_arg1` 为 `0x82200000`。U00 的 `satp` 为 0，后面的启动检查会核对这一 Bare 地址模式。

## 启动检查实现

U00 的开发文件是 `examples/tutorial/development/kernel/boot.c`。基线已经提供以下完整实现：

<!-- tu-source unit=00 path=kernel/boot.c mode=replace part=1/1 -->
```c
#include "tu_contract.h"

/* Provided in S00: the development profile has a usable CPU/SBI boot path. */
int tu_boot_check(u64 hart, u64 next_arg1)
{
    unsigned long satp;

    asm volatile("csrr %0, satp" : "=r"(satp));
    if (hart != 0 || next_arg1 != TU_BOOT_NEXT_ARG1 || satp != 0)
        return -1;
    tu_puts("TU BOOT SBI hart=");
    tu_print_dec(hart);
    tu_puts(" next_arg1=");
    tu_print_hex(next_arg1);
    tu_puts(" satp=");
    tu_print_hex(satp);
    tu_puts("\n");
    return 0;
}
```
<!-- /tu-source -->

`tu_boot_check` 完成三项检查：

1. `hart == 0`：确认当前从预定的 CPU hart 进入 RVOS。
2. `next_arg1 == TU_BOOT_NEXT_ARG1`：确认 OpenSBI 使用当前 domain 配置启动 RVOS。
3. `satp == 0`：确认 U00 仍处于 Bare 地址模式。

`TU_BOOT_NEXT_ARG1` 定义在公共头文件 `tu_contract.h` 中。检查成功后，函数通过 SBI 串口打印三个实际值并返回 0；参数不符合约定时返回 -1。

读取 `satp` 使用下面的 RISC-V CSR 指令：

```c
asm volatile("csrr %0, satp" : "=r"(satp));
```

`csrr` 将 `satp` 的当前值读入 C 变量。后续 U02 会建立 Sv39 页表；U00 只确认进入内核后的初始 CPU 状态。

## 固定检查

`examples/tutorial/tests/kernel/stage00.c` 是 U00 的固定检查程序：

```c
#include "tu_contract.h"

int tu_test_stage00(u64 hart, u64 next_arg1)
{
    if (tu_boot_check(hart, next_arg1) != 0 ||
        tu_boot_check(1, next_arg1) == 0 ||
        tu_boot_check(hart, TU_BOOT_NEXT_ARG1 + 1U) == 0)
        return -1;
    tu_puts("TU S00 CHECK boot args, bare satp, rejection paths\n");
    return 0;
}
```

这段代码依次验证：

1. QEMU 与 OpenSBI 传入的真实参数可以通过检查；
2. 错误的 hart ID 会被拒绝；
3. 错误的启动参数会被拒绝。

`tu_main.c` 接收固定检查的返回值。返回 0 时输出：

```text
TU STAGE PASS stage=00
```

返回非零时输出 `TU STAGE FAIL stage=00`，随后停止当前客体执行。

## 在 Ubuntu 24.04 上运行

首次使用仓库时安装构建依赖：

```bash
./rvosgpgpu.sh deps
```

在仓库根目录运行 U00：

```bash
make -C examples/tutorial run UNIT=00 PROFILE=development
```

命令会自动完成以下操作：

1. 编译 U00 使用的 RV64 内核源码；
2. 链接 RVOS ELF 并生成裸二进制镜像；
3. 构建 OpenSBI、设备树和 low-level boot；
4. 将各组件写入 pflash 镜像；
5. 启动 QEMU `rscvos` 虚拟机；
6. 读取串口日志并检查 U00 的通过标记。

本章无需设置 `DEVICES`。运行器按照 U00 的固定配置启动一个 CPU hart，不挂载 GPGPU PCI 设备。

## 预期输出

串口日志中应依次出现：

```text
TU BOOT SBI hart=0 next_arg1=0x0000000082200000 satp=0x0000000000000000
TU S00 CHECK boot args, bare satp, rejection paths
TU STAGE PASS stage=00
```

运行器随后输出：

```text
TU RUN PASS unit=00 profile=development devices=0 markers=1 serial=...
```

看到这四行后，说明当前源码已经完成编译，固件成功启动，RVOS 进入 S 态 C 入口，启动参数检查和串口输出均已完成。

## 运行结果解读

U00 的输出来自三个连续层次：

| 输出 | 所在位置 | 含义 |
|---|---|---|
| `TU BOOT SBI ...` | `boot.c` | RVOS 已进入 S 态并读到启动参数 |
| `TU S00 CHECK ...` | `stage00.c` | 正确参数和两条错误参数检查完成 |
| `TU STAGE PASS stage=00` | `tu_main.c` | U00 固定检查返回成功 |
| `TU RUN PASS unit=00 ...` | `run.py` | QEMU 串口标记和运行配置验收完成 |

排查问题时从最后出现的一行向下定位：只有 OpenSBI banner 时检查固件和 RVOS 入口；出现 `TU BOOT SBI` 后检查 `stage00.c`；出现 guest 的阶段标记后检查外层运行器输出。这样可以直接确定启动停在哪一层。

构建目录位于：

```text
build/tutorial-system/development/00/
```

该目录按源码指纹保存本轮 RVOS ELF、`os.bin`、pflash 镜像、构建信息和串口日志。再次修改 `boot.c` 后执行同一条 `make ... run` 命令，构建器会使用新的源码生成对应结果。

## 常见问题

### 缺少交叉编译器

若输出包含 `riscv64-unknown-elf-gcc: command not found`，重新安装仓库依赖：

```bash
./rvosgpgpu.sh deps
```

安装完成后确认工具链可用：

```bash
riscv64-unknown-elf-gcc --version
```

### 只看到 OpenSBI 输出

OpenSBI 已启动但没有出现 `TU BOOT SBI` 时，重新构建 U00 镜像：

```bash
make -C examples/tutorial build UNIT=00 PROFILE=development
make -C examples/tutorial run UNIT=00 PROFILE=development
```

### 启动阶段失败诊断

出现 `TU STAGE FAIL stage=00` 时，先看失败前的 hart、`next_arg1` 和 `satp`；它们分别帮助定位启动核、OpenSBI 传参和页表切换是否符合 U00 预期。

查看失败行之前打印的 hart、`next_arg1` 和 `satp`，然后核对：

- `examples/tutorial/development/kernel/boot.c` 是否与本章代码一致；
- `TU_BOOT_NEXT_ARG1` 是否仍由 `tu_contract.h` 提供；
- 运行命令是否选择 `UNIT=00 PROFILE=development`。

### QEMU 等待超时

确认当前没有残留的同名 QEMU 进程占用资源，再重新运行 U00。串口日志路径会显示在运行命令的输出中，可直接查看最后几行定位停止位置。

## 下一章

U00 建立了可启动的 CPU OS 基线。下一章在此基础上加入第一个 GPGPU OS 组件：扫描 PCI ECAM、识别自定义 GPGPU 设备，并记录六张虚拟卡的 BAR 资源。

继续阅读：[U01：PCI 枚举与六卡 BAR](part-01-device-foundation/01-pci-enumeration.md)。

整条路径最终在 [U55：Fast 映射缓存](part-12-integrated-system/58-fast-mapping-cache.md)、[U56：Reset 与恢复](part-12-integrated-system/59-reset-and-recovery.md)、[U57：双输入推理门禁](part-12-integrated-system/60-qwen-end-to-end.md) 和 [U58：系统交织工作负载](part-12-integrated-system/61-integrated-system-workload.md) 收口。U57/U58 的 development 只构建；真实 Qwen2-0.5B 运行是 reference 的独立门禁，不由 U00 的启动结果推导。

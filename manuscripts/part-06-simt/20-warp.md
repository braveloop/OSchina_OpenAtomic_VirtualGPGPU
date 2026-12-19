# 第20章　RV32 向量加与分支重汇合

向量加里有 32 个线程。它们执行同一份程序，读写的却是 32 组不同的地址。遇到条件分支，其中一些线程还会跳到另一段代码。执行器为每个线程单独保存寄存器和 PC，再把下一条指令相同的线程选出来一起执行。

## 1. Warp 和 lane 各自保存什么

- **lane**　代表一个线程。`gpr` 保存 32 个整数寄存器，`fpr` 保存浮点寄存器的位模式，`fcsr` 和 `fp_status` 记录浮点状态。每个 lane 都有自己的 PC。
- **Warp**　容纳 32 个 lane。`active_mask` 的第 0 位对应 lane 0。某个位为 1，说明线程仍在运行，至于本次是否执行，还要看它的 PC。
- **例子**　开始执行时各线程的 `a0` 数值相同。后来 lane 0 把 0 写入自己的 `t0`，lane 31 把 31 写入自己的 `t0`，两次写入互不影响。

[`gpgpu_core.h`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.h) · 第 82–104 行

```c
typedef struct GPGPULane {
    uint32_t gpr[GPGPU_NUM_REGS];   /* 通用寄存器 x0-x31 */
    uint32_t fpr[GPGPU_NUM_FREGS];  /* 浮点寄存器 f0-f31 */
    uint32_t pc;                     /* 程序计数器 */
    uint32_t mhartid;                /* 完整 hart ID (block|warp|lane) */
    uint32_t fcsr;                   /* fflags[4:0] | frm[7:5] */
    float_status fp_status;          /* softfloat 运行状态 */
    bool active;                     /* 是否活跃 */
} GPGPULane;

/*
 * ============================================================================
 * Warp 状态结构
 * ============================================================================
 * 一个 Warp 包含 32 个 Lane，它们锁步执行同一条指令
 */
typedef struct GPGPUWarp {
    GPGPULane lanes[GPGPU_WARP_SIZE];   /* 32 个 lane */
    uint32_t active_mask;                /* 活跃掩码，每位代表一个 lane */
    uint32_t thread_id_base;             /* 这个 warp 的起始 thread_id */
    uint32_t warp_id;                    /* warp 在 block 内的编号 */
    uint32_t block_id[3];                /* 所属 block 的 ID */
} GPGPUWarp;
```

## 2. 跟着 lane 31 算出 94

### 2.1 读参数和计算下标

`vec_add.S` 先从 `a0` 指向的参数表加载 A、B、C 的地址，再读取设备编码的 `mhartid`，取低 5 位得到 lane 编号。每个整数占 4 字节，lane 31 需要向后移动 124 字节，即 `0x7c`。

[`vec_add.S`](../../firmware/rv32/vec_add.S) · 第 6–20 行

```asm
# 读取参数
lw   a1,  0(a0)      # a1 = a_off
lw   a2,  4(a0)      # a2 = b_off
lw   a3,  8(a0)      # a3 = c_off

# 取 tid = mhartid & 0x1F
csrrs t0, mhartid, x0
andi  t0, t0, 0x1F   # t0 = lane id (0~31)

# 计算 tid * 4（每个 int32 占 4 字节）
slli  t1, t0, 2      # t1 = tid * 4

# 计算 A[tid] 的 VRAM 地址，读取
add   t2, a1, t1     # t2 = a_off + tid*4
lw    t3, 0(t2)      # t3 = A[tid]
```

旧汇编注释中的 `off` 容易让人想到显存物理偏移。当前 Linux 程序填入参数表的是 GPUVA，本条命令启用了 GPUVM，因此实际访问还要检查页表权限。

### 2.2 读 A 和 B，写入 C

假设三段数组分别从 `0x01000000`、`0x01010000` 和 `0x01020000` 开始。lane 31 在 `0x0100007c` 读到 31，在 `0x0101007c` 读到 63。加法得到 94，最后由 `sw` 写到 `0x0102007c`。

[`vec_add.S`](../../firmware/rv32/vec_add.S) · 第 22–33 行

```asm
# 计算 B[tid] 的 VRAM 地址，读取
add   t4, a2, t1     # t4 = b_off + tid*4
lw    t5, 0(t4)      # t5 = B[tid]

# 相加
add   t6, t3, t5     # t6 = A[tid] + B[tid]

# 写入 C[tid]
add   t2, a3, t1     # t2 = c_off + tid*4
sw    t6, 0(t2)      # C[tid] = t6

ebreak
```

## 3. 分支发生后，下一条指令由哪些线程执行

### 3.1 最小 PC 的选择方法

`warp_min_pc_mask` 在仍活动的线程中找到最小 PC，返回所有位于这个 PC 的线程掩码。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 566–585 行

```c
static uint32_t warp_min_pc_mask(const GPGPUWarp *warp)
{
    uint32_t min_pc = UINT32_MAX;
    uint32_t current_mask = 0;
    uint32_t remaining = warp->active_mask;

    while (remaining) {
        uint32_t lane = __builtin_ctz(remaining);
        uint32_t pc = warp->lanes[lane].pc;

        if (pc < min_pc) {
            min_pc = pc;
            current_mask = 1U << lane;
        } else if (pc == min_pc) {
            current_mask |= 1U << lane;
        }
        remaining &= remaining - 1;
    }
    return current_mask;
}
```

只看四个线程就能理解。假设 0、2 停在 `0x120`，1、3 停在 `0x124`。第一轮掩码为 `0101`，只有 0、2 执行。若这条指令顺序执行后 PC 加 4，四个线程现在都在 `0x124`，下一轮就能一起执行。

### 3.2 用真实的奇偶分支验证

在 `divergence.S` 中，`andi` 取线程编号最低位，`bnez` 让奇数线程跳到 `odd_case`。偶数线程顺着原地址往下走。

[`divergence.S`](../../firmware/rv32/divergence.S) · 第 7–27 行

```asm
    csrrs t0, mhartid, x0
    andi  t0, t0, 0x1F

    slli  t1, t0, 2

    andi  t4,t0,1
    bnez  t4,odd_case

    add   t2, a1, t1
    li t3,0xAAAA
    sw t3,0(t2)
    j after

odd_case:
    add   t2, a2, t1
    li t3,0xBBBB
    sw t3,0(t2)


after:
    ebreak
```

```text
分支之前    0xffffffff    全体参与
偶数路径    0x55555555    A 的偶数项写 0xAAAA，随后跳到 after
奇数路径    0xaaaaaaaa    B 的奇数项写 0xBBBB，随后到达 after
共同出口    0xffffffff    执行 ebreak
```

偶数路径先执行，是因为它在这段程序里的地址较低。偶数线程跳到 `after` 时，奇数线程的 PC 反而更小，执行器随即选择它们。等两组 PC 一致，掩码自动合并。

## 4. 谁负责让 PC 加 4

先看执行循环开头。没有被本轮选中的线程直接跳过。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 926–934 行

```c
for (unsigned i = 0; i < GPGPU_WARP_SIZE; i++) {
    GPGPULane *lane;
    bool pc_written = false;

    if (!(current_mask & (1U << i))) {
        continue;
    }
    lane = &warp->lanes[i];
    switch (opcode) {
```

分支和跳转自己决定下一条指令的位置。执行 `ebreak` 的线程从活动集合退出。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 962–990 行

```c
case 0x63:
    exec_branch(lane, &warp->active_mask, i, insn);
    pc_written = true;
    break;
case 0x6f:
    exec_jal(lane, insn);
    pc_written = true;
    break;
case 0x67:
    exec_jalr(lane, insn);
    pc_written = true;
    break;
case 0x73:
    if (insn == 0x00100073) {
        warp->active_mask &= ~(1U << i);
        lane->active = false;
        pc_written = true;
    } else {
        uint32_t csr = (insn >> 20) & 0xfff;
        uint32_t rd = (insn >> 7) & 0x1f;

        if (csr == CSR_MHARTID) {
            lane->gpr[rd] = lane->mhartid;
        }
    }
    break;
default:
    g_assert_not_reached();
}
```

只有选中、执行成功且没有自行改写 PC 的普通顺序指令才走下面的递增逻辑。加载另有发射路径。遇到可恢复缺页要保留重试位置，终止错误则结束这条命令，后续新任务会重新初始化槽位。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 991–1004 行

```c
            lane->gpr[0] = 0;
            if (!pc_written) {
                lane->pc += 4;
            }
        }
    }
    slot->issued++;
    cycle_slot_mask(worker, GPGPU_CYCLE_ISSUE, slot, pc, insn,
                    current_mask, worker->sim_cycle,
                    worker->sim_cycle + 1);
    worker->simt_instructions++;
    worker->lane_instructions += __builtin_popcount(current_mask);
    return 1;
}
```

在宿主机反汇编时按机器指令地址找 `bnez`、`odd_case` 和共同出口。伪指令可能展开，直接数汇编源文件行数会算错 PC。

```bash
out="$PWD/build/linux-stack"
source platform/env.sh
"${CROSS_COMPILE}objdump" -d "$out/fw/divergence.elf"
```

运行 `make qtest` 时可对照[分支和缺页测试](../../qemu-10.2.50/tests/qtest/gpgpu-test.c) 中的 `divergence-lane-mask` 和 `managed-divergence`。

### 4.1 用真实指令地址走一次奇偶分支

上面讲的是选择规则。下面用 [divergence.S](../../firmware/rv32/divergence.S) 编译出的 `divergence.elf` 逐步观察 lane 0 和 lane 1。表中 PC 都相对程序起点。假设本次访存正常，当前 Warp 的 32 个线程都在运行。

| 刚执行过的指令 | lane 0 的下一条 | lane 1 的下一条 | 接下来轮到谁 |
| --- | --- | --- | --- |
| `0x18  bnez t4,odd_case` | `0x1c` | `0x30` | 偶数线程取 `0x1c` |
| `0x28  sw t3,0(t2)` | `0x2c` | `0x30` | 偶数线程继续取跳转指令 |
| `0x2c  j after` | `0x40` | `0x30` | 奇数线程开始执行自己的分支 |
| `0x3c  sw t3,0(t2)` | `0x40` | `0x40` | 所有仍活动的线程取 `ebreak` |

**为什么奇数线程不会少执行一次加法？** 偶数线程执行 `0x1c` 的 `add` 时，lane 1 对应的掩码位是 0。它的寄存器和 PC 都保留原值。等轮到 `0x30`，lane 1 才用 B 的基址加上 4，随后在 `0x3c` 写入 `B[1]`。这段时间 lane 0 一直停在 `0x40`，并没有提前退出。

**为什么偏移之间有空档？** 表里省略了准备常量的指令。源文件中一条 `li t3,0xAAAA` 实际展开为 `0x20` 处的 `lui` 和 `0x24` 处的 `addi`。跟踪设备 PC 要按反汇编地址走。

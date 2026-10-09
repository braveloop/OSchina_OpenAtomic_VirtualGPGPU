# U33：Managed GPU 缺页与故障记录

[U31](31-managed-address-space.md) 在 GPU 页表留下无效 Managed leaf，[U32](32-managed-cpu-fault.md) 则处理 CPU 回访；U33 定义 GPU 端相反方向的入口。设备执行 `lw`、`sw` 或取指时，walker 按实际 VA、访问类型和 PTE 权限区分 Managed-invalid、普通缺失和权限故障。第一条有效故障的 Context、seqno、reset generation 与 reason 被固定为 KMD snapshot，供 [U34](34-warp-fault-resume.md) 后续核对恢复身份。

本章完成的是“识别并上报”，还不恢复 Warp。运行结束后可以观察到：

- 无效 Managed leaf 返回 `TU_VM_REASON_MANAGED`；
- 有效 leaf 权限不足返回 `TU_VM_REASON_PERMISSION`；
- fault record 同时保存 GPUVA、context、访问类型和命令 seqno；
- 故障命令不会推进 `completed_seqno`；
- 只有拥有该 context 的 Task 可以读取并解释记录；
- 单卡与六卡都执行同一组权限故障和 Managed 故障。

## 1. 本章增量

本章新增三个直接关联的部分：

1. `TuGpuFaultInfo`：KMD 使用的稳定故障快照；
2. `tu_gpu_vm_fault_query()`：从目标设备的 MMIO 寄存器读取并校验快照；
3. `managed_fault.S` 与 `u33.c`：执行真实 RV32 load，验证两种页表失败原因。

累计程序仍保留 U00–U32 的全部机制。本章只增加故障查询接口和固定验证，不改变 U32 的 CPU page fault 路径。

## 2. 故障原因分类

GPUVA 翻译失败并不都表示“把数据搬进显存即可”。下列三种情况需要不同处理：

| 原因 | 页表状态 | KMD 动作 |
|---|---|---|
| `MISSING` | L1/L2 不存在 | 作为普通非法地址处理 |
| `PERMISSION` | leaf 有效但 R/W/X 不满足 | 返回访问权限错误 |
| `MANAGED` | leaf 无效但带 Managed 标志 | 后续章节可以启动 RAM→VRAM 迁移 |

若把权限错误误判为 Managed miss，KMD 会为本不应访问的地址发布映射。若把 Managed miss 当成普通非法地址，统一虚拟地址就无法触发迁移。因此 reason 是恢复策略的输入，而不只是诊断文本。

U33 使用以下固定编码：

> **示意片段**：列出 GPU fault 的缺页、权限与代际原因编码。

```c
#define TU_VM_REASON_MISSING     1U
#define TU_VM_REASON_PERMISSION  2U
#define TU_VM_REASON_BAD_PTE     3U
#define TU_VM_REASON_RANGE       4U
#define TU_VM_REASON_MANAGED     5U
```

## 3. RV32故障快照

本章的实际数据流为：

```text
RV32 lw → GPU TLB miss → 两级页表 walker → reason/VA/access/context
        → worker 失败 → Command Processor 锁存首个 fault
        → ERROR IRQ → RVOS KMD 读取一致的 MMIO 快照
```

故障记录跨越三条边界：

- RV32 SIMT 解释器确定访问类型和故障地址；
- QEMU 设备模型把 worker 局部故障提升为设备故障；
- RVOS KMD 验证 context 所有权后读取记录。

这三层不能只传一个布尔值。缺少地址、访问类型或 context，KMD 都无法安全决定是否迁移。

## 4. Managed leaf 的判定

GPU 两级页表 walker 先读取 L1，再定位 L2 leaf。L2 的 `VALID` 为零时，不立即统一返回 `MISSING`，而是检查高位的 Managed 标志：

> **示意片段**：说明 GPU walker 按 managed leaf 标志区分可恢复 fault 与普通缺页。

```c
if (!(l2 & TU_VM_PTE_VALID)) {
#if TU_STAGE >= 18
    *reason = (l2 & TU_VM_PTE_MANAGED) ? TU_VM_REASON_MANAGED :
                                          TU_VM_REASON_MISSING;
#else
    *reason = TU_VM_REASON_MISSING;
#endif
    return false;
}
```

Managed leaf 在 CPU 持有数据时保存 VRAM 后备区偏移，但不允许 GPU 访问：

```text
VALID=0  MANAGED=1  physical=<VRAM backing offset>
```

只有 `VALID=1` 的 leaf 才进入 R/W/X 权限判断。因此 Managed reason 与 permission reason 不会混淆。

## 5. 第一故障记录

同一 dispatch 可能有多个 lane 或多个 resident Warp 同时遇到错误。设备记录采用 first-fault 规则：第一条有效记录成为本次命令的诊断依据，后续错误不能覆盖它。

设备侧的记录函数为：

```c
static void tu_vm_record_fault(TuVmFault *fault, uint32_t context,
                               uint64_t va, uint32_t access,
                               uint32_t reason, bool observe)
{
    if (observe && fault && !fault->valid) {
        fault->valid = true;
        fault->va = (uint32_t)va;
        fault->context = context;
        fault->access = access;
        fault->reason = reason;
    }
}
```

`observe=false` 用于候选取指等不会提交的探测，不得污染正式 fault record。已经锁存 `valid=true` 后，其他 lane 不能替换地址和 reason。

## 6. KMD 故障快照

`gpu_vm.h` 定义 KMD 可使用的完整记录：

```c
typedef struct TuGpuFaultInfo {
    u64 seqno;
    u64 completed_seqno;
    u32 address;
    u32 context;
    u32 access;
    u32 reason;
    u32 error;
    u32 reset_generation;
} TuGpuFaultInfo;

int tu_gpu_vm_fault_query(TuTask *owner, u64 context_handle,
                          TuGpuFaultInfo *info);
```

各字段的用途如下：

| 字段 | 用途 |
|---|---|
| `seqno` | 标识触发故障的命令 |
| `completed_seqno` | 证明故障命令没有被错误退休 |
| `address` | 发生访问的 GPUVA |
| `context` | 设备页表 context slot |
| `access` | R、W 或 X |
| `reason` | missing、permission、bad PTE、range 或 Managed |
| `error` | 命令级错误位 |
| `reset_generation` | 判断记录是否属于当前设备代际 |

只返回 `address` 和 `reason` 不够。Reset 后同一个 seqno 低位可能再次出现，必须把设备 generation 一并纳入判断。

## 7. 稳定读取 64 位寄存器

RVOS 运行在 RV64，但设备的 MMIO 窗口以两个 32 位寄存器公开 seqno。读取时使用 high-low-high：

```c
static u64 tu_vm_reg64(volatile u32 *regs, u32 low, u32 high)
{
    u32 first;
    u32 last;
    u32 value;

    do {
        first = regs[high / sizeof(u32)];
        value = regs[low / sizeof(u32)];
        last = regs[high / sizeof(u32)];
    } while (first != last);
    return ((u64)last << 32) | value;
}
```

若高 32 位在读取低 32 位期间变化，就重新读取。这样不会把两个不同瞬间拼成一个虚假 seqno。

## 8. 查询接口的所有权检查

查询开始时先通过 handle 获取 context 引用：

> **示意片段**：说明 fault 查询只向拥有该 Context 的 Task 返回快照。

```c
if (!info)
    return TU_UAPI_INVALID;
status = tu_context_acquire(owner, context_handle, &context);
if (status != TU_UAPI_OK)
    return status;
regs = tu_vm_regs(tu_context_device(context));
```

这一步同时完成：

- handle generation 检查；
- Task owner 检查；
- device generation 检查；
- context 生命周期引用。

因此另一个 Task 即使知道数值 handle，也不能读取该 context 的故障记录。

## 9. 一次性读取设备状态

获得 context 后，KMD 执行 acquire barrier，再复制全部相关寄存器：

```c
mmio_acquire();
*info = (TuGpuFaultInfo) {
    .seqno = tu_vm_reg64(regs, GPGPU_REG_FAULT_SEQ_LO,
                         GPGPU_REG_FAULT_SEQ_HI),
    .completed_seqno = tu_vm_reg64(regs,
                                   GPGPU_REG_COMPLETED_SEQ_LO,
                                   GPGPU_REG_COMPLETED_SEQ_HI),
    .address = regs[TU_REG_VM_FAULT_VA / sizeof(u32)],
    .context = regs[TU_REG_VM_FAULT_CONTEXT / sizeof(u32)],
    .access = regs[TU_REG_VM_FAULT_ACCESS / sizeof(u32)],
    .reason = regs[TU_REG_VM_FAULT_REASON / sizeof(u32)],
    .error = regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)],
    .reset_generation =
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)],
};
```

`mmio_acquire()` 保证设备在发布 ERROR/IRQ 之前写入的 fault payload 对 KMD 可见。

## 10. 快照合法性检查

读取完成后还要验证内容：

```c
status = TU_UAPI_OK;
if (!(info->error & GPGPU_ERR_PAGE_FAULT) || !info->seqno)
    status = TU_UAPI_NOT_READY;
else if (info->context != tu_context_slot(context) ||
         !info->access ||
         info->access & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W |
                          TU_VM_ACCESS_X) ||
         info->reason < TU_VM_REASON_MISSING ||
         info->reason > TU_VM_REASON_MANAGED)
    status = TU_UAPI_EXECUTION;
```

返回值区分三类结果：

- `TU_UAPI_OK`：记录完整且属于目标 context；
- `TU_UAPI_NOT_READY`：设备当前没有 page fault；
- `TU_UAPI_EXECUTION`：设备宣称有 fault，但 payload 自相矛盾。

context 引用在所有路径末尾通过 `tu_context_put()` 释放。

## 11. 触发真实 GPU load

固定 RV32 程序只做一次间接 load：

```asm
    .option norvc
    .option norelax
    .section .text
    .globl _start
_start:
    lw      t0, 0(a0)
    lw      t1, 0(t0)
    ebreak
```

参数页的第一个 word 保存目标 GPUVA。第一次 `lw` 读取正常映射的参数页，第二次 `lw` 访问待验证 leaf。这样 fault VA 必须是目标地址，而不是参数页地址。

## 12. 两种目标页表状态

固定程序为 code、args 和 target 分别创建 BO、GPUVA reservation 与 mapping：

> **示意片段**：说明固定程序分别验证缺页与禁止访问两种 GPU 页表目标状态。

```c
u32 permissions = object == U33_CODE ? TU_VM_ACCESS_X :
                  object == U33_ARGS ? TU_VM_ACCESS_R :
                  target_permissions;

status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                       fixture->va[object], fixture->bo[object],
                       0, 1ULL << TU_VM_PAGE_SHIFT, permissions);
```

权限用例把 target 映射为 W-only，RV32 `lw` 因缺少 R 权限得到 `PERMISSION`。

Managed 用例先创建 R mapping，再改为无效 Managed leaf：

```c
status = tu_gpu_vm_managed_set_gpu(&fixture->owner,
                                   fixture->context,
                                   fixture->va[U33_TARGET],
                                   1ULL << TU_VM_PAGE_SHIFT,
                                   false);
```

两个用例执行完全相同的 RV32 指令，仅 leaf 状态不同，因此可以直接证明 reason 来自页表语义。

## 13. 提交前检查

在 dispatch 之前查询一次 fault record：

> **示意片段**：说明提交前拒绝未就绪映射并保持 fault 快照未发布。

```c
if (tu_gpu_vm_fault_query(&fixture.owner, fixture.context, &info) !=
    TU_UAPI_NOT_READY)
    return -1;
```

这一步确认 Reset 已清除旧记录，避免把上一轮 fault 当作本轮结果。

随后记录当前退休边界并提交：

> **示意片段**：说明提交前拒绝未就绪映射并保持 fault 快照未发布。

```c
completed_before = tu_unit_read64(ring,
                                  GPGPU_REG_COMPLETED_SEQ_LO,
                                  GPGPU_REG_COMPLETED_SEQ_HI);
status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                          fixture.va[U33_CODE],
                          fixture.va[U33_ARGS],
                          1U, 32U, 0U, &seqno);
```

## 14. 故障后的核心断言

`tu_ring_wait()` 必须失败，之后再读取结构化快照：

> **示意片段**：展示 fault 快照查询返回首个故障的设备、地址和原因。

```c
status = tu_gpu_vm_fault_query(&fixture.owner, fixture.context, &info);
if (status != TU_UAPI_OK ||
    info.seqno != seqno ||
    info.completed_seqno != completed_before ||
    info.address != (u32)fixture.va[U33_TARGET] ||
    info.access != TU_VM_ACCESS_R ||
    info.reason != reason ||
    info.error != (GPGPU_ERR_KERNEL_FAULT | GPGPU_ERR_PAGE_FAULT) ||
    info.reset_generation != ring->generation)
    return -1;
```

`completed_seqno == completed_before` 是关键断言。只看到错误位并不能证明退休逻辑正确；若故障命令仍推进完成边界，后续 Fence 可能把失败任务报告为成功。

## 15. 六卡隔离

入口对所有已枚举设备执行相同矩阵：

```c
int tu_test_unit33(void)
{
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (run_fault(card, TU_VM_REASON_PERMISSION) != 0 ||
            run_fault(card, TU_VM_REASON_MANAGED) != 0)
            return -1;
    }
    return 0;
}
```

六卡配置会产生 12 次真实 fault dispatch。每次记录都必须来自当前卡的 BAR0、当前 context slot 和当前 reset generation。

## 16. Reset 与清理顺序

设备处于 faulted 状态时不能继续接受普通命令。固定程序先重新初始化该卡的 ring，再释放 GPUVM、GPUVA、BO 和 context：

> **示意片段**：示意 Ring 初始化如何清除旧 fault 状态并建立新代际。

```c
tu_ring_init(ring, ring->card, TU_RING_OFFSET, TU_RING_ENTRIES);
tu_gpu_vm_drop_owner(&fixture.owner);
tu_gpuva_drop_owner(&fixture.owner);
tu_bo_drop_owner(&fixture.owner);
tu_context_destroy(&fixture.owner, fixture.context);
```

Reset 清除设备的 sticky error、fault seqno 和 fault payload。旧 context 的页表对象由 KMD 按 owner 清理，不会复用于下一轮用例。

## 17. 实现顺序

按以下顺序补齐 `development/`：

1. 在 `kernel/gpu_vm.h` 定义 `TuGpuFaultInfo`；
2. 在 `kernel/gpu_vm.c` 实现 high-low-high 读取；
3. 通过 `tu_context_acquire()` 验证 owner 与 generation；
4. 从对应 device BAR0 读取 fault、completed、VM payload；
5. 检查 page-fault bit、context slot、access 和 reason；
6. 保证每条返回路径都释放 context 引用；
7. 编译 U33 development 程序；
8. 先运行单卡，再运行六卡。

不要在固定程序中直接伪造 `TuGpuFaultInfo`。记录必须由 RV32 load、GPU walker、worker 和 Command Processor 的真实路径产生。

## 18. 构建与运行

在仓库根目录执行：

```bash
make -C examples/tutorial run UNIT=33 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=33 PROFILE=development DEVICES=6
```

完成后应看到：

```text
TU UNIT PASS unit=33
TU RUN PASS unit=33 profile=development devices=1 markers=34
TU RUN PASS unit=33 profile=development devices=6 markers=34
```

`markers=34` 表示 U00–U33 的累计 PASS 都已出现。

## 19. 常见错误

### 19.1 故障原因误报

若所有 fault 都返回 `MISSING`，检查 invalid L2 leaf 是否保留 `TU_VM_PTE_MANAGED`，以及 walker 是否在检查 `VALID` 失败后再区分 Managed 标志。

### 19.2 fault VA 指向参数页

说明 args mapping 或 args 内容错误。第一条 `lw` 必须成功，第二条 `lw` 才应触发目标故障。

### 19.3 完成序号推进

检查 worker failure 是否错误进入成功退休分支，以及 Command Processor 是否在 fault 后发布完成 fence。

### 19.4 六卡读取同一条记录

检查 `tu_context_device(context)` 是否用于选择 BAR0，不能使用固定的 device 0。

### 19.5 复位后旧故障

检查设备 Reset 是否清除 `vm_fault`、`fault_seq` 和 error status，并确认查询中的 generation 来自同一设备。

## 20. 本章完成标准

U33 完成时应同时满足：

- RV32 程序真实执行目标 `lw`；
- permission 与 Managed 返回不同 reason；
- fault record 的 VA、context、access、seqno 全部正确；
- 失败命令不推进 completed seqno；
- 外部 Task 无法读取目标 context 的记录；
- Reset 后可以建立下一轮独立 fault；
- 单卡和六卡累计程序均通过。

下一章 U34 将在 `MANAGED` reason 基础上保存可恢复 Warp 状态，完成迁移后通过 `RESUME` 重试故障指令。

## 参考资料

- [Linux kernel HMM documentation](https://docs.kernel.org/mm/hmm.html)
- [RISC-V privileged architecture: supervisor trap registers](https://docs.riscv.org/reference/isa/priv/supervisor.html)
- [QEMU memory ordering documentation](https://www.qemu.org/docs/master/devel/loads-stores.html)

## 设备判因与终态

一条 fault record 的关键语义是“为何不可继续”，而不是只记录一个异常地址。设备 walker 对取指、读、写分别要求 X/R/W；Managed-invalid leaf 只对读写进入可恢复类别。权限错误、越界、破损页表及 NX 仍须终止本次 Dispatch，U34 的恢复路径也依赖这一判因合同。以下是当前 walker 的完整实现，便于核对所有提前返回路径都带上 Context 与访问类型。

### VM页表步进

`reference/device/tu_vm.c` 的完整 VM walker 在当前 Context 内逐级解析页表；无效 leaf 带 Managed 标记时留下可判别的故障记录。

```c
#include "qemu/osdep.h"
#include "qemu/bswap.h"

#include "../../../shared/gpgpu_abi.h"
#include "tu_vm.h"

#define TU_VM_PAGE_SIZE (1ULL << TU_VM_PAGE_SHIFT)
#define TU_VM_PTE_PERMISSIONS (TU_VM_PTE_R | TU_VM_PTE_W | TU_VM_PTE_X)

static uint32_t tu_vm_required_pte(uint32_t access)
{
    uint32_t required = 0;

    if (access & TU_VM_ACCESS_R)
        required |= TU_VM_PTE_R;
    if (access & TU_VM_ACCESS_W)
        required |= TU_VM_PTE_W;
    if (access & TU_VM_ACCESS_X)
        required |= TU_VM_PTE_X;
    return required;
}

static void tu_vm_record_fault(TuVmFault *fault, uint32_t context,
                               uint64_t va, uint32_t access,
                               uint32_t reason, bool observe)
{
    if (observe && fault && !fault->valid) {
        fault->valid = true;
        fault->va = (uint32_t)va;
        fault->context = context;
        fault->access = access;
        fault->reason = reason;
    }
}

static bool tu_vm_region(uint64_t offset, uint64_t bytes, uint64_t size)
{
    return offset <= size && bytes <= size - offset;
}

bool tu_vm_capture(const TuVmConfig configs[TU_VM_MAX_CONTEXTS],
                   uint32_t flags, uint64_t vram_size,
                   TuVmSnapshot *out_snapshot, TuVmFault *fault)
{
    TuVmSnapshot candidate = { 0 };
    uint32_t context;
    const TuVmConfig *config;

```

walker 在 `TU_VM_MAX_CONTEXTS` 范围内解析当前 Context，找不到有效身份时直接给出故障而不读取别的 Context 页表。真实 fault record 固定 VA、访问类型、reason、seqno 和 reset generation，KMD Query 只能返回这一轮的首个有效快照。

```c
    if (!out_snapshot)
        return false;
    if (flags == 0) {
        *out_snapshot = candidate;
        return true;
    }
    context = flags & 0xffU;
    if (!(flags & GPGPU_CMD_FLAG_VM) ||
        (flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
        context >= TU_VM_MAX_CONTEXTS) {
        tu_vm_record_fault(fault, context, 0, 0, TU_VM_REASON_RANGE, true);
        return false;
    }
    config = &configs[context];
    if (!config->enabled || !config->generation ||
        (config->root & (TU_VM_TABLE_ALIGN - 1U)) ||
        !tu_vm_region(config->root, TU_VM_TABLE_ALIGN, vram_size)) {
        tu_vm_record_fault(fault, context, 0, 0, TU_VM_REASON_BAD_PTE, true);
        return false;
    }
    candidate.root = config->root;
    candidate.context = context;
    candidate.generation = config->generation;
    candidate.translated = true;
    *out_snapshot = candidate;
    return true;
}

static bool tu_vm_walk(const TuVmRun *run, uint32_t va,
                       uint64_t *physical_page, uint32_t *permissions,
                       uint32_t *reason)
{
    const uint64_t l1_at = run->snapshot->root +
                           ((uint64_t)(va >> 24) * sizeof(uint64_t));
    uint64_t l1, l2_base, l2_at, l2, page;

```

`tu_vm_walk` 返回本次访问的 PTE 或明确 fault reason，`tu_vm_region` 随后核对目标 VA 是否属于当前 Context 的有效区域。若取指或读写产生真实页故障，命令保持失败终态，completed fence 不前进。

```c
    if (!tu_vm_region(run->snapshot->root, TU_VM_TABLE_ALIGN,
                      run->vram_size) ||
        !tu_vm_region(l1_at, sizeof(uint64_t), run->vram_size)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
#if TU_STAGE >= 17
    if (!tu_memory_load64(run->memory, l1_at, &l1)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
#else
    l1 = ldq_le_p(run->vram + l1_at);
#endif
    if (!(l1 & TU_VM_PTE_VALID)) {
        *reason = TU_VM_REASON_MISSING;
        return false;
    }
    if ((l1 & ~(TU_VM_L1_OFFSET_MASK | TU_VM_PTE_VALID)) ||
        (l1 & TU_VM_PTE_LEAF)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    l2_base = l1 & TU_VM_L1_OFFSET_MASK;
    l2_at = l2_base + (((uint64_t)va >> TU_VM_PAGE_SHIFT) &
                        (TU_VM_TABLE_ENTRIES - 1U)) * sizeof(uint64_t);
    if ((l2_base & (TU_VM_TABLE_ALIGN - 1U)) ||
        !tu_vm_region(l2_base, TU_VM_TABLE_ALIGN, run->vram_size) ||
        !tu_vm_region(l2_at, sizeof(uint64_t), run->vram_size)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
#if TU_STAGE >= 17
    if (!tu_memory_load64(run->memory, l2_at, &l2)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
#else
    l2 = ldq_le_p(run->vram + l2_at);
#endif
    if (!(l2 & TU_VM_PTE_VALID)) {
#if TU_STAGE >= 18
        *reason = (l2 & TU_VM_PTE_MANAGED) ? TU_VM_REASON_MANAGED :
                                                  TU_VM_REASON_MISSING;
#else
        *reason = TU_VM_REASON_MISSING;
#endif
        return false;
    }
```

`TU_VM_REASON_MISSING` 是当前片段的收束点，后续 `TU_VM_PTE_LEAF` 仍共享本次调用的对象。Managed-invalid 与普通缺页的判因必须分开。只有满足后续条件才能发布完成状态。

```c
    if (!(l2 & TU_VM_PTE_LEAF) ||
        (l2 & ~(TU_VM_L2_OFFSET_MASK | TU_VM_PTE_VALID |
                TU_VM_PTE_PERMISSIONS | TU_VM_PTE_LEAF))) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
    page = l2 & TU_VM_L2_OFFSET_MASK;
    if (!tu_vm_region(page, TU_VM_PAGE_SIZE, run->vram_size)) {
        *reason = TU_VM_REASON_RANGE;
        return false;
    }
    *physical_page = page;
    *permissions = l2 & TU_VM_PTE_PERMISSIONS;
    return true;
}

bool tu_vm_translate(const TuVmRun *run, uint64_t va, uint32_t bytes,
                     uint32_t access, bool observe, uint64_t *out_physical)
{
    const TuVmSnapshot *snapshot;
    uint32_t vpn, permissions, required, reason = TU_VM_REASON_RANGE;
    uint64_t page, physical;
    TuVmTlbEntry *entry = NULL;
    bool hit = false;

```

`TU_VM_REASON_RANGE` 与权限、Managed-invalid 原因在 walker 里分别产生，`TU_VM_ACCESS_R` 表示实际读取而非请求表面字段。寄存器快照只记录故障终态，不意味着数据已复制或 Warp 已恢复；持有的 Context/BO 引用须按错误路径归还。

```c
    if (!run || !run->snapshot || !run->vram || !out_physical)
        return false;
    snapshot = run->snapshot;
    if (!bytes || !access ||
        (access & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W | TU_VM_ACCESS_X))) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_RANGE,
                           observe && snapshot->translated);
        return false;
    }
    if (!snapshot->translated) {
        if (!tu_vm_region(va, bytes, run->vram_size)) {
            return false;
        }
        *out_physical = va;
        return true;
    }
    if (va < TU_VM_PAGE_SIZE || va > UINT32_MAX ||
        bytes > TU_VM_PAGE_SIZE -
                                (va & (TU_VM_PAGE_SIZE - 1U))) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_RANGE, observe);
        return false;
    }
    vpn = va >> TU_VM_PAGE_SHIFT;
    if (run->tlb) {
        entry = &run->tlb->entries[vpn & (TU_VM_TLB_ENTRIES - 1U)];
        hit = entry->valid && entry->context == snapshot->context &&
              entry->generation == snapshot->generation &&
              entry->vpn == vpn;
    }
    if (hit) {
        page = entry->physical_page;
        permissions = entry->permissions;
    } else if (!tu_vm_walk(run, (uint32_t)va, &page, &permissions,
                           &reason)) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           reason, observe);
        return false;
    }
    required = tu_vm_required_pte(access);
    if ((permissions & required) != required) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_PERMISSION, observe);
        return false;
    }
    physical = page + (va & (TU_VM_PAGE_SIZE - 1U));
    if (!tu_vm_region(physical, bytes, run->vram_size)) {
        tu_vm_record_fault(run->fault, snapshot->context, va, access,
                           TU_VM_REASON_RANGE, observe);
        return false;
    }
    if (observe) {
        if (run->counts) {
            uint32_t *counter = hit ? &run->counts->hits :
                                      &run->counts->misses;

```

`tu_vm_tlb_clear` 在映射换代后清除旧翻译，下一次访问才能重新从同 Context 的 PTE 判定 reason。fault record 保留访问 VA、权限与来源 seqno；若只是缓存命中旧 PTE，就不能把结果当作新映射的故障证据。

```c
            if (*counter != UINT32_MAX)
                ++*counter;
        }
        if (!hit && entry) {
            *entry = (TuVmTlbEntry) {
                .context = snapshot->context,
                .generation = snapshot->generation,
                .vpn = vpn,
                .permissions = permissions,
                .physical_page = page,
                .valid = true,
            };
        }
    }
    *out_physical = physical;
    return true;
}

void tu_vm_tlb_clear(TuVmTlb *tlb)
{
    if (tlb)
        memset(tlb, 0, sizeof(*tlb));
}

void tu_vm_tlb_invalidate(TuVmTlb *tlb, uint32_t context,
                          uint32_t first_vpn, uint32_t pages, bool all)
{
    if (!tlb)
        return;
    for (uint32_t i = 0; i < TU_VM_TLB_ENTRIES; ++i) {
        TuVmTlbEntry *entry = &tlb->entries[i];

        if (entry->valid && entry->context == context &&
            (all || (entry->vpn >= first_vpn &&
                     (uint64_t)entry->vpn - first_vpn < pages)))
            entry->valid = false;
    }
}
```

Walker 的页表代际和 context 来自提交时捕获的 `TuVmRun`，不是在故障后重新读取一个可能已切换的默认 Context。它把 managed-invalid backing 保留在无效 leaf 中，但永不在没有 fault token 的普通 VM 查询里擅自设置 VALID。`TU_VM_REASON_MANAGED` 与 `PERMISSION` 的分流是后续软件一致性安全边界。

### 派发终态传播

`reference/device/tu_device.c` 的 Dispatch 终态传播在 U33 遇 Managed fault 时固定 fault seqno 并停止命令，不提前推进成功完成序号。

> **示意片段**：说明 reset generation 改变后旧 fault/trace 快照的失效条件。

```c
            if (card->copy_trace.reset_generation ==
                    card->reset_generation &&
                card->copy_trace.status == TU_ENGINE_TRACE_DONE &&
                compute_trace.status == TU_ENGINE_TRACE_DONE &&
                card->copy_trace.global_seq > 0 &&
                card->copy_trace.global_seq >
                    compute_trace.global_seq &&
                compute_trace.begin_ns < card->copy_trace.end_ns &&
                card->copy_trace.begin_ns < compute_trace.end_ns &&
                card->copy_trace.end_ns < compute_trace.end_ns &&
                card->overlap_count != UINT32_MAX)
                ++card->overlap_count;
            card->engine_done[TU_ENGINE_COMPUTE] = entry->engine_seq;
            card->simt_stats = stats;
            card->vm_counts = vm_counts;
            if (vm_fault.valid)
                card->vm_fault = vm_fault;
            card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
            tu_window_retire_prefix(card);
        } else if (!card->ring_faulted) {
            if (vm_fault.valid)
                card->vm_fault = vm_fault;
            tu_fault(card, GPGPU_ERR_KERNEL_FAULT |
                           (vm_fault.valid ? GPGPU_ERR_PAGE_FAULT : 0),
                     entry->command.seqno);
        }
    }
    if (!card->ring_faulted)
        qemu_bh_schedule(card->ring_bh);
    return;
#endif
    /* Another asynchronous MMIO error may have faulted the ring while the
     * workers ran. Its first fault remains authoritative; no late success. */
    if (card->ring_faulted)
        return;
    card->simt_stats = stats;
#if TU_STAGE >= 14
    card->vm_counts = vm_counts;
    if (vm_fault.valid)
        card->vm_fault = vm_fault;
#endif
    if (faulted) {
        tu_fault(card, GPGPU_ERR_KERNEL_FAULT
#if TU_STAGE >= 14
                  | (vm_fault.valid ? GPGPU_ERR_PAGE_FAULT : 0)
#endif
                  , card->inflight_seq);
        return;
    }
    card->irq_status |= GPGPU_IRQ_KERNEL_DONE;
    card->last_seq = card->inflight_seq;
```

U33 level18 没有 replay mailbox，因此 Managed fault 与普通错误一样停止命令并保持 fault seqno，不能推进 `completed_seqno`。U34 level19 将可恢复的读写交给 WAITING mailbox；同一个 U33 固定测试在该级别改为断言 WAITING 后显式 ABORT 清理，依然不把该命令当作成功完成。权限/invalid/NX 在两个级别都保持致命。

### 固定故障程序

`tests/units/u33.c` 的完整固定故障程序先让首条 `lw` 成功，再让第二条访问触发目标 fault，并核对失败终态没有发布成功 fence。

```c
#include "gpu_vm.h"
#include "tu_contract.h"
#include "tu_test_support.h"

extern const u8 tu_gpu_managed_fault_start[];
extern const u8 tu_gpu_managed_fault_end[];

enum {
    U33_CODE,
    U33_ARGS,
    U33_TARGET,
    U33_OBJECTS,
};

typedef struct TuU33Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 context;
    u64 bo[U33_OBJECTS];
    u64 va[U33_OBJECTS];
    u32 card;
} TuU33Fixture;

static int fail(const char *phase, u32 card, u32 reason, int status)
{
    tu_puts("TU U33 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/reason/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_dec(reason);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int copy_to_bo(TuU33Fixture *fixture, u32 object,
                      const void *source, u32 bytes)
{
    TuBoTransfer transfer = {0};
    const u8 *input = source;
    int status;

```

命令遇到真实页故障时先固定访问类型、Context 和故障地址，再让完成路径报告失败。`TU_DMA_PAGE_BYTES` 只约束相关搬运描述符上限；本章没有服务故障的 DMA，故成功 fence 不会因记录已生成而提前发布。

```c
    if (!source || object >= U33_OBJECTS || !bytes ||
        bytes > TU_DMA_PAGE_BYTES)
        return TU_UAPI_INVALID;
    for (u32 index = 0; index < bytes; ++index)
        ((u8 *)fixture->bounce.cpu_addr)[index] = input[index];
    status = tu_bo_transfer_begin(&fixture->owner, fixture->context,
                                  fixture->bo[object], 0,
                                  fixture->bounce.phys_addr, bytes,
                                  false, &transfer);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_transfer_wait(&transfer);
    if (transfer.quiet)
        tu_bo_transfer_end(&transfer);
    return status;
}

static int cleanup(TuU33Fixture *fixture)
{
    int result = 0;

    if (tu_gpu_vm_drop_owner(&fixture->owner) != TU_UAPI_OK)
        result = -1;
    if (tu_gpuva_drop_owner(&fixture->owner) != TU_UAPI_OK)
        result = -1;
    if (tu_bo_drop_owner(&fixture->owner) != TU_UAPI_OK)
        result = -1;
    if (fixture->context &&
        tu_context_destroy(&fixture->owner, fixture->context) !=
            TU_UAPI_OK)
        result = -1;
    if (result == 0 && fixture->bounce.cpu_addr)
        dma_free_pages(&fixture->bounce);
    return result;
}

static int setup(TuU33Fixture *fixture, u32 card, u32 reason)
{
    static const u64 address[U33_OBJECTS] = {
        0x10000ULL,
        0x20000ULL,
        0x30000ULL,
    };
    u32 target_permissions = reason == TU_VM_REASON_PERMISSION ?
                             TU_VM_ACCESS_W : TU_VM_ACCESS_R;
    int status;

```

`TU_VM_ACCESS_R` 对应读故障，Managed-invalid、普通缺失与权限拒绝仍按 PTE 位和 Context 身份分别归因。`tu_context_create` 新建对象必须使用新代际，不能复用旧 fault snapshot；旧命令的完成状态保持原失败结果。

```c
    fixture->card = card;
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x3300U + card * 4U + reason;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = 0x33f0U + card;
    status = tu_context_create(&fixture->owner, card, &fixture->context);
    if (status != TU_UAPI_OK)
        return status;
    if (dma_alloc_pages(0, &fixture->bounce) != 0)
        return TU_UAPI_NO_MEMORY;
    for (u32 object = 0; object < U33_OBJECTS; ++object) {
        u32 permissions = object == U33_CODE ? TU_VM_ACCESS_X :
                          object == U33_ARGS ? TU_VM_ACCESS_R :
                          target_permissions;

        status = tu_bo_create(&fixture->owner, fixture->context,
                              1ULL << TU_VM_PAGE_SHIFT,
                              &fixture->bo[object]);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_gpuva_reserve(&fixture->owner, fixture->context,
                                  address[object],
                                  1ULL << TU_VM_PAGE_SHIFT,
                                  &fixture->va[object]);
        if (status != TU_UAPI_OK || fixture->va[object] != address[object])
            return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
        status = tu_gpu_vm_map(&fixture->owner, fixture->context,
                               fixture->va[object], fixture->bo[object],
                               0, 1ULL << TU_VM_PAGE_SHIFT, permissions);
        if (status != TU_UAPI_OK)
            return status;
    }
    if (reason == TU_VM_REASON_MANAGED) {
        status = tu_gpu_vm_managed_set_gpu(&fixture->owner,
                                           fixture->context,
                                           fixture->va[U33_TARGET],
                                           1ULL << TU_VM_PAGE_SHIFT,
                                           false);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}

```

`tu_gpu_managed_fault_end` 消费本次 snapshot 后应保持故障命令未成功退休，错误 token 无法开启恢复。Query 可让 KMD 观察首个 fault 的 VA、access 和 reason，但不搬运数据；只有后续 U34 正确 token 的 RESUME 才继续该 Warp。

```c
static int run_fault(u32 card, u32 reason)
{
    TuU33Fixture fixture = {0};
    TuGpuFaultInfo info = {0};
    const u32 code_bytes = (u32)(tu_gpu_managed_fault_end -
                                 tu_gpu_managed_fault_start);
    u32 argument;
    u64 completed_before;
    u64 seqno = 0;
    TuRing *ring;
    int status;
    int result = -1;

    status = setup(&fixture, card, reason);
    if (status != TU_UAPI_OK) {
        fail("setup", card, reason, status);
        goto done;
    }
    ring = tu_bo_device_ring(card);
    if (!ring || !code_bytes || code_bytes > TU_DMA_PAGE_BYTES ||
        (code_bytes & 3U)) {
        fail("code", card, reason, -1);
        goto done;
    }
    argument = (u32)fixture.va[U33_TARGET];
    if (copy_to_bo(&fixture, U33_CODE,
                   tu_gpu_managed_fault_start, code_bytes) != TU_UAPI_OK ||
        copy_to_bo(&fixture, U33_ARGS, &argument,
                   sizeof(argument)) != TU_UAPI_OK) {
        fail("upload", card, reason, -1);
        goto done;
    }
    if (tu_gpu_vm_fault_query(&fixture.owner, fixture.context, &info) !=
        TU_UAPI_NOT_READY) {
        fail("premature-record", card, reason, -1);
        goto done;
    }
    completed_before = tu_unit_read64(ring,
                                      GPGPU_REG_COMPLETED_SEQ_LO,
                                      GPGPU_REG_COMPLETED_SEQ_HI);
    status = tu_gpu_vm_submit(&fixture.owner, fixture.context,
                              fixture.va[U33_CODE],
                              fixture.va[U33_ARGS], 1U, 32U, 0U, &seqno);
    if (status != TU_UAPI_OK) {
        fail("submit", card, reason, status);
        goto done;
    }
#if TU_STAGE >= 19
    if (reason == TU_VM_REASON_MANAGED) {
        volatile u32 *regs = (volatile u32 *)ring->card->bar[0].addr;
        u32 token = 0;

```

`TU_VM_REASON_MANAGED` 只针对带 Managed 标记的无效 leaf，WAIT 状态还记录命令 seqno 与 reset generation。KMD 读到的 snapshot 必须与本次设备实例一致；不匹配的 Context 或旧代 token 返回拒绝而非发布完成。

```c
        for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
            if (regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] == TU_VM_WAITING) {
                token = regs[TU_REG_VM_WAIT_TOKEN / sizeof(u32)];
                break;
            }
        }
        if (!token ||
            regs[TU_REG_VM_WAIT_GENERATION / sizeof(u32)] !=
                ring->generation ||
            regs[TU_REG_VM_WAIT_SEQ_LO / sizeof(u32)] != (u32)seqno ||
            regs[TU_REG_VM_WAIT_CONTEXT / sizeof(u32)] !=
                (u32)(fixture.context & 0xffU) - 1U ||
            regs[TU_REG_VM_WAIT_VA / sizeof(u32)] !=
                (u32)fixture.va[U33_TARGET] ||
            regs[TU_REG_VM_WAIT_ACCESS / sizeof(u32)] != TU_VM_ACCESS_R ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] ||
            tu_unit_read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                           GPGPU_REG_COMPLETED_SEQ_HI) != completed_before) {
            fail("managed-wait", card, reason, -1);
            goto done;
        }
        regs[TU_REG_VM_WAIT_ABORT / sizeof(u32)] = token + 1U;
        if (regs[TU_REG_VM_WAIT_STATE / sizeof(u32)] != TU_VM_WAITING) {
            fail("wrong-token-abort", card, reason, -1);
            goto done;
        }
        regs[TU_REG_VM_WAIT_ABORT / sizeof(u32)] = token;
    }
#endif
    if (tu_ring_wait(ring, seqno) == 0) {
        fail("unexpected-success", card, reason, -1);
        goto done;
    }
    status = tu_gpu_vm_fault_query(&fixture.owner, fixture.context, &info);
    if (status != TU_UAPI_OK || info.seqno != seqno ||
        info.completed_seqno != completed_before ||
        info.address != (u32)fixture.va[U33_TARGET] ||
        info.access != TU_VM_ACCESS_R || info.reason != reason ||
        info.error != (GPGPU_ERR_KERNEL_FAULT |
                       GPGPU_ERR_PAGE_FAULT) ||
        info.reset_generation != ring->generation) {
        fail("fault-record", card, reason, status);
        goto done;
    }
    if (tu_gpu_vm_fault_query(&fixture.foreign, fixture.context, &info) !=
        TU_UAPI_STALE) {
        fail("foreign-context", card, reason, -1);
        goto done;
    }
    result = 0;

```

`TU_UAPI_STALE` 拒绝旧代 Context 或 BO，`tu_bo_device_ring` 只能在当前 owner 的卡上取得提交队列。故障 snapshot 记录原 seqno 与 reset generation，失败命令不得借后续 Ring 工作发布成功 fence。

```c
done:
    ring = tu_bo_device_ring(card);
    if (ring && tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                             TU_RING_ENTRIES) != 0)
        result = -1;
    if (cleanup(&fixture) != 0)
        result = -1;
    return result;
}

int tu_test_unit33(void)
{
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (run_fault(card, TU_VM_REASON_PERMISSION) != 0 ||
            run_fault(card, TU_VM_REASON_MANAGED) != 0)
            return -1;
    }
    return 0;
}
```

固定用例每张卡独立构造非 identity GPUVA：Managed-invalid 目标、权限不足目标和取指异常分别触发真实 RV32 指令。它读取 KMD fault snapshot，核对 VA、Context、access、reason、seqno、reset generation，以及全局前缀未完成；外来 Task 查询被拒绝。level19 的 Managed 分支还检查错误 token 不能误恢复，然后 ABORT，防止一个等待中的旧 fixture 污染下一卡。

U33 的单卡、六卡复现分别核对第一条 GPU fault snapshot 的 VA、Context、access、reason、seqno 和 reset generation；旧 token、外来 Task 与后续故障不得覆盖首个有效记录。此时命令仍保持未完成，Managed-invalid 的识别不等于数据已搬运。[U34](34-warp-fault-resume.md) 消费这份 snapshot 和 token，停放 fault Warp 并在正确代际的 RESUME 后重试原指令。

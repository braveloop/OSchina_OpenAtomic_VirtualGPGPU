# 第22章：GPU缺页上报实现

配套程序：U21；运行时使用 `UNIT=21`。

[U19](20-managed-address-space.md) 在 GPU 页表留下无效 Managed leaf，[U20](21-managed-cpu-fault.md) 则处理 CPU 回访；U21 定义 GPU 端相反方向的入口。设备执行 `lw`、`sw` 或取指时，walker 按实际 VA、访问类型和 PTE 权限区分 Managed-invalid、普通缺失和权限故障。第一条有效故障的 Context、seqno、reset generation 与 reason 被固定为 KMD snapshot，供 [U22](23-warp-fault-resume.md) 后续核对恢复身份。

## 本章增量

`kernel/gpu_vm.h` 定义 KMD 快照，`kernel/gpu_vm.c` 从目标卡 MMIO 读取并校验它。`managed_fault.S` 发起真实 RV32 load，`u21.c` 对比 Managed 与权限故障。U21 只识别并上报，不在本阶段恢复 Warp。

### 故障原因分类

GPUVA 翻译失败并不都表示“把数据搬进显存即可”。下列三种情况需要不同处理：

| 原因 | 页表状态 | KMD 动作 |
|---|---|---|
| `MISSING` | L1/L2 不存在 | 作为普通非法地址处理 |
| `PERMISSION` | leaf 有效但 R/W/X 不满足 | 返回访问权限错误 |
| `MANAGED` | leaf 无效但带 Managed 标志 | 后续章节可以启动 RAM→VRAM 迁移 |

若把权限错误误判为 Managed miss，KMD 会为本不应访问的地址发布映射。若把 Managed miss 当成普通非法地址，统一虚拟地址就无法触发迁移。因此 reason 是恢复策略的输入，而不只是诊断文本。

U21 使用以下固定编码：

> **示意片段**：列出 GPU fault 的缺页、权限与代际原因编码。

```c
#define TU_VM_REASON_MISSING     1U
#define TU_VM_REASON_PERMISSION  2U
#define TU_VM_REASON_BAD_PTE     3U
#define TU_VM_REASON_RANGE       4U
#define TU_VM_REASON_MANAGED     5U
```

### RV32故障快照

本章的实际数据流为：

```text
RV32 lw → 两级 GPU 页表 walker → reason/VA/access/context
        → worker 失败 → Command Processor 锁存首个 fault
        → ERROR IRQ → RVOS KMD 读取一致的 MMIO 快照
```

故障记录跨越三条边界：

- RV32 SIMT 解释器确定访问类型和故障地址；
- QEMU 设备模型把 worker 局部故障提升为设备故障；
- RVOS KMD 验证 context 所有权后读取记录。

这三层不能只传一个布尔值。缺少地址、访问类型或 context，KMD 都无法安全决定是否迁移。

### Managed leaf 的判定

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

## 第一故障记录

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

## KMD 故障快照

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

### 稳定读取 64 位寄存器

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

### 查询接口的所有权检查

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

### 一次性读取设备状态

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

## 快照合法性检查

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

## 故障核验

`tests/gpu/managed_fault.S` 的真实 RV32 load 触发 walker；固定程序在提交前确认查询为空，提交后检查记录的 VA、access、Context 与 reason，且故障命令不得推进成功完成序号。

| 页表状态 | 应得 reason |
|---|---|
| 无映射 | `MISSING` |
| 有效 leaf 缺访问权限 | `PERMISSION` |
| `VALID=0` 且有 `MANAGED` 标记 | `MANAGED` |

Reset 后旧 fault 不得泄漏到新代，六卡各读自己的设备记录；owner 不符的查询必须拒绝。

### 构建与运行

单卡和六卡均核对 reason、完成序号与 Reset 后查询三类边界。

### 参考资料

- [Linux kernel HMM documentation](https://docs.kernel.org/mm/hmm.html)
- [RISC-V privileged architecture: supervisor trap registers](https://docs.riscv.org/reference/isa/priv/supervisor.html)
- [QEMU memory ordering documentation](https://www.qemu.org/docs/master/devel/loads-stores.html)

## 设备判因与终态

一条 fault record 的关键语义是“为何不可继续”，而不是只记录一个异常地址。设备 walker 对取指、读、写分别要求 X/R/W；Managed-invalid leaf 只对读写进入可恢复类别。权限错误、越界、破损页表及 NX 仍须终止本次 Dispatch，U22 的恢复路径也依赖这一判因合同。以下是当前 walker 的完整实现，便于核对所有提前返回路径都带上 Context 与访问类型。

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
#if TU_HAS_LOCKED_VRAM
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
#if TU_HAS_LOCKED_VRAM
    if (!tu_memory_load64(run->memory, l2_at, &l2)) {
        *reason = TU_VM_REASON_BAD_PTE;
        return false;
    }
#else
    l2 = ldq_le_p(run->vram + l2_at);
#endif
    if (!(l2 & TU_VM_PTE_VALID)) {
#if TU_HAS_UNIT_19
        *reason = (l2 & TU_VM_PTE_MANAGED) ? TU_VM_REASON_MANAGED :
                                                  TU_VM_REASON_MISSING;
#else
        *reason = TU_VM_REASON_MISSING;
#endif
        return false;
    }
```

Walker 读到 L2 PTE 后先看有效位：无效且带 `MANAGED` 标志时报告 `TU_VM_REASON_MANAGED`，无效且没有该标志时报告 `TU_VM_REASON_MISSING`。两种情况都返回失败，但前者可让 KMD 查询当前 Context 的 Managed 对象并决定迁移，后者不能擅自为普通缺页分配显存。只有有效叶项才继续检查 `LEAF`、保留位、物理页范围与 R/W/X 权限；下一段返回的页偏移仍须由访问类型校验后使用。把权限或坏 PTE 错报为 Managed 会使设备获得本不应发布的映射。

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

这段共享翻译器也展示了未来可选的 TLB 分支，但 U21 的 Worker 把 `run->tlb` 设为 `NULL`，因此每次都走两级页表 walker，`hit` 不会为真。当前故障记录保留访问 VA、权限与来源 seqno，并从当次 PTE 判断 reason；`tu_vm_tlb_clear` 是先保留的容器清理函数，到 [U24](../part-05-vm-context-management/25-context-tlb.md) 首次绑定 Worker TLB 后才参与缓存失效。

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

Walker 的页表代际和 context 来自提交时捕获的 `TuVmRun`，不是在故障后重新读取一个可能已切换的默认 Context。上面显示的 TLB 存取代码在本章尚未接入 Worker，不能把它的命中计数当作 U21 验收；实际运行逐次读取 PTE，并把 managed-invalid backing 保留在无效 leaf 中。没有 fault token 的普通 VM 查询不得擅自设置 VALID，`TU_VM_REASON_MANAGED` 与 `PERMISSION` 的分流仍是软件一致性的安全边界。

### 派发终态传播

`reference/device/tu_device.c` 的 Dispatch 终态传播在 U21 遇 Managed fault 时固定 fault seqno 并停止命令，不提前推进成功完成序号。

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

U21 仍为设备 level 14，尚无 replay mailbox，因此 Managed fault 与普通错误一样停止命令并保持 fault seqno，不能推进 `completed_seqno`。U22 仍在 level 14，但显式启用 WAIT 能力，将可恢复的读写交给 WAITING mailbox；同一个 U21 固定测试在此时改为断言 WAITING 后显式 ABORT 清理，依然不把该命令当作成功完成。权限/invalid/NX 在两章都保持致命。

## Development 复现

`run` 先构建本章 development profile，再启动固定程序；以下两档分别覆盖单卡和六卡。

```bash
make -C examples/tutorial run UNIT=21 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=21 PROFILE=development DEVICES=6
```

单卡检查本章的局部状态、数值与错误边界。六卡沿同一机制逐卡核对对象身份和完成结果。通过与否以本次构建和运行输出为准。

## U21 完整源码增量

本章只增加有 owner 校验的 GPU fault-record 查询；Managed-invalid 的设备原因码继承 U19，Warp WAIT 留到 U22。

以下文件只在本章确有变化；替换时先核对前一章文件哈希，create 要求目标原本不存在。单卡和六卡固定测试仍须在服务器实际运行，下载记录不等于验收通过。

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u21/kernel/gpu_vm.c>`（替换）。
<!-- tu-source-file unit=21 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u21/kernel/gpu_vm.c mode=replace -->

- {download}`kernel/gpu_vm.h <../../examples/tutorial/chapter_sources/u21/kernel/gpu_vm.h>`（替换）。
<!-- tu-source-file unit=21 path=kernel/gpu_vm.h source=examples/tutorial/chapter_sources/u21/kernel/gpu_vm.h mode=replace -->

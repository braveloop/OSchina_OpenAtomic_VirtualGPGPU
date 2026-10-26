# 第17章：GPU MMU页表实现

配套程序：U16；运行时使用 `UNIT=16`。

[U15](16-gpuva-reservations.md) 已在 Context 内预留 GPUVA，BO 则提供显存 backing；U16 把两者的关系发布为 Context 页表。提交 `DISPATCH` 时设备固定 VM 配置快照，Worker 的取指、读取和写入再经真实 L1/L2 PTE 步进，分别检查有效位、范围和访问权限。接受时的一次地址检查不能替代执行期逐次翻译，故障字段需指出实际失败的访问。

本页从当前参考树选取完整关键函数，超过 60 行的函数按控制流边界连续分段。完整源文件可下载；当前文件包含后继 Pool、双引擎分支，但 U16 构建仅启用其对应条件。固定 `tests/units/u16.c` 与 `tests/user/u16.c` 检查真实页表、故障字段和资源清理。

## 源码文件与输入边界

设备的 VM 步进器、内核映射发布和 GPUVA 保留分别处在不同文件。下载链接指向当前完整参考文件，下面只展开可直接核查因果的函数，不把这些代码块当作整文件覆盖材料。

- `device/tu_vm.h`：{download}`完整源码 <../../examples/tutorial/reference/device/tu_vm.h>`
- `device/tu_vm.c`：{download}`完整源码 <../../examples/tutorial/reference/device/tu_vm.c>`
- `kernel/gpu_vm.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpu_vm.c>`
- `kernel/gpu_vm.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpu_vm.h>`
- `kernel/gpuva.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpuva.c>`
- `kernel/ring.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/ring.c>`

页表格式由本项目设备协议定义，包含 Context、R/W/X 和代际字段。当前设备 VM 代码在 `TU_STAGE>=17` 经共享 VRAM 锁辅助读取 PTE，U16 行为由本级编译分支决定。阅读 U16 的 walker 时需同时核对该分支使用的锁与 PTE 解析路径。

## 提交时冻结 VM 身份

Context、页表根与 generation 在提交时组成同一快照；设备 Worker 不在执行过程中反复读取可能变化的配置寄存器。无 VM 标志的前驱命令仍按自身地址合同运行。

### VM 配置快照

```c
bool tu_vm_capture(const TuVmConfig configs[TU_VM_MAX_CONTEXTS],
                   uint32_t flags, uint64_t vram_size,
                   TuVmSnapshot *out_snapshot, TuVmFault *fault)
{
    TuVmSnapshot candidate = { 0 };
    uint32_t context;
    const TuVmConfig *config;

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
```

捕获入口从被选 Context 取得启用状态、根地址和代际，并按命令标志决定是否走翻译。失败同时准备故障身份，不能退化为 identity 地址悄悄执行。成功快照供整条 Worker 命令持有，不再从实时配置拼新根。

### VM 提交校验

同一函数，第 1/2 段。

> **示意片段**：说明提交前按 Context、地址范围、权限和页表代际校验 GPUVM 翻译。

```c
static int tu_vm_submit_inner(TuTask *owner, u64 context_handle,
                              u64 code_va, u64 args_va, u32 grid,
                              u32 block, u32 shared, u64 *seqno,
                              bool held
#if TU_UNIT >= 29
                              , TuEngineTicket *engine_ticket
#endif
                              )
{
    TuContext *context;
    TuVmSpace *space;
    TuRing *ring;
    GPGPUCommand command = {0};
    int status;

    if (!seqno || code_va < TU_VM_PAGE_BYTES ||
        args_va < TU_VM_PAGE_BYTES ||
        code_va >= 0x100000000ULL || args_va >= 0x100000000ULL ||
        (code_va & 3U) || (args_va & 3U) ||
        !grid || grid > 16U || block < 32U || block > 128U ||
        (block & 31U) || shared > 4096U)
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[tu_context_slot(context)];
    ring = tu_bo_device_ring(tu_context_device(context));
#if TU_UNIT >= 19
    if (!held && tu_gpu_vm_external_busy(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#else
    (void)held;
#endif
    if (!space->allocated || space->context != context ||
        !space->enabled || space->unsafe || space->poisoned || !ring) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
```

内核先核真实 owner、Context、页表空间状态和提交几何，再保留一次操作期间需要的引用。未启用、unsafe 或 poisoned 的空间不能仅靠裸 VA 通过。后继外部 hold 条件出现在当前文件的版本分支，U16 只执行本级门禁。

同一函数，第 2/2 段。

> **示意片段**：说明提交前按 Context、地址范围、权限和页表代际校验 GPUVM 翻译。

```c
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.flags = GPGPU_CMD_FLAG_VM | tu_context_slot(context);
    command.kernel_addr = code_va;
    command.kernel_args = args_va;
    command.grid_dim[0] = grid;
    command.grid_dim[1] = command.grid_dim[2] = 1U;
    command.block_dim[0] = block;
    command.block_dim[1] = command.block_dim[2] = 1U;
    command.shared_mem_size = shared;
#if TU_UNIT >= 29
    if (engine_ticket) {
        status = tu_ring_submit_engine(ring, &command, engine_ticket);
        if (status == TU_UAPI_OK)
            *seqno = engine_ticket->global_seq;
    } else
#endif
        status = tu_ring_submit(ring, &command, seqno) == 0 ?
                 TU_UAPI_OK : TU_UAPI_EXECUTION;
    tu_context_put(context);
    return status;
}
```

描述符编码代码和参数 GPUVA、grid/block、shared 与 Context 标志后交 Ring 接受。只有真实接受才返回序号；失败归还 Context，不把软件构造的描述符当成已运行 Kernel。U29 引擎票据分支在当前源码可见，但不属于 U16。

### GPU VM 提交

```c
int tu_gpu_vm_submit(TuTask *owner, u64 context_handle, u64 code_va,
                     u64 args_va, u32 grid, u32 block, u32 shared,
                     u64 *seqno)
{
    return tu_vm_submit_inner(owner, context_handle, code_va, args_va,
                               grid, block, shared, seqno, false
#if TU_HAS_UNIT_36
                               , NULL
#endif
                               );
}
```

公开受信入口把调用者选择的 Context 与 GPUVA 转给内部提交路径。它不直接读写 L1/L2 PTE，也不代表 Worker 已取指。返回结果仍需 Ring 完成或故障状态判定。

## 两级页表真实步进与权限

取指需要 X，数据读需要 R，数据写需要 W；错误类型与首次访问地址由设备实际 walker 锁存。试探性读取不能污染 TLB 命中计数或首次 fault。

### 所需页表项检查

```c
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
```

根据访问类别选择叶 PTE 必需的 R、W 或 X 位，不能把任意一位当成全面授权。无效访问类别不会被合并成读许可。walker 后续仍需核 PTE 有效和叶子形状。

### VM 故障记录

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

故障记录只有在尚无首次错误时写入 VA、Context、访问种类与原因。后来同一命令的访问失败不能覆盖首错身份。调用方仍须把该故障与真正提交的命令序号绑定。

### VM 页表步进

`device/tu_vm.c` 的 `tu_vm_walk` 从快照根逐层读取页表，分别校验显存范围、目录格式与叶项权限，并为失败留下具体原因。

同一函数，第 1/2 段。

```c
static bool tu_vm_walk(const TuVmRun *run, uint32_t va,
                       uint64_t *physical_page, uint32_t *permissions,
                       uint32_t *reason)
{
    const uint64_t l1_at = run->snapshot->root +
                           ((uint64_t)(va >> 24) * sizeof(uint64_t));
    uint64_t l1, l2_base, l2_at, l2, page;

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
```

walker 从快照根计算 L1 位置，逐层核显存范围、有效位和非叶格式。无效目录、非法 PTE 或缺页分别形成对应原因，不能只返回一个模糊 false。后继共享内存辅助分支读取真实 PTE，仍遵守同一表格式。

同一函数，第 2/2 段。

> **示意片段**：示意 GPU page walker 按 L2 有效位决定继续解析或报告缺页。

```c
    if (!(l2 & TU_VM_PTE_VALID)) {
        *reason = TU_VM_REASON_MISSING;
        return false;
    }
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
```

得到 L2 叶后核目标访问权限及物理页是否在 BAR2 backing 内，再形成物理地址。失败不输出可供取指的地址，也不把坏叶缓存为成功 TLB 项。每次翻译以本命令快照的 Context 和 generation 为边界。

### VM 地址翻译

同一函数，第 1/2 段。

```c
bool tu_vm_translate(const TuVmRun *run, uint64_t va, uint32_t bytes,
                     uint32_t access, bool observe, uint64_t *out_physical)
{
    const TuVmSnapshot *snapshot;
    uint32_t vpn, permissions, required, reason = TU_VM_REASON_RANGE;
    uint64_t page, physical;
    TuVmTlbEntry *entry = NULL;
    bool hit = false;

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
```

翻译先验证非零访问长度和虚址跨度，避免低位截断绕过页边界。TLB 命中仍比较 Context、代际、VPN 与权限，不可借另一映射的旧叶。跨页或试探性访问按当前接口选择观察策略。

同一函数，第 2/2 段。

```c
    }
    if (observe) {
        if (run->counts) {
            uint32_t *counter = hit ? &run->counts->hits :
                                      &run->counts->misses;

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
```

未命中时调用真实 walker；只有可观察的成功访问才更新命中/未命中计数和 TLB。失败按给定访问类别记录首错，成功计数与 TLB 保持不变。输出物理地址只对本次完整范围有效。

## GPUVA 保留与映射发布

内核侧先把 VA 范围和 BO backing 归到同一 Context，再构造与发布页表。软件映射数组、影子页表和设备配置必须按成功边界一致更新。

### GPUVA 内部预留

同一函数，第 1/2 段。

```c
static int tu_gpuva_reserve_inner(TuTask *owner, u64 context_handle,
                                  u64 requested, u64 bytes, u64 *address
#if TU_HAS_UNIT_17
                                  , TuPool *pool
#endif
                                  )
{
    TuContext *context;
    TuGpuVaRange *free_slot = NULL;
    u64 candidate;
    int status;

    if (!owner || !address || !bytes ||
        (bytes & (TU_GPUVA_GRANULARITY - 1U)) ||
        bytes > TU_GPUVA_LIMIT - TU_GPUVA_FIRST ||
        (requested && !tu_gpuva_valid(requested, bytes)))
        return TU_UAPI_INVALID;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        if (!tu_gpuva_ranges[slot].active) {
            free_slot = &tu_gpuva_ranges[slot];
            break;
        }
    }
    if (!free_slot) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    candidate = requested ? requested : TU_GPUVA_FIRST;
    for (;;) {
        bool conflict = false;
        u64 next = TU_GPUVA_LIMIT;

        if (!tu_gpuva_valid(candidate, bytes)) {
            tu_context_put(context);
            return TU_UAPI_NO_MEMORY;
        }
        for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
            const TuGpuVaRange *range = &tu_gpuva_ranges[slot];
```

保留先核地址范围、64 KiB 对齐、owner 与 Context，并区分请求地址和自动寻找空位。与已有区间半开重叠时拒绝，不能把两位 owner 的相同数值 VA 合并成同一资格。对象槽及 generation 只在成功后发布。

同一函数，第 2/2 段。

```c
            if (!range->active || range->context != context ||
                !tu_gpuva_intersects(range, candidate, bytes))
                continue;
            if (requested) {
                tu_context_put(context);
                return TU_UAPI_INVALID;
            }
            if (range->address + range->bytes < next)
                next = range->address + range->bytes;
            conflict = true;
        }
        if (!conflict)
            break;
        candidate = next;
    }
    *free_slot = (TuGpuVaRange){context, candidate, bytes,
                                owner->slot, owner->generation, 0, true};
#if TU_HAS_UNIT_17
    free_slot->pool = pool;
#endif
    *address = candidate;
    return TU_UAPI_OK; /* The reservation holds the acquired Context ref. */
}
```

成功区间记录所属 Context 和设备，用作后续映射取得的边界。失败不占用 VA 表槽，也不留下可被旧句柄复用的半记录。Pool 私有保留在高单元版本门控内。

### GPU VM 内部映射

同一函数，第 1/3 段。

```c
static int tu_gpu_vm_map_inner(TuTask *owner, u64 context_handle,
                                u64 address, u64 bo_handle, u64 bo_offset,
                                u64 bytes, u32 permissions,
                                bool module_private, void *pool_token)
{
    TuContext *context;
    TuGpuVaRange *range;
    TuBo *bo;
    TuVmSpace *space;
    TuVmMapping *mapping = NULL;
    u64 physical;
    u32 slot;
    bool updating = false;
    bool zero_failed = false;
    bool recover = !module_private && !pool_token;
    int status;

    if (!tu_vm_valid_range(address, bytes) || !permissions ||
        (permissions & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W |
                         TU_VM_ACCESS_X)))
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_25
    if (tu_managed_owns_bo(owner, context_handle, bo_handle))
        return TU_UAPI_BUSY;
#endif
#if TU_HAS_UNIT_26
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
#endif
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_external_busy(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    slot = tu_context_slot(context);
    if (slot >= TU_VM_MAX_CONTEXTS) {
        tu_context_put(context);
        return TU_UAPI_EXECUTION;
    }
    space = &tu_vm_spaces[slot];
#if TU_HAS_UNIT_17
    recover = recover && !space->pool_touched;
#endif
    if (space->unsafe || space->poisoned ||
        (space->allocated && space->context != context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#if TU_HAS_UNIT_30
    if (!module_private &&
        tu_stream_device_busy(tu_context_device(context))) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
```

映射入口先检查地址范围和权限，再取得 Context 引用并确认该槽位没有被其他 Context 占用。Managed BO、待处理的 VM_BIND、Pool 状态和流设备忙状态分别由对应能力分支挡在修改页表之前；此时尚未取得 BO 与 GPUVA 的映射引用。只看首字节会让末页落到另一对象或空洞，所以完整范围仍须在后续映射检查中成立。

同一函数，第 2/3 段。

```c
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        if (!tu_vm_mappings[i].active) {
            mapping = &tu_vm_mappings[i];
            break;
        }
    }
    if (!mapping) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
#if TU_HAS_UNIT_17
    status = pool_token ?
        tu_bo_pool_map_acquire(owner, context_handle, bo_handle,
                               bo_offset, bytes, pool_token, &bo, &physical) :
        tu_bo_map_acquire(owner, context_handle, bo_handle,
                           bo_offset, bytes, &bo, &physical);
#else
    status = tu_bo_map_acquire(owner, context_handle, bo_handle,
                               bo_offset, bytes, &bo, &physical);
#endif
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
#if TU_HAS_UNIT_17
    status = pool_token ?
        tu_gpuva_pool_map_acquire(owner, context_handle, address,
                                  bytes, pool_token, &range) :
        tu_gpuva_map_acquire(owner, context_handle, address,
                              bytes, &range);
#else
    status = tu_gpuva_map_acquire(owner, context_handle, address,
                                   bytes, &range);
#endif
    if (status != TU_UAPI_OK) {
        tu_bo_map_release(bo);
        tu_context_put(context);
        return status;
    }
#if TU_HAS_UNIT_17
    if (pool_token)
        space->pool_touched = true;
#endif
    if (!space->allocated) {
        space->context = context;
        space->device = tu_context_device(context);
    }
    if (tu_vm_quiet(space) != TU_UAPI_OK) {
        status = TU_UAPI_BUSY;
        goto release_new;
    }
    if (!space->allocated) {
        status = tu_vm_reserve(space, context);
        if (status == TU_UAPI_OK)
            status = tu_vm_initialize(space, recover);
        if (status != TU_UAPI_OK) {
            zero_failed = space->allocated;
            goto release_new;
        }
    }
```

找到空闲映射槽后，这一段分别取得 BO 和 GPUVA 的映射引用；第二步失败会释放第一步引用。KMD 在首次使用该空间时记录 Context 和设备，并等待旧配置静止，然后预留和初始化页表。此处尚未写入叶 PTE；下一段会用 BO 的物理 backing 检查并写表，再发布配置和失效。若设备静止状态无法确认，不能把可能仍被访问的页当作可回收资源。

同一函数，第 3/3 段。

```c
    status = tu_vm_check_tables(space, address, bytes, physical,
                                permissions, true, recover);
    if (status == TU_UAPI_OK) {
        status = tu_vm_disable(space);
        if (status == TU_UAPI_OK)
            updating = true;
    }
    if (status == TU_UAPI_OK)
        status = tu_vm_write_tables(space, address, bytes, physical,
                                    permissions, true, recover);
    if (status == TU_UAPI_OK) {
        TuContext *current;

        status = tu_context_acquire(owner, context_handle, &current);
        if (status == TU_UAPI_OK)
            tu_context_put(current);
    }
    if (status == TU_UAPI_OK)
        status = tu_vm_publish(space, address, bytes);
    if (status != TU_UAPI_OK)
        goto release_new;
    *mapping = (TuVmMapping){context, bo, range, address, bytes,
                             physical, permissions, owner->slot,
                             owner->generation, true};
#if TU_HAS_UNIT_29
    mapping->module_private = module_private;
#else
    (void)module_private;
#endif
#if TU_HAS_UNIT_17
    mapping->pool = pool_token;
#endif
    tu_context_put(context);
    return TU_UAPI_OK;

release_new:
    if (updating || zero_failed)
        space->poisoned = true;
    if (updating && !space->unsafe &&
        tu_vm_disable(space) != TU_UAPI_OK)
        space->unsafe = true;
    if (space->unsafe) {
        space->context = context;
        /* Retain both provisional refs; the device may still access them. */
        *mapping = (TuVmMapping){context, bo, range, address, bytes,
                                 physical, permissions, owner->slot,
                                 owner->generation, true};
#if TU_HAS_UNIT_29
        mapping->module_private = module_private;
#endif
#if TU_HAS_UNIT_17
        mapping->pool = pool_token;
#endif
    } else {
        tu_bo_map_release(bo);
        tu_gpuva_map_release(range);
    }
    tu_context_put(context);
    return status;
}
```

成功发布后才把映射加入软件账本并保留对象租约。失败路径按实际取得顺序退引用，不能以“未增加用户可见句柄”为由丢弃页表 backing。当前版本额外资源 hold 条件不倒算为 U16 已有能力。

### VM 配置发布

同一函数，第 1/2 段。

```c
static int tu_vm_publish(TuVmSpace *space, u64 address, u64 bytes)
{
    volatile u32 *regs = tu_vm_regs(space->device);
    u32 slot = tu_context_slot(space->context);
#if TU_STAGE >= 15
    u32 serial_before = 0;
#else
    (void)address;
    (void)bytes;
#endif

    if (slot >= TU_VM_MAX_CONTEXTS || space->poisoned ||
        tu_vm_quiet(space) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
#if TU_STAGE >= 15
    if (space->configured) {
        serial_before = regs[TU_REG_VM_INVALIDATE / sizeof(u32)];
        if (serial_before == ~0U ||
            address > 0xffffffffULL ||
            bytes / TU_VM_PAGE_BYTES > 0xffffffffULL)
            return TU_UAPI_EXECUTION;
        regs[TU_REG_VM_RANGE_START_VA / sizeof(u32)] = (u32)address;
        regs[TU_REG_VM_RANGE_PAGES / sizeof(u32)] =
            (u32)(bytes / TU_VM_PAGE_BYTES);
        mmio_mb();
        regs[TU_REG_VM_INVALIDATE / sizeof(u32)] =
            TU_VM_INVALIDATE_RANGE;
        mmio_mb();
        if (regs[TU_REG_VM_INVALIDATE / sizeof(u32)] !=
                serial_before + 1U ||
            regs[TU_REG_VM_SELECT / sizeof(u32)] != slot ||
            regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != (u32)space->root ||
            regs[TU_REG_VM_ROOT_HI / sizeof(u32)] !=
                (u32)(space->root >> 32) ||
            regs[TU_REG_VM_GENERATION / sizeof(u32)] !=
                space->generation ||
            regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
            return TU_UAPI_EXECUTION;
    } else
#endif
```

发布先核设备不在访问旧页表，再写 ROOT 与 GENERATION 的候选配置。寄存器写入本身不是完成证明，必须按顺序使控制位及失效动作生效。错误保持旧空间或 unsafe 状态供上层处理。

同一函数，第 2/2 段。

```c
    {
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] = (u32)space->root;
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] = (u32)(space->root >> 32);
        regs[TU_REG_VM_GENERATION / sizeof(u32)] = space->generation;
        mmio_mb();
        if (regs[TU_REG_VM_SELECT / sizeof(u32)] != slot ||
            regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != (u32)space->root ||
            regs[TU_REG_VM_ROOT_HI / sizeof(u32)] !=
                (u32)(space->root >> 32) ||
            regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation ||
            regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
            regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
            return TU_UAPI_EXECUTION;
    }
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = TU_VM_CONTROL_ENABLE;
    mmio_mb();
    if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != TU_VM_CONTROL_ENABLE ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation)
        return TU_UAPI_EXECUTION;
    space->enabled = true;
    space->configured = true;
    return TU_UAPI_OK;
}
```

设备回读确认新配置后才允许软件空间标记启用。Reset generation 与页表 generation 是不同身份，不能仅比较一个数字。后继双引擎静止检查在条件编译内扩大门禁。

## 解除映射、故障与安全收口

解除映射同样需要旧设备访问静止，不能先释放 BO 再试图禁用叶 PTE。真实故障不推进成功 completed 越过 fault seqno，恢复必须与引用静止建立因果关系。

### GPU VM 内部解映射

同一函数，第 1/3 段。

> **示意片段**：说明 Unmap 先检查外部引用和映射状态，再撤销页表叶子。

```c
static int tu_gpu_vm_unmap_inner(TuTask *owner, u64 context_handle,
                                  u64 address, u64 bytes,
                                  bool module_private, void *pool_token)
{
    TuContext *context;
    TuVmMapping *mapping = NULL;
    TuVmSpace *space;
    bool recover = !module_private && !pool_token;
    int status;

    if (!tu_vm_valid_range(address, bytes))
        return TU_UAPI_INVALID;
#if TU_UNIT >= 19
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
#endif
    status = tu_context_resolve(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_UNIT >= 19
    if (tu_gpu_vm_external_busy(context))
        return TU_UAPI_BUSY;
#endif
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        TuVmMapping *candidate = &tu_vm_mappings[i];
```

入口查找同 owner、同 Context 的完整映射，再核没有仍执行的引用。只给部分 VA 或 foreign BO 不能删除另一个映射。回收前需要证明设备不再用旧页表，不能只看软件表项仍在。

同一函数，第 2/3 段。

> **示意片段**：说明 Unmap 先检查外部引用和映射状态，再撤销页表叶子。

```c
        if (candidate->active && candidate->context == context &&
            candidate->address == address && candidate->bytes == bytes) {
            mapping = candidate;
            break;
        }
    }
    if (!mapping)
        return TU_UAPI_INVALID;
#if TU_UNIT >= 22
    if (mapping->module_private != module_private)
        return TU_UAPI_BUSY;
#else
    (void)module_private;
#endif
#if TU_UNIT >= 31
    if (mapping->pool != pool_token)
        return TU_UAPI_BUSY;
#else
    (void)pool_token;
#endif
    space = &tu_vm_spaces[tu_context_slot(context)];
#if TU_UNIT >= 31
    recover = recover && !space->pool_touched;
#endif
    if (!space->allocated || space->unsafe)
        return TU_UAPI_EXECUTION;
#if TU_UNIT >= 23
    if (!module_private &&
        tu_stream_device_busy(tu_context_device(context)))
        return TU_UAPI_BUSY;
#endif
#if TU_UNIT >= 28
    if (space->device_generation !=
        tu_bo_device_ring(space->device)->generation) {
        if (!tu_vm_retired_generation_quiet(space))
            return TU_UAPI_EXECUTION;
        tu_vm_release_mapping(mapping);
        return TU_UAPI_OK;
    }
#endif
    status = (module_private || pool_token) ? tu_vm_quiet(space) :
                              tu_vm_quiet_or_recover(space);
    if (status != TU_UAPI_OK)
        return (module_private || pool_token) ? status : TU_UAPI_EXECUTION;
    {
        TuContext *current;
        int generation_status = tu_context_acquire(owner, context_handle,
                                                   &current);
```

禁用或改写 PTE 后提交真实 DMA，并让配置失效到达设备。失败时保留与设备可能仍可访问的 backing 对应的引用，不能先从映射数组删去再猜测回滚。高单元 Pool 私有映射对公开 UNMAP 有额外 BUSY 门禁。

同一函数，第 3/3 段。

> **示意片段**：说明页表代际不一致时拒绝继续使用旧翻译。

```c
        if (generation_status == TU_UAPI_STALE) {
            /* Old device generation: retire refs without touching old PTEs. */
            if (tu_vm_disable(space) != TU_UAPI_OK)
                return TU_UAPI_EXECUTION;
            tu_vm_release_mapping(mapping);
            return TU_UAPI_OK;
        }
        if (generation_status != TU_UAPI_OK)
            return generation_status;
        tu_context_put(current);
    }
    if (space->poisoned) {
        if (tu_vm_disable(space) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        tu_vm_release_mapping(mapping);
        return TU_UAPI_OK;
    }
    status = tu_vm_check_tables(space, address, bytes, mapping->physical,
                                mapping->permissions, false,
                                recover);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_vm_disable(space);
    if (status == TU_UAPI_OK)
        status = tu_vm_write_tables(space, address, bytes,
                                    mapping->physical,
                                    mapping->permissions, false,
                                    recover);
    if (status == TU_UAPI_OK) {
        TuContext *current;
        int generation_status = tu_context_acquire(owner, context_handle,
                                                   &current);

        if (generation_status == TU_UAPI_STALE) {
            /* Reset made this old Context unusable; never re-enable it. */
            tu_vm_release_mapping(mapping);
            return TU_UAPI_OK;
        }
        if (generation_status != TU_UAPI_OK)
            return generation_status;
        tu_context_put(current);
        status = tu_vm_publish(space, address, bytes);
    }
    if (status != TU_UAPI_OK) {
        space->poisoned = true;
        if (tu_vm_disable(space) != TU_UAPI_OK)
            space->unsafe = true;
        return TU_UAPI_EXECUTION;
    }
    tu_vm_release_mapping(mapping);
    return TU_UAPI_OK;
}
```

确认发布和静止后才退 BO/VA 映射引用，并清软件账本。旧 VA 数值可被重用，但旧 Context、对象代际不因此重新生效。故障后的资源清理不能靠隐式 Reset 掩盖未知静止。

## 验证边界与复现

固定与用户输入应验证非 identity 两页映射、X/R/W 的正反例、L1/L2 缺页和坏 PTE、故障 VA/访问类型/原因/序号，以及 completed 不越过真实故障。旧代故障卡在确认静止并显式 Reset 前不应释放相关 backing；另一卡真实数值和 generation 保持原值。

以下命令在单卡和六卡下运行页表 walker，并分别检查故障字段、完成序号和数值读回。

```sh
make -C examples/tutorial run UNIT=16 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=16 PROFILE=development DEVICES=6
```

内核映射发布和设备逐次翻译是两个检查点：前者确定 Context 的 PTE 及代际，后者决定每次取指、读写是否可访问。U16 的故障字段与 completed fence 必须把权限拒绝同成功退休分开；[U17](../part-04-memory-coherence/18-memory-pools.md) 在逐次 walker 上加入 Pool 的所有权和安全复用，首次启用设备 TLB 则留到 [U24](../part-05-vm-context-management/25-context-tlb.md)。

## 可重放的完整源码增量

以下文件从前一章累计版本新增或替换；下载后按相同相对路径放入 `examples/tutorial/development/`，并运行本章固定测试。这些是按 U16 阶段能力重新整理的完整文件，不冒充旧版文稿里存在过的整文件历史快照：内核 `gpu_vm.c` 逐函数审自冻结的 `examples/tutorial/reference/kernel/gpu_vm.c`（SHA-256 `361a1be532cbdb6e7a55e057264a3b57fbf77fed83362b9f53764a9563347cdd`），设备 `tu_vm.c/h` 则按本章 walker、权限、故障与 TLB 摘录补成可编译的阶段文件。投影为 `UNIT=16`、`TU_STAGE=14`、`TU_IOMMU=1`；已从这两个新文件及相关调用方裁去后续章节的 Pool、Managed、锁定 VRAM、双引擎和 fast-cache 分支，前章已有 BO、Context、GPUVA、Ring、Worker 行为继续保留。

- {download}`kernel/bo.c <../../examples/tutorial/chapter_sources/u16/kernel/bo.c>`（替换）。
<!-- tu-source-file unit=16 path=kernel/bo.c source=examples/tutorial/chapter_sources/u16/kernel/bo.c mode=replace -->

- {download}`kernel/bo.h <../../examples/tutorial/chapter_sources/u16/kernel/bo.h>`（替换）。
<!-- tu-source-file unit=16 path=kernel/bo.h source=examples/tutorial/chapter_sources/u16/kernel/bo.h mode=replace -->

- {download}`kernel/context.c <../../examples/tutorial/chapter_sources/u16/kernel/context.c>`（替换）。
<!-- tu-source-file unit=16 path=kernel/context.c source=examples/tutorial/chapter_sources/u16/kernel/context.c mode=replace -->

- {download}`kernel/context.h <../../examples/tutorial/chapter_sources/u16/kernel/context.h>`（替换）。
<!-- tu-source-file unit=16 path=kernel/context.h source=examples/tutorial/chapter_sources/u16/kernel/context.h mode=replace -->

- {download}`kernel/gpu_vm.c <../../examples/tutorial/chapter_sources/u16/kernel/gpu_vm.c>`（新增）。
<!-- tu-source-file unit=16 path=kernel/gpu_vm.c source=examples/tutorial/chapter_sources/u16/kernel/gpu_vm.c mode=create -->

- {download}`kernel/gpu_vm.h <../../examples/tutorial/chapter_sources/u16/kernel/gpu_vm.h>`（新增）。
<!-- tu-source-file unit=16 path=kernel/gpu_vm.h source=examples/tutorial/chapter_sources/u16/kernel/gpu_vm.h mode=create -->

- {download}`kernel/gpuva.c <../../examples/tutorial/chapter_sources/u16/kernel/gpuva.c>`（替换）。
<!-- tu-source-file unit=16 path=kernel/gpuva.c source=examples/tutorial/chapter_sources/u16/kernel/gpuva.c mode=replace -->

- {download}`kernel/gpuva.h <../../examples/tutorial/chapter_sources/u16/kernel/gpuva.h>`（替换）。
<!-- tu-source-file unit=16 path=kernel/gpuva.h source=examples/tutorial/chapter_sources/u16/kernel/gpuva.h mode=replace -->

- {download}`kernel/ring.c <../../examples/tutorial/chapter_sources/u16/kernel/ring.c>`（替换）。
<!-- tu-source-file unit=16 path=kernel/ring.c source=examples/tutorial/chapter_sources/u16/kernel/ring.c mode=replace -->

- {download}`kernel/task.c <../../examples/tutorial/chapter_sources/u16/kernel/task.c>`（替换）。
<!-- tu-source-file unit=16 path=kernel/task.c source=examples/tutorial/chapter_sources/u16/kernel/task.c mode=replace -->

- {download}`kernel/uapi.c <../../examples/tutorial/chapter_sources/u16/kernel/uapi.c>`（替换）。
<!-- tu-source-file unit=16 path=kernel/uapi.c source=examples/tutorial/chapter_sources/u16/kernel/uapi.c mode=replace -->

- {download}`device/tu_device.c <../../examples/tutorial/chapter_sources/u16/device/tu_device.c>`（替换）。
<!-- tu-source-file unit=16 path=device/tu_device.c source=examples/tutorial/chapter_sources/u16/device/tu_device.c mode=replace -->

- {download}`device/tu_simt.c <../../examples/tutorial/chapter_sources/u16/device/tu_simt.c>`（替换）。
<!-- tu-source-file unit=16 path=device/tu_simt.c source=examples/tutorial/chapter_sources/u16/device/tu_simt.c mode=replace -->

- {download}`device/tu_simt.h <../../examples/tutorial/chapter_sources/u16/device/tu_simt.h>`（替换）。
<!-- tu-source-file unit=16 path=device/tu_simt.h source=examples/tutorial/chapter_sources/u16/device/tu_simt.h mode=replace -->

- {download}`device/tu_vm.c <../../examples/tutorial/chapter_sources/u16/device/tu_vm.c>`（新增）。
<!-- tu-source-file unit=16 path=device/tu_vm.c source=examples/tutorial/chapter_sources/u16/device/tu_vm.c mode=create -->

- {download}`device/tu_vm.h <../../examples/tutorial/chapter_sources/u16/device/tu_vm.h>`（新增）。
<!-- tu-source-file unit=16 path=device/tu_vm.h source=examples/tutorial/chapter_sources/u16/device/tu_vm.h mode=create -->

- {download}`device/tu_worker.c <../../examples/tutorial/chapter_sources/u16/device/tu_worker.c>`（替换）。
<!-- tu-source-file unit=16 path=device/tu_worker.c source=examples/tutorial/chapter_sources/u16/device/tu_worker.c mode=replace -->

- {download}`device/tu_worker.h <../../examples/tutorial/chapter_sources/u16/device/tu_worker.h>`（替换）。
<!-- tu-source-file unit=16 path=device/tu_worker.h source=examples/tutorial/chapter_sources/u16/device/tu_worker.h mode=replace -->

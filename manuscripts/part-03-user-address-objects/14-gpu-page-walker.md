# U14：GPU 页表步进与访问故障

[U13](13-gpuva-reservations.md) 已在 Context 内预留 GPUVA，BO 则提供显存 backing；U14 把两者的关系发布为 Context 页表。提交 `DISPATCH` 时设备固定 VM 配置快照，Worker 的取指、读取和写入再经真实 L1/L2 PTE 步进，分别检查有效位、范围和访问权限。接受时的一次地址检查不能替代执行期逐次翻译，故障字段需指出实际失败的访问。

本页从当前参考树选取完整关键函数，超过 60 行的函数按控制流边界连续分段。完整源文件可下载；当前文件包含后继 Pool、双引擎分支，但 U14 构建仅启用其对应条件。固定 `tests/units/u14.c` 与 `tests/user/u14.c` 检查真实页表、故障字段和资源清理。

## 源码文件与输入边界

设备的 VM 步进器、内核映射发布和 GPUVA 保留分别处在不同文件。下载链接指向当前完整参考文件，下面只展开可直接核查因果的函数，不把这些代码块当作整文件覆盖材料。

- `device/tu_vm.h`：{download}`完整源码 <../../examples/tutorial/reference/device/tu_vm.h>`
- `device/tu_vm.c`：{download}`完整源码 <../../examples/tutorial/reference/device/tu_vm.c>`
- `kernel/gpu_vm.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpu_vm.c>`
- `kernel/gpu_vm.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpu_vm.h>`
- `kernel/gpuva.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpuva.c>`
- `kernel/ring.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/ring.c>`

页表格式由本项目设备协议定义，包含 Context、R/W/X 和代际字段。当前设备 VM 代码在 `TU_STAGE>=17` 经共享 VRAM 锁辅助读取 PTE，U14 行为由本级编译分支决定。阅读 U14 的 walker 时需同时核对该分支使用的锁与 PTE 解析路径。

## 提交时冻结 VM 身份

Context、页表根与 generation 在提交时组成同一快照；设备 Worker 不在执行过程中反复读取可能变化的配置寄存器。无 VM 标志的前驱命令仍按自身地址合同运行。

### VM 配置快照

`device/tu_vm.c` 的 `tu_vm_capture` 固定所选 Context 的页表根和代际；捕获失败必须形成故障身份，不能退回 identity 地址执行。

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

`kernel/gpu_vm.c` 的 `tu_vm_submit_inner` 在提交前核 owner、Context、页表状态和执行几何，拒绝未启用或已 poisoned 的空间。

同一函数，第 1/2 段。

> **示意片段**：说明提交前按 Context、地址范围、权限和页表代际校验 GPUVM 翻译。

```c
static int tu_vm_submit_inner(TuTask *owner, u64 context_handle,
                              u64 code_va, u64 args_va, u32 grid,
                              u32 block, u32 shared, u64 *seqno,
                              bool held
#if TU_UNIT >= 27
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
#if TU_UNIT >= 17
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

内核先核真实 owner、Context、页表空间状态和提交几何，再保留一次操作期间需要的引用。未启用、unsafe 或 poisoned 的空间不能仅靠裸 VA 通过。后继外部 hold 条件出现在当前文件的版本分支，U14 只执行本级门禁。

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
#if TU_UNIT >= 27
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

描述符编码代码和参数 GPUVA、grid/block、shared 与 Context 标志后交 Ring 接受。只有真实接受才返回序号；失败归还 Context，不把软件构造的描述符当成已运行 Kernel。U27 引擎票据分支在当前源码可见，但不属于 U14。

### GPU VM 提交

`kernel/gpu_vm.c` 的 `tu_gpu_vm_submit` 把受信调用者的 Context 与 GPUVA 交给内部提交路径；执行结果仍由 Ring 完成或故障状态决定。

```c
int tu_gpu_vm_submit(TuTask *owner, u64 context_handle, u64 code_va,
                     u64 args_va, u32 grid, u32 block, u32 shared,
                     u64 *seqno)
{
    return tu_vm_submit_inner(owner, context_handle, code_va, args_va,
                               grid, block, shared, seqno, false
#if TU_UNIT >= 27
                               , NULL
#endif
                               );
}
```

公开受信入口把调用者选择的 Context 与 GPUVA 转给内部提交路径。它不直接读写 L1/L2 PTE，也不代表 Worker 已取指。返回结果仍需 Ring 完成或故障状态判定。

## 两级页表真实步进与权限

取指需要 X，数据读需要 R，数据写需要 W；错误类型与首次访问地址由设备实际 walker 锁存。试探性读取不能污染 TLB 命中计数或首次 fault。

### 所需页表项检查

`device/tu_vm.c` 的 `tu_vm_required_pte` 根据读、写或取指选择叶 PTE 的 R、W、X 位，无效访问类别不能被默认为读许可。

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

`device/tu_vm.c` 的 `tu_vm_record_fault` 只写入首次错误的地址、Context、访问类别和原因，后续失败不得覆盖最初的故障身份。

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

`device/tu_vm.c` 的 `tu_vm_translate` 先检查访问跨度，再以 Context、代际、VPN 和权限匹配 TLB，避免旧映射命中当前请求。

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

`kernel/gpuva.c` 的 `tu_gpuva_reserve_inner` 校验 owner、Context、64 KiB 对齐及半开区间重叠，成功后才发布槽位和 generation。

同一函数，第 1/2 段。

```c
static int tu_gpuva_reserve_inner(TuTask *owner, u64 context_handle,
                                  u64 requested, u64 bytes, u64 *address
#if TU_UNIT >= 29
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
#if TU_UNIT >= 29
    free_slot->pool = pool;
#endif
    *address = candidate;
    return TU_UAPI_OK; /* The reservation holds the acquired Context ref. */
}
```

成功区间记录所属 Context 和设备，用作后续映射取得的边界。失败不占用 VA 表槽，也不留下可被旧句柄复用的半记录。Pool 私有保留在高单元版本门控内。

### GPU VM 内部映射

`kernel/gpu_vm.c` 的 `tu_gpu_vm_map_inner` 先取得 Context、VA 和 BO 引用，并检查整段范围与权限；身份不符时不能写任何 PTE。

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
#if TU_UNIT >= 17
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
#endif
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_UNIT >= 17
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
#if TU_UNIT >= 29
    recover = recover && !space->pool_touched;
#endif
    if (space->unsafe || space->poisoned ||
        (space->allocated && space->context != context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#if TU_UNIT >= 21
    if (!module_private &&
        tu_stream_device_busy(tu_context_device(context))) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        if (!tu_vm_mappings[i].active) {
            mapping = &tu_vm_mappings[i];
            break;
        }
```

映射前取得 Context、VA 与 BO 的相应引用，并检查完整范围和权限。只看首字节会让末页落到另一对象或空洞；任何身份不符在写 PTE 前返回。私有 Module/Pool 映射门禁是当前文件的后继分支。

同一函数，第 2/3 段。

```c
    }
    if (!mapping) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
#if TU_UNIT >= 29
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
#if TU_UNIT >= 29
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
#if TU_UNIT >= 29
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
    status = tu_vm_check_tables(space, address, bytes, physical,
                                permissions, true, recover);
    if (status == TU_UAPI_OK) {
        status = tu_vm_disable(space);
        if (status == TU_UAPI_OK)
```

写页表前确认旧配置静止，分配或清理目标表页，并用 BO 物理 backing 构造叶 PTE。DMA 写成功只证明候选页内容就绪，还需配置发布和失效才能让 Worker 使用新根。失败时分清尚未发布与设备静止未知，后者不能释放仍可被访问的页。

同一函数，第 3/3 段。

```c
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
#if TU_UNIT >= 20
    mapping->module_private = module_private;
#else
    (void)module_private;
#endif
#if TU_UNIT >= 29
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
#if TU_UNIT >= 20
        mapping->module_private = module_private;
#endif
#if TU_UNIT >= 29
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

成功发布后才把映射加入软件账本并保留对象租约。失败路径按实际取得顺序退引用，不能以“未增加用户可见句柄”为由丢弃页表 backing。当前版本额外资源 hold 条件不倒算为 U14 已有能力。

### VM 配置发布

`kernel/gpu_vm.c` 的 `tu_vm_publish` 要在旧页表访问静止后写入候选 ROOT 和 GENERATION，并确认控制位与失效动作才算发布完成。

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

`kernel/gpu_vm.c` 的 `tu_gpu_vm_unmap_inner` 只接受同 owner、同 Context 的完整映射，设备仍可能访问旧页表时不会回收 backing。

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
#if TU_UNIT >= 17
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
#endif
    status = tu_context_resolve(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_UNIT >= 17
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
#if TU_UNIT >= 20
    if (mapping->module_private != module_private)
        return TU_UAPI_BUSY;
#else
    (void)module_private;
#endif
#if TU_UNIT >= 29
    if (mapping->pool != pool_token)
        return TU_UAPI_BUSY;
#else
    (void)pool_token;
#endif
    space = &tu_vm_spaces[tu_context_slot(context)];
#if TU_UNIT >= 29
    recover = recover && !space->pool_touched;
#endif
    if (!space->allocated || space->unsafe)
        return TU_UAPI_EXECUTION;
#if TU_UNIT >= 21
    if (!module_private &&
        tu_stream_device_busy(tu_context_device(context)))
        return TU_UAPI_BUSY;
#endif
#if TU_UNIT >= 26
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

以下四条命令分别验收 reference 与自行实现的 development 的单卡、六卡。每次运行以当次源码、设备配置和客体标记组成独立证据；development 的结果须由其实际运行取得。

```sh
make -C examples/tutorial run UNIT=14 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=14 PROFILE=reference DEVICES=6
make -C examples/tutorial run UNIT=14 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=14 PROFILE=development DEVICES=6
```

内核映射发布和设备逐次翻译是两个检查点：前者确定 Context 的 PTE 及代际，后者决定每次取指、读写是否可访问。U14 的故障字段与 completed fence 必须把权限拒绝同成功退休分开；[U15](../part-04-vm-context-management/15-context-tlb.md) 在这套 walker 上增加按范围失效的 TLB，使未改动页保留稳态命中。

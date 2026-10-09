# U16：用影子页表发布有界 VM_BIND 批次

U15 已能对 Context 的页表变更做定向失效；U16 将最多八条 MAP、UNMAP、PROTECT 整理为一次私有 VM_BIND。普通语法或对象预检失败时，既有页表根与映射表都不应先发生部分变更。通过预检后在另一份显存页表构造候选，设备静止且 DMA 完成才发布新根。

`gpu_vm.c` 持有批次候选与影子页表，`uapi.c` 负责受检请求复制，`task.c` 负责 owner 退出清理；固定 `u16.c` 和前驱 `tlb_probe.S` 核对发布前后可见性。U16 构建只启用当前 `TU_UNIT` 范围内的分支，后续资源类型虽在同名文件中，不能参与本章的批次结果。读者沿预检、shadow 构造、设备 quiet、根发布和引用转移的顺序核对这些函数。

## 源码文件与输入边界

`gpu_vm.c` 持有批次候选、影子页表和发布状态，`uapi.c` 只负责受信复制与返回，`task.c` 收口 owner 资源。以下当前文件可用于核对未展开的结构和辅助函数。

- `kernel/gpu_vm.h`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpu_vm.h>`
- `kernel/gpu_vm.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/gpu_vm.c>`
- `kernel/uapi.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/uapi.c>`
- `kernel/task.c`：{download}`完整源码 <../../examples/tutorial/reference/kernel/task.c>`

私有请求结构在仓库 `support/tu_uapi.h` 中定义；本页不重新发明操作号，也不把设备页表协议解释成 CUDA 或 Linux ABI。参考源码含 U17 以后条件分支，U16 只启用其自身 `TU_UNIT` 范围。

## 非法批次拒绝

语法检查不获取 BO，也不 DMA 写 PTE；它先把整批操作的相互关系变成可判定条件。对象预检随后取得保活引用，仍不能动已发布页表。

### VM 地址范围校验

`kernel/gpu_vm.c` 的 `tu_vm_valid_range` 先拒绝零长度、未按 64 KiB 对齐或越过 32 位 GPUVA 上限的请求，后续还需核对对象归属。

```c
static bool tu_vm_valid_range(u64 address, u64 bytes)
{
    return bytes && !(address & (TU_VM_PAGE_BYTES - 1U)) &&
           !(bytes & (TU_VM_PAGE_BYTES - 1U)) &&
           address >= TU_VM_PAGE_BYTES &&
           address < 0x100000000ULL &&
           bytes <= 0x100000000ULL - address;
}
```

VA 与长度必须非零、64 KiB 对齐，并处在设备的 32 位 GPUVA 范围内。这个检查只建立地址边界，不证明该范围已经分配或有映射。后续对象查找仍需结合 owner、Context 和完整跨度。

### VM 绑定语法校验

`kernel/gpu_vm.c` 的 `tu_vm_bind_syntax` 区分 MAP、UNMAP 和 PROTECT 的字段要求，并拒绝同批操作中互相重叠的区间。

```c
static int tu_vm_bind_syntax(const TuVmBindOp *ops, u32 count)
{
    for (u32 opno = 0; opno < count; ++opno) {
        const TuVmBindOp *op = &ops[opno];
        u32 valid = TU_VM_ACCESS_R | TU_VM_ACCESS_W | TU_VM_ACCESS_X;

        if (op->reserved || !tu_vm_valid_range(op->address, op->bytes) ||
            (op->permissions & ~valid))
            return TU_UAPI_INVALID;
        for (u32 prior = 0; prior < opno; ++prior) {
            u64 first = ops[prior].address;
            u64 last = first + ops[prior].bytes;

            if (op->address < last && first < op->address + op->bytes)
                return TU_UAPI_INVALID;
        }
        if (op->operation == TU_VM_BIND_MAP) {
            if (!op->permissions || !op->bo_handle)
                return TU_UAPI_INVALID;
        } else if (op->operation == TU_VM_BIND_UNMAP) {
            if (op->permissions || op->bo_handle || op->bo_offset)
                return TU_UAPI_INVALID;
        } else if (op->operation == TU_VM_BIND_PROTECT) {
            if (!op->permissions || op->bo_handle || op->bo_offset)
                return TU_UAPI_INVALID;
        } else {
            return TU_UAPI_INVALID;
        }
    }
    return TU_UAPI_OK;
}
```

每条操作检查 reserved、范围、权限位及本批内的半开区间重叠。MAP 必须提供 BO 与非零权限，UNMAP 则不能夹带 BO 或新权限；PROTECT 只改变已有映射权限。任一条不符直接 INVALID，此时还没有取得或修改可见映射。

### VM 绑定准备

`kernel/gpu_vm.c` 的 `tu_vm_bind_prepare` 为 MAP 取得 BO 与 GPUVA 引用；UNMAP 和 PROTECT 则必须匹配现有完整映射。

同一函数，第 1/2 段。

> **示意片段**：说明 VM_BIND prepare 在 shadow 中校验新映射并保留旧状态。

```c
static int tu_vm_bind_prepare(TuTask *owner, u64 handle,
                              const TuVmBindOp *ops, u32 count,
                              TuContext *context)
{
    /* Validate referenced objects in caller order before changing the image. */
    for (u32 opno = 0; opno < count; ++opno) {
        const TuVmBindOp *op = &ops[opno];
        TuVmMapping *match = NULL;
        int status;

        if (op->operation == TU_VM_BIND_MAP) {
            TuVmBindPending *pending = &tu_vm_bind_pending[opno];

            status = tu_bo_map_acquire(owner, handle, op->bo_handle,
                                       op->bo_offset, op->bytes,
                                       &pending->bo, &pending->physical);
            if (status != TU_UAPI_OK)
                return status;
            status = tu_gpuva_map_acquire(owner, handle, op->address,
                                          op->bytes, &pending->range);
            if (status != TU_UAPI_OK) {
                tu_bo_map_release(pending->bo);
                *pending = (TuVmBindPending){0};
                return status;
            }
            pending->active = true;
            continue;
        }
        for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
            TuVmMapping *entry = &tu_vm_mappings[i];

            if (entry->active && entry->context == context &&
                entry->address == op->address &&
                entry->bytes == op->bytes)
                match = entry;
        }
        if (!match)
            return TU_UAPI_INVALID;
#if TU_UNIT >= 20
        if (match->module_private)
            return TU_UAPI_BUSY;
#endif
#if TU_UNIT >= 29
        if (match->pool)
            return TU_UAPI_BUSY;
#endif
    }
    memcpy(tu_vm_bind_result, tu_vm_mappings, sizeof(tu_vm_mappings));
    /* The syntax pass rejects overlapping operations, so slot edits commute. */
    for (u32 opno = 0; opno < count; ++opno) {
        const TuVmBindOp *op = &ops[opno];

        if (op->operation != TU_VM_BIND_MAP) {
            for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
                TuVmMapping *entry = &tu_vm_bind_result[i];
```

MAP 先取得 BO backing 与 GPUVA 区间引用，两者缺一时立即退还本条临时获取。UNMAP、PROTECT 必须准确匹配同一 Context 的完整已有映射，不接受只碰其中一页的模糊更新。后续阶段的私有 Module/Pool token 门禁在条件编译中追加，U16 不能把它们当成本章已有能力。

同一函数，第 2/2 段。

```c
                if (!entry->active || entry->context != context ||
                    entry->address != op->address ||
                    entry->bytes != op->bytes)
                    continue;
                if (op->operation == TU_VM_BIND_UNMAP)
                    entry->active = false;
                else
                    entry->permissions = op->permissions;
                break;
            }
        }
    }
    for (u32 opno = 0; opno < count; ++opno) {
        const TuVmBindOp *op = &ops[opno];

        if (op->operation != TU_VM_BIND_MAP)
            continue;
        for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
            TuVmMapping *entry = &tu_vm_bind_result[i];
            TuVmBindPending *pending = &tu_vm_bind_pending[opno];

            if (entry->active)
                continue;
            *entry = (TuVmMapping){context, pending->bo, pending->range,
                                    op->address, op->bytes,
                                    pending->physical, op->permissions,
                                    owner->slot, owner->generation, true};
            tu_vm_bind_new[i] = true;
            *pending = (TuVmBindPending){0};
            break;
        }
        if (tu_vm_bind_pending[opno].active)
            return TU_UAPI_NO_MEMORY;
    }
    return TU_UAPI_OK;
}
```

完成对象检查后，代码复制现有映射表到候选数组，再按整批操作改变候选内容。已预检无重叠，故不依赖请求顺序产生隐藏的交叉覆盖；新 MAP 只落到空槽。若候选槽不足，返回 NO_MEMORY 并由外层退回尚未发布的引用，旧映射表仍可见。

### VM 绑定待提交项释放

`kernel/gpu_vm.c` 的 `tu_vm_bind_release_pending` 在批次失败时退还尚未发布的 BO、GPUVA 引用并清槽，避免下批误用临时对象。

```c
static void tu_vm_bind_release_pending(void)
{
    for (u32 i = 0; i < TU_VM_BIND_MAX_OPS; ++i) {
        if (!tu_vm_bind_pending[i].active)
            continue;
        tu_bo_map_release(tu_vm_bind_pending[i].bo);
        tu_gpuva_map_release(tu_vm_bind_pending[i].range);
        tu_vm_bind_pending[i] = (TuVmBindPending){0};
    }
}
```

批次失败时逐项释放已经取得的 BO 与 GPUVA 映射引用。槽位清零防止下一批误把上次失败的对象当成有效预留。它只处理未发布临时引用，不可拿来撤销设备可能仍在访问的影子页表。

## 构造影子页表与发布根

真正的改变先落入影子空间的 PTE 页，再通过设备配置切根。单个 DMA 成功只表示该页内容已写入，不能提前宣称整个批次原子可见。

### VM 静止检查

`kernel/gpu_vm.c` 的 `tu_vm_quiet` 在改页表前检查 Ring 与 Context 活动状态；无法证明旧翻译已停止时禁止回收旧表。

```c
static int tu_vm_quiet(TuVmSpace *space)
{
    TuRing *ring = tu_bo_device_ring(space->device);
    volatile u32 *regs = tu_vm_regs(space->device);

    if (!ring || !regs ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
            ring->generation)
        return TU_UAPI_STALE;
    if (regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
        return TU_UAPI_EXECUTION;
    for (u32 spins = 0; spins < 20000000U; ++spins) {
        if (regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
            return TU_UAPI_EXECUTION;
        if (regs[GPGPU_REG_RING_HEAD / sizeof(u32)] ==
                regs[GPGPU_REG_RING_TAIL / sizeof(u32)] &&
            !(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
              GPGPU_STATUS_BUSY)) {
            mmio_acquire();
            return TU_UAPI_OK;
        }
    }
    return TU_UAPI_BUSY;
}
```

页表更新前检查设备 Ring、Context 活动与错误状态，使旧翻译不再被执行。发现不可证明静止时返回错误而不回收旧页表。较高阶段还加入更多引擎或窗口条件，本章仍以实际编译分支为准。

### VM 资源预留

`kernel/gpu_vm.c` 的 `tu_vm_reserve` 为影子页表和 DMA bounce 页分配独立 backing，失败时让外层知道哪些资源需要回滚。

```c
static int tu_vm_reserve(TuVmSpace *space, TuContext *context)
{
    TuRing *ring;
    u32 device = tu_context_device(context);
    u32 generation;
    int status;

    if (device >= tu_device_count || space->allocated)
        return TU_UAPI_INVALID;
    ring = tu_bo_device_ring(device);
    if (!ring || tu_vm_last_generation[device] == ~0U)
        return TU_UAPI_NO_MEMORY;
    status = tu_bo_backing_alloc(device, TU_VM_PT_BYTES, &space->root);
    if (status != TU_UAPI_OK)
        return status;
    if (dma_alloc_pages(0, &space->bounce) != 0) {
        tu_bo_backing_free(device, space->root, TU_VM_PT_BYTES);
        space->root = 0;
        return TU_UAPI_NO_MEMORY;
    }
    space->context = context;
    space->device = device;
    space->allocated = true;
    generation = ++tu_vm_last_generation[device];
    space->generation = generation;
#if TU_UNIT >= 26
    space->device_generation = ring->generation;
#endif
    return TU_UAPI_OK;
}
```

影子页表占用独立显存 backing 与受信 DMA bounce 页，不覆盖当前根。分配失败时要区分根本未得到资源与已有部分资源，以便外层精确回滚。页表容量有界，不能把候选映射数量当成无限动态增长。

### VM 初始化

`kernel/gpu_vm.c` 的 `tu_vm_initialize` 先清零影子表，再允许写入候选映射；清零失败不能继续切换设备页表根。

```c
static int tu_vm_initialize(TuVmSpace *space, bool recover)
{
    int status;

    if (!space->allocated || !space->bounce.cpu_addr)
        return TU_UAPI_INVALID;
    memset(space->bounce.cpu_addr, 0, TU_DMA_PAGE_BYTES);
    for (u64 at = 0; at < TU_VM_PT_BYTES; at += TU_DMA_PAGE_BYTES) {
        status = tu_vm_dma_page(space, space->root + at, false, recover);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}
```

初始化先把影子页表页清到可判定状态，再准备写候选映射。错误恢复是否允许 Reset 由传入的 recover 策略约束，不由分配函数擅自决定。任何清零失败都阻止后面的根发布。

### VM 页表检查

`kernel/gpu_vm.c` 的 `tu_vm_check_tables` 在写叶 PTE 前确认目标表页确实存在，让软件候选映射对应到显存页表布局。

```c
static int tu_vm_check_tables(TuVmSpace *space, u64 address, u64 bytes,
                              u64 physical, u32 permissions, bool install,
                              bool recover)
{
    u64 end = address + bytes;

    for (u64 va = address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;
        int status = tu_vm_dma_page(space, table, true, recover);

        if (status != TU_UAPI_OK)
            return status;
        if (next > end)
            next = end;
        for (u64 page = va; page < next; page += TU_VM_PAGE_BYTES) {
            u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
            u8 *at = (u8 *)space->bounce.cpu_addr + l2 * sizeof(u64);
            u64 observed = tu_vm_load_le64(at);
            u64 wanted = tu_vm_leaf(physical + page - address,
                                     permissions);

            if (install ? observed != 0 : observed != wanted)
                return TU_UAPI_INVALID;
        }
        va = next;
    }
    return TU_UAPI_OK;
}
```

写 PTE 前检查目标页表结构与本次 VA 所在表页是否存在。它将显存页表的实际布局与软件候选映射对应，避免只更新软件数组。失败会让外层保留或回收影子资源，不能触碰当前有效根。

### VM 页表写入

`kernel/gpu_vm.c` 的 `tu_vm_write_tables` 为候选映射逐页生成带权限的叶 PTE，并通过受信 DMA 写到影子表；中途失败不能发布新根。

```c
static int tu_vm_write_tables(TuVmSpace *space, u64 address, u64 bytes,
                              u64 physical, u32 permissions, bool install,
                              bool recover)
{
    u64 end = address + bytes;

    for (u64 va = address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
        u64 next = ((va >> 24) + 1U) << 24;
        int status = tu_vm_dma_page(space, table, true, recover);

        if (status != TU_UAPI_OK)
            return status;
        if (next > end)
            next = end;
        for (u64 page = va; page < next; page += TU_VM_PAGE_BYTES) {
            u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
            u8 *at = (u8 *)space->bounce.cpu_addr + l2 * sizeof(u64);
            u64 entry = install ?
                        tu_vm_leaf(physical + page - address,
                                    permissions) : 0;

            tu_vm_store_le64(at, entry);
        }
        status = tu_vm_dma_page(space, table, false, recover);
        if (status != TU_UAPI_OK)
            return status;
        va = next;
    }
    if (!install)
        return TU_UAPI_OK;
    if (tu_vm_dma_page(space, space->root, true, recover) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    for (u64 va = address; va < end;) {
        u32 l1 = (u32)(va >> 24);
        u8 *at = (u8 *)space->bounce.cpu_addr + l1 * sizeof(u64);
        u64 entry = (space->root + TU_VM_TABLE_ALIGN * (1U + l1)) |
                    TU_VM_PTE_VALID;

        tu_vm_store_le64(at, entry);
        va = ((va >> 24) + 1U) << 24;
    }
    return tu_vm_dma_page(space, space->root, false, recover);
}
```

对候选映射逐页写入带 R/W/X 权限的叶 PTE，并经受信 DMA 提交到影子页表。目标地址和物理 backing 同步从已预检映射取得，不凭裸 VA 猜测 owner。中途 DMA 失败不发布候选根，外层必须再判断设备是否确已静止。

### VM 绑定发布

`kernel/gpu_vm.c` 的 `tu_vm_bind_publish` 在设备确认禁用旧配置后写 ROOT、GENERATION 与 CONTROL，成功才替换 Context 的软件映射表。

```c
static int tu_vm_bind_publish(TuVmSpace *space)
{
    volatile u32 *regs = tu_vm_regs(space->device);
    u32 slot = tu_context_slot(space->context);
    u32 serial;

    if (tu_vm_quiet(space) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_SELECT / sizeof(u32)] = slot;
    regs[TU_REG_VM_ROOT_LO / sizeof(u32)] = (u32)space->root;
    regs[TU_REG_VM_ROOT_HI / sizeof(u32)] = (u32)(space->root >> 32);
    regs[TU_REG_VM_GENERATION / sizeof(u32)] = space->generation;
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] != slot ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != (u32)space->root ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != (u32)(space->root >> 32) ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
        return TU_UAPI_EXECUTION;
    serial = regs[TU_REG_VM_INVALIDATE / sizeof(u32)];
    if (serial == ~0U)
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_INVALIDATE / sizeof(u32)] = TU_VM_INVALIDATE_CONTEXT;
    mmio_mb();
    if (regs[TU_REG_VM_INVALIDATE / sizeof(u32)] != serial + 1U ||
        regs[TU_REG_VM_SELECT / sizeof(u32)] != slot ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != (u32)space->root ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != (u32)(space->root >> 32) ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation ||
        regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0 ||
        regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)])
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = TU_VM_CONTROL_ENABLE;
    mmio_mb();
    if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != TU_VM_CONTROL_ENABLE ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != space->generation)
        return TU_UAPI_EXECUTION;
    space->enabled = space->configured = true;
    return TU_UAPI_OK;
}
```

切根前禁用目标配置并核设备响应，随后写 ROOT、GENERATION 与 CONTROL，触发可观察失效。新根发布成功后才能把候选映射表替换到 Context 软件状态。失败路径保留原根或 unsafe 影子，绝不把只写了一部分的 PTE 冒称原子绑定。

## 批次执行、回滚与对象寿命

执行入口将校验、分配、写 PTE、切根和旧资源回收串成有序状态机。关键区别是“尚未发布可回滚”和“设备访问是否已确认结束”，后者不明时必须留住资源。

### VM 绑定执行

`kernel/gpu_vm.c` 的 `tu_vm_bind_execute` 先保证影子空间静止，再分配、清零并写完候选页表，旧根在发布前仍保持有效。

同一函数，第 1/3 段。

```c
static int tu_vm_bind_execute(TuTask *owner, u64 context_handle,
                              TuContext *context, bool reserved)
{
    TuVmSpace *old = &tu_vm_spaces[tu_context_slot(context)];
    TuVmSpace *shadow = &tu_vm_bind_shadow;
    bool updating = false;
#if TU_UNIT >= 29
    bool recover = !shadow->pool_touched;
#else
    bool recover = true;
#endif
    int status;

    status = tu_vm_quiet(shadow);
    if (status != TU_UAPI_OK) {
#if TU_UNIT >= 17
        if (reserved && shadow->allocated) {
            if (tu_bo_backing_free(shadow->device, shadow->root,
                                    TU_VM_PT_BYTES) != TU_UAPI_OK)
                panic("tutorial unused shadow release failed");
            dma_free_pages(&shadow->bounce);
        }
#else
        (void)reserved;
#endif
        goto rollback;
    }
    if (!reserved) {
        status = tu_vm_reserve(shadow, context);
        if (status != TU_UAPI_OK && !shadow->allocated)
            goto rollback;
        if (status != TU_UAPI_OK)
            goto failed_update;
    }
    status = tu_vm_initialize(shadow, recover);
    if (status != TU_UAPI_OK)
        goto failed_update;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
        TuVmMapping *mapping = &tu_vm_bind_result[i];

        if (!mapping->active || mapping->context != context)
            continue;
        status = tu_vm_write_tables(shadow, mapping->address,
                                     mapping->bytes, mapping->physical,
                                     mapping->permissions, true, recover);
        if (status != TU_UAPI_OK)
            goto failed_update;
    }
    /* A reset during DMA makes the original owner epoch unusable. */
    {
        TuContext *current;
```

执行先要求影子空间安静，再分配并清零完整页表 backing。所有候选映射都以相同 Context 和权限写入影子页；某一页 DMA 失败就转向失败处理。旧根在此阶段仍服务当前映射，不受半成品 PTE 影响。

同一函数，第 2/3 段。

```c
        status = tu_context_acquire(owner, context_handle, &current);
        if (status != TU_UAPI_OK)
            goto failed_update;
        tu_context_put(current);
    }
    status = tu_vm_disable(shadow);
    if (status != TU_UAPI_OK)
        goto failed_update;
    updating = true;
    status = tu_vm_bind_publish(shadow);
    if (status != TU_UAPI_OK)
        goto failed_update;
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
#if TU_UNIT >= 17
        if (!tu_vm_bind_new[i] &&
            (!tu_vm_mappings[i].active ||
             tu_vm_mappings[i].context != context))
            continue; /* Other Tasks can retire their own Context meanwhile. */
#endif
        if (tu_vm_mappings[i].active &&
            (!tu_vm_bind_result[i].active || tu_vm_bind_new[i]))
            tu_vm_release_mapping(&tu_vm_mappings[i]);
        tu_vm_mappings[i] = tu_vm_bind_result[i];
    }
    {
        TuVmSpace replaced = *old;

        *old = *shadow;
        *shadow = (TuVmSpace){0};
        if (replaced.allocated) {
            /* Both roots are now quiet; old PTE storage owns no live map. */
            if (tu_bo_backing_free(replaced.device, replaced.root,
                                    TU_VM_PT_BYTES) != TU_UAPI_OK) {
                tu_vm_bind_retired = replaced;
                old->unsafe = true;
                status = TU_UAPI_EXECUTION;
            } else {
                dma_free_pages(&replaced.bounce);
            }
        }
    }
    tu_vm_bind_busy = status != TU_UAPI_OK;
    return status;
```

写完后重新取得 Context 以确认 owner epoch 没被并发 Reset 改掉，随后禁用旧配置并发布候选根。只有成功切根，软件映射数组才批量换成候选表。旧页表在双根都已静止时释放；释放失败会保留 retired 记录并把状态标 unsafe。

同一函数，第 3/3 段。

```c
failed_update:
    old->poisoned = true;
    if (shadow->allocated) {
        if (tu_vm_disable(shadow) != TU_UAPI_OK ||
            tu_vm_quiet(shadow) != TU_UAPI_OK)
            shadow->unsafe = true;
    }
    if (shadow->unsafe) {
        /* Keep shadow PT, bounce, and provisional refs in static storage. */
        old->unsafe = true;
        return TU_UAPI_EXECUTION;
    }
    if (shadow->allocated) {
        if (tu_bo_backing_free(shadow->device, shadow->root,
                                TU_VM_PT_BYTES) != TU_UAPI_OK) {
            old->unsafe = true;
            return TU_UAPI_EXECUTION;
        }
        dma_free_pages(&shadow->bounce);
        *shadow = (TuVmSpace){0};
    }
    if (updating && old->allocated &&
        tu_vm_disable(old) != TU_UAPI_OK) {
        old->unsafe = true;
        return TU_UAPI_EXECUTION;
    }
rollback:
    tu_vm_bind_release_pending();
    for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
        if (tu_vm_bind_new[i])
            tu_vm_release_mapping(&tu_vm_bind_result[i]);
    *shadow = (TuVmSpace){0};
    tu_vm_bind_busy = false;
    return status;
}
```

失败处理区分 shadow 可以安全释放与 quiet 无法证明两种情况。后者保留页表、bounce 和临时对象引用，返回 EXECUTION 而不复用显存。只有确认未发布且资源可回收时才退 pending 引用、释放新映射并清 busy；普通 INVALID 不应污染旧 Context。

### GPU VM 绑定入口

`kernel/gpu_vm.c` 的 `tu_gpu_vm_bind` 在取得 Context 强引用后检查整批语法和空间状态，再进入对象准备与影子页表执行。

```c
int tu_gpu_vm_bind(TuTask *owner, u64 context_handle,
                   const TuVmBindOp *ops, u32 count)
{
    TuContext *context;
    TuVmSpace *old;
    int status;

    if (!owner || !ops || !count || count > TU_VM_BIND_MAX_OPS)
        return TU_UAPI_INVALID;
    status = tu_vm_bind_syntax(ops, count);
    if (status != TU_UAPI_OK)
        return status;
    if (tu_vm_bind_busy)
        return TU_UAPI_BUSY;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
#if TU_UNIT >= 17
    if (tu_gpu_vm_external_busy(context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    old = &tu_vm_spaces[tu_context_slot(context)];
    if (old->unsafe || old->poisoned ||
        (old->allocated && old->context != context)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#if TU_UNIT >= 21
    if (tu_stream_device_busy(tu_context_device(context))) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
#endif
    tu_vm_bind_busy = true;
    memset(tu_vm_bind_new, 0, sizeof(tu_vm_bind_new));
    memset(tu_vm_bind_pending, 0, sizeof(tu_vm_bind_pending));
    status = tu_vm_bind_prepare(owner, context_handle, ops, count, context);
    if (status != TU_UAPI_OK) {
        tu_vm_bind_release_pending();
        for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i)
            if (tu_vm_bind_new[i])
                tu_vm_release_mapping(&tu_vm_bind_result[i]);
        tu_vm_bind_busy = false;
        tu_context_put(context);
        return status;
    }
    tu_vm_bind_shadow = (TuVmSpace){.context = context,
                                   .device = tu_context_device(context)};
#if TU_UNIT >= 29
    tu_vm_bind_shadow.pool_touched = old->pool_touched;
#endif
    status = tu_vm_bind_execute(owner, context_handle, context, false);
    tu_context_put(context);
    return status;
}
```

公开受信入口先检查批次数量和语法，再取得 Context 强引用并拒绝已 unsafe、poisoned 或忙碌的空间。它调用对象准备与影子执行，但不让 UAPI 直接操作设备根寄存器。返回前配对释放 Context；较高阶段的外部工作 hold 条件由版本门控加入。

### 任务释放

`kernel/task.c` 的 `tu_task_release` 按资源依赖检查 Task 的异步对象；任一设备引用仍忙时不能提前归还用户页。

同一函数，第 1/2 段。

> **示意片段**：说明 Task 退出先取消排队工作，再等待引用归零并回收资源。

```c
void tu_task_release(TuTask *task)
{
    if (!task)
        return;
#if TU_UNIT >= 21
    /* No owner may release CPU pages while either Task still owns a Job. */
    for (u32 slot = 0; slot < TU_TASK_CAPACITY; ++slot)
        if (!tu_stream_owner_quiet(&tu_tasks[slot]))
            panic("tutorial peer Stream cleanup not quiet");
#endif
#if TU_UNIT >= 20
    if (tu_bo_owner_preflight(task) != TU_UAPI_OK)
        panic("tutorial private DMA remains unquiet");
#endif
#if TU_UNIT >= 18
    /* Borrowed handles do not replace the real per-object owner teardown. */
    while (task->current_depth)
        task->current_contexts[--task->current_depth] = 0;
#endif
#if TU_UNIT >= 17
    if (tu_gpu_vm_async_cancel_owner(task) != TU_UAPI_OK)
        panic("tutorial async bind cleanup not quiet");
#if TU_UNIT >= 22
    if (tu_event_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Event cleanup not quiet");
#endif
#if TU_UNIT >= 21
    if (tu_stream_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Stream cleanup not quiet");
#endif
#if TU_UNIT >= 24
    if (tu_pin_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial host pin cleanup not quiet");
#endif
#if TU_UNIT >= 20
    if (tu_module_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Module cleanup not quiet");
#endif
    if (tu_fence_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial fence cleanup not quiet");
#endif
#if TU_UNIT >= 29
    if (tu_pool_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial Pool cleanup not quiet");
#endif
#if TU_UNIT >= 14
    if (tu_gpu_vm_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial GPUVM owner cleanup not quiet");
#endif
#if TU_UNIT >= 13
    if (tu_gpuva_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial GPUVA owner cleanup still referenced");
#endif
#if TU_UNIT >= 12
    if (tu_bo_drop_owner(task) != TU_UAPI_OK)
        panic("tutorial BO owner cleanup not quiet");
#endif
#if TU_UNIT >= 11
    tu_context_drop_owner(task);
#endif
```

Task 退出先撤销或等待它拥有的异步对象，防止页表页在设备仍访问时被释放。多个 owner 资源类别按依赖关系检查，不允许跳过失败项继续假称清理成功。某一资源仍 BUSY 时，后续物理页不能提前归还分配器。

同一函数，第 2/2 段。

```c
#if TU_UNIT >= 19
    tu_primary_drop_owner(task);
#endif
#if TU_UNIT >= 24
    for (u32 i = 0; i < TU_TASK_PAGE_LIMIT; ++i)
        if (task->pin_refs[i])
            panic("tutorial Task page remains pinned");
#endif
    while (task->page_count)
        dma_free_pages(&task->pages[--task->page_count]);
    task->user_table.root_ppn.value = 0;
    task->trap = NULL;
    task->state = TU_TASK_UNUSED;
}
```

确认资源安静后才检查用户页 pin 引用，再归还 ELF、栈和页表物理页。后一代新增的 Stream、Pool 清理分支保留在当前文件，但 U16 只编入此前已存在的资源类别。当前参考文件的条件编译必须按 stage 解读，不能把后续资源错误码投射回 U16。

## 请求入口与故障边界

用户请求只携带有界的批次数组，内核须先完整复制并按声明的请求长度检查。固定测试把第二条故意弄错，证明第一条没有先被写进可见设备页表。

### VM 绑定请求

`kernel/uapi.c` 的 `tu_vm_bind_request` 将有界操作数组从用户页完整复制到内核，随后才调用受信 VM_BIND 状态机。

```c
static TuS64 tu_vm_bind_request(TuTask *task, u64 address)
{
    TuVmBind request;
    TuVmBindOp operations[TU_VM_BIND_MAX_OPS];

    if (tu_copy_from_user(&task->user_table, &request, address,
                          sizeof(request)) != 0)
        return TU_UAPI_FAULT;
    if (!tu_header_valid(&request.header, sizeof(request)) ||
        request.flags || !request.count ||
        request.count > TU_VM_BIND_MAX_OPS)
        return TU_UAPI_INVALID;
    if (tu_copy_from_user(&task->user_table, operations,
                          request.operations,
                          request.count * sizeof(operations[0])) != 0)
        return TU_UAPI_FAULT;
    return tu_gpu_vm_bind(task, request.context, operations,
                          request.count);
}
```

分发入口检查输入长度、可读映射和有界 operation 数量，再将整个私有请求复制到内核局部对象。只有检查通过才调用受信 VM_BIND 状态机，返回值按 UAPI 合同回写。用户指针不能成为设备直接读取的 PTE 来源。

### VM 停用

`kernel/gpu_vm.c` 的 `tu_vm_disable` 写 CONTROL 后还要读回确认禁用；设备未确认停止访问时，原 PTE backing 必须保留。

```c
static int tu_vm_disable(TuVmSpace *space)
{
    volatile u32 *regs = tu_vm_regs(space->device);
    u32 slot = tu_context_slot(space->context);

    if (slot >= TU_VM_MAX_CONTEXTS || !regs ||
        tu_vm_quiet(space) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_SELECT / sizeof(u32)] = slot;
    mmio_mb();
    if (regs[TU_REG_VM_SELECT / sizeof(u32)] != slot)
        return TU_UAPI_EXECUTION;
    regs[TU_REG_VM_CONTROL / sizeof(u32)] = 0;
    mmio_mb();
    if (regs[TU_REG_VM_CONTROL / sizeof(u32)] != 0)
        return TU_UAPI_EXECUTION;
    space->enabled = false;
    return TU_UAPI_OK;
}
```

设备切换根前先让当前页表配置停止接受新翻译，并读回确认禁用。写 CONTROL 返回不等于静止；失败时不能释放原来的 PTE backing。该入口也用于影子失败路径的受控收口。

### VM 静止或恢复

`kernel/gpu_vm.c` 的 `tu_vm_quiet_or_recover` 先寻求设备静止证据，必要恢复也受空间安全门禁约束，失败状态交给清理方处理。

```c
static int tu_vm_quiet_or_recover(TuVmSpace *space)
{
    TuRing *ring = tu_bo_device_ring(space->device);
    int status = tu_vm_quiet(space);

#if TU_UNIT >= 29
    if (space->pool_touched)
        return status;
#endif

    if ((status == TU_UAPI_STALE || status == TU_UAPI_EXECUTION) && ring &&
#if TU_UNIT >= 26
        tu_ring_recover(ring) == 0)
#else
        tu_ring_init(ring, &tu_devices[space->device],
                     TU_RING_OFFSET, TU_RING_ENTRIES) == 0)
#endif
        status = tu_vm_quiet(space);
    return status;
}
```

设备安静可证明时允许清理资源；若不能证明，恢复调用需遵守该空间的安全门禁。Reset 不是普通语法错误的回滚步骤，更不能在未知活动引用时隐式执行。失败会向对象清理方返回真实状态。

## 验证边界与复现

固定 `u16.c` 与两个 U 态 Task 检查批次成功、第二项失败的整批回滚、影子 PTE 发布和故障元数据。每张卡的映射、权限与结果必须由真实 `tlb_probe.S` 访存见证，不能只比较软件候选表。失败后旧映射还能读写，才说明未发生半批次可见。

四条命令分别是 reference 与自行实现的 development 在单卡、六卡上的直接运行。当前页面不再登记整文件 `tu-source` 载荷，历史 `replay_docs.py` 不能根据这些聚焦函数重建本章完整文件；下载的当前参考文件用于核对，其余开发代码须在同名 development 路径实现。旧测试证据只归旧冻结快照，新的页面与实现要以本次真实日志判断。

```sh
make -C examples/tutorial run UNIT=16 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=16 PROFILE=reference DEVICES=6
make -C examples/tutorial run UNIT=16 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=16 PROFILE=development DEVICES=6
```

U16 的批次接受至多八条 MAP、UNMAP、PROTECT，预检失败保留原根、映射表和引用；成功提交则在设备 quiet 后一次发布 shadow 根。发布后的 BO 与页表引用持续到设备不再访问旧版本。[U17](17-async-vm-bind.md) 把同一发布条件延伸为可等待输入 Fence 的异步操作，分开接受、发布与释放时点。

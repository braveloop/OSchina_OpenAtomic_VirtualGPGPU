# U32：Managed CPU 缺页与 D2H 回迁

[U31](31-managed-address-space.md) 已为每块 Managed allocation 建立同数值 CPU/GPU VA，CPU Sv39 指向 guest RAM，GPU 页表保留无效 Managed leaf。U32 处理 GPU 已持有数据后的 CPU load/store 缺页：先撤销 GPU 访问，等待相关工作静止，再以 D2H 搬回 64 KiB，发布 CPU PTE 并重试原指令。owner、故障地址和 `sepc` 绑定本次 Task，任何 DMA 或发布失败都保留可诊断的 backing/poison 状态。

本章运行后，系统新增以下能力：

- 将 CPU resident 的 64 KiB block 经真实 H2D DMA 发布给 GPU；
- GPU resident 期间撤销全部 16 个 CPU PTE；
- 捕获 U 态 load page fault 和 store page fault；
- 仅在命中当前 Task 的 Managed allocation 时处理 fault；
- 先撤销 GPU leaf，再执行 VRAM→RAM DMA；
- D2H 成功后安装 CPU PTE 并执行 `sfence.vma`；
- 保持 `sepc` 不变，使 `sret` 重试原来的 load/store；
- 数据迁移失败时不发布 CPU 映射，并将 block 置为 poisoned。

## 1. 运行本章程序

在仓库根目录执行：

```bash
make -C examples/tutorial run UNIT=32 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=32 PROFILE=reference DEVICES=6
```

单卡用于定位一个地址空间中的状态变化，六卡用于确认每张卡使用各自的 VRAM、GPU 页表和 Copy Engine。最终输出应包含：

```text
TU UNIT PASS unit=31
TU UNIT PASS unit=32
TU RUN PASS unit=32 profile=reference devices=1 markers=33 serial=...
TU RUN PASS unit=32 profile=reference devices=6 markers=33 serial=...
```

开发树使用同一条命令：

```bash
make -C examples/tutorial run UNIT=32 PROFILE=development DEVICES=1
```

本章涉及的主要路径为：

```text
examples/tutorial/development/kernel/managed.h
examples/tutorial/development/kernel/managed.c
examples/tutorial/development/kernel/trap.c
examples/tutorial/tests/units/u32.c
```

## 2. CPU缺页原因

GPU 获得 block 前，CPU 页表包含 16 个有效叶子：

```text
VA +  0 KiB → RAM +  0 KiB  V|U|R|W
VA +  4 KiB → RAM +  4 KiB  V|U|R|W
...
VA + 60 KiB → RAM + 60 KiB  V|U|R|W
```

RVOS 先删除这些 CPU PTE 并执行 `sfence.vma`，撤销 CPU 访问后才开始 H2D。传输成功后，GPU 页表发布 64 KiB leaf：

```text
CPU Sv39:  VA → invalid
GPU VM:    VA → VRAM | VALID | LEAF | R | W
```

U 态再次执行以下任一指令时，RISC-V 硬件无法从 Sv39 得到有效翻译：

> **示意片段**：示意 load page fault 从异常帧提取原因并进入 managed CPU fault 路径。

```asm
lw t0, 0(a0)       # scause = 13，load page fault
sw t0, 0(a0)       # scause = 15，store/AMO page fault
```

硬件保存三个关键值：

- `scause`：异常类型；
- `stval`：发生 fault 的虚拟地址；
- `sepc`：发生 fault 的指令地址。

RVOS 根据 `stval` 查找 Managed block。迁移完成后不增加 `sepc`，因此 `sret` 会重新执行同一条 load/store。第二次执行时，CPU PTE 已经恢复，访问可以正常完成。

## 3. 状态机

U32 使用四种 block 状态：

> **示意片段**：说明 managed residency 的 CPU/GPU/迁移/poison 状态转换。

```c
typedef enum TuManagedResidency {
    TU_MANAGED_CPU_RESIDENT = 1,
    TU_MANAGED_GPU_RESIDENT = 2,
    TU_MANAGED_MIGRATING_TO_CPU = 3,
    TU_MANAGED_POISONED = 4,
} TuManagedResidency;
```

CPU fault 路径的状态变化为：

```text
GPU_RESIDENT
    ↓ 撤销 GPU leaf + GPU range invalidate
MIGRATING_TO_CPU
    ↓ 16 × 4 KiB D2H DMA
    ↓ 安装 16 个 CPU Sv39 PTE + sfence.vma
CPU_RESIDENT
```

发生以下错误时进入 `POISONED`：

- GPU leaf 已撤销，但 D2H DMA 未完成；
- RAM 数据已经迁回，但 CPU PTE 无法完整安装；
- 映射状态与记录的 residency 不一致。

`POISONED` 不会被当作成功状态继续访问。这样可以避免一侧持有旧数据时，另一侧又获得有效映射。

## 4. GPU驻留状态

CPU fault 必须从真实 GPU resident 状态开始。`tu_managed_publish_gpu()` 先撤销 CPU PTE 并执行 `sfence.vma`，再将 64 KiB RAM 内容通过 H2D 传到 allocation 对应的 BO，最后发布 GPU leaf。CPU 访问在 H2D 开始前就已撤销；DMA 或发布失败时恢复 CPU mapping，无法安全恢复则进入 `POISONED`。

### 4.1 以页为单位提交 DMA

设备 DMA 描述符一次传输不跨 4 KiB guest page，因此 64 KiB block 被拆成 16 次传输：

> **示意片段**：说明 managed 页在 CPU 与 GPU 所有权转换时的 DMA 复制顺序。

```c
static int tu_managed_dma(TuManagedObject *object, bool from_vram)
{
    for (u64 offset = 0; offset < object->bytes;
         offset += TU_DMA_PAGE_BYTES) {
        TuBoTransfer transfer = {0};
        int status = tu_bo_transfer_begin(object->owner,
                                          object->context_handle,
                                          object->bo_handle, offset,
                                          object->ram->phys_addr + offset,
                                          TU_DMA_PAGE_BYTES, from_vram,
                                          &transfer);

        if (status != TU_UAPI_OK)
            return status;
        status = tu_bo_transfer_wait(&transfer);
        if (transfer.quiet)
            tu_bo_transfer_end(&transfer);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}
```

`from_vram` 的含义由设备 DMA ABI 固定：

```text
false：guest RAM → device VRAM
true ：device VRAM → guest RAM
```

每次传输都经历 submit、Fence wait 和引用释放。BO 在传输完成前保留 `transfer_refs`，所以 Free 或 Unmap 无法提前回收仍在使用的后备区。

### 4.2 发布 GPU ownership

核心顺序如下：

```c
int tu_managed_publish_gpu(TuTask *owner, u64 handle)
{
    TuManagedObject *object = tu_managed_owned(owner, handle);
    bool gpu_valid = false;
    bool managed_invalid = true;
    u64 physical = 0;
    bool gpu_published = false;
    int status;

    if (!object)
        return TU_UAPI_STALE;
    if (object->residency != TU_MANAGED_CPU_RESIDENT)
        return TU_UAPI_BUSY;
    /* Compatibility fixture: revoke CPU access before even the first DMA. */
    tu_managed_unmap_cpu(object);
    sfence_vma();
#if TU_UNIT >= 35
    object->residency = TU_MANAGED_MIGRATING_TO_GPU;
#endif
    status = tu_managed_dma(object, false);
    if (status != TU_UAPI_OK) {
        if (tu_managed_map_cpu(object) != TU_UAPI_OK)
            object->residency = TU_MANAGED_POISONED;
        else
            object->residency = TU_MANAGED_CPU_RESIDENT;
        return status;
    }
    status = tu_gpu_vm_managed_set_gpu(owner, object->context_handle,
                                       object->address, object->bytes, true);
    if (status == TU_UAPI_OK) {
        gpu_published = true;
        status = tu_gpu_vm_managed_state(owner, object->context_handle,
                                         object->address, object->bytes,
                                         &gpu_valid, &managed_invalid,
                                         &physical);
    }
    if (status != TU_UAPI_OK || !gpu_valid || managed_invalid ||
        physical != object->vram_physical) {
        if (gpu_published &&
            tu_gpu_vm_managed_set_gpu(owner, object->context_handle,
                                      object->address, object->bytes,
                                      false) != TU_UAPI_OK) {
            object->residency = TU_MANAGED_POISONED;
            return TU_UAPI_EXECUTION;
        }
        if (tu_managed_map_cpu(object) != TU_UAPI_OK)
            object->residency = TU_MANAGED_POISONED;
        return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
    }
    object->residency = TU_MANAGED_GPU_RESIDENT;
#if TU_UNIT >= 35
    object->migrated_pages = 0xffffU;
#endif
    return TU_UAPI_OK;
}
```

函数先检查 owner 和 `CPU_RESIDENT`，然后撤销 CPU PTE、执行 `sfence.vma`，使 H2D 从第一笔 DMA 起就没有可用的 CPU 映射。H2D 成功后才发布 GPU leaf，并读取状态核对有效位、Managed-invalid 标志和 VRAM 地址。DMA 失败时重建 CPU mapping；GPU leaf 发布或校验失败时，先把已发布的 leaf 恢复为无效 Managed marker，再重建 CPU mapping。若 leaf 无法安全撤销或 CPU mapping 无法恢复，对象进入 `POISONED`，不把失败当作所有权交接成功。

## 5. 按 fault 地址查找对象

`stval` 可能指向 block 中的任意字节，因此不能要求它等于 allocation 起始地址：

```c
static TuManagedObject *tu_managed_for_address(TuTask *owner, u64 address)
{
    if (!owner || address >= MAXVA)
        return NULL;
    for (u32 index = 0; index < TU_MANAGED_CAPACITY; ++index) {
        TuManagedObject *object = &tu_managed_objects[index];

        if (object->active && object->owner == owner &&
            address >= object->address &&
            address - object->address < object->bytes)
            return object;
    }
    return NULL;
}
```

查找同时核对 `owner`。另一个 Task 即使提交相同数值 VA，也不能迁移当前 Task 的数据。减法放在 `address >= object->address` 之后，可避免无符号下溢。

## 6. 撤销 GPU 映射

GPU resident block 的 leaf 形态为：

```text
VRAM offset | VALID | LEAF | READ | WRITE
```

CPU fault 处理先调用：

```c
status = tu_gpu_vm_managed_set_gpu(owner, object->context_handle,
                                   object->address, object->bytes,
                                   false);
```

该函数完成以下步骤：

1. 核对 mapping 属于当前 Task 和 Context；
2. 等待设备 ring 与 engine 安静；
3. 临时停用当前 GPU VM root；
4. 把有效 leaf 改为无效 Managed leaf；
5. 发布 GPU range invalidate；
6. 重新启用同一 Context 的页表根。

转换后的 leaf 保留 VRAM offset 和 `MANAGED` 标记，但清除 `VALID`：

```text
VRAM offset | MANAGED
```

此时新的 GPU load/store 无法继续使用该 block。只有在这一步成功后，才能开始覆盖 RAM 中的 CPU 副本。

## 7. 执行 D2H 并恢复 Sv39

完整处理函数如下：

> **示意片段**：说明 CPU fault 撤销 GPU 所有权、完成 D2H 后恢复 Sv39 映射。

```c
int tu_managed_cpu_fault(TuTask *owner, u64 address, bool write)
{
    TuManagedObject *object = tu_managed_for_address(owner, address);
    u64 unused = 0;
    bool contiguous = false;
    int status;

    (void)write;
    if (!object)
        return TU_UAPI_INVALID;
    if (object->residency == TU_MANAGED_CPU_RESIDENT) {
        if (PageTable_user_range(&owner->user_table, address, 1U,
                                 PTE_R | PTE_W, &unused,
                                 &contiguous) == 0)
            return TU_UAPI_OK;
        return tu_managed_map_cpu(object);
    }
    if (object->residency != TU_MANAGED_GPU_RESIDENT)
        return TU_UAPI_EXECUTION;

    status = tu_gpu_vm_managed_set_gpu(owner, object->context_handle,
                                       object->address, object->bytes,
                                       false);
    if (status != TU_UAPI_OK)
        return status;
    object->residency = TU_MANAGED_MIGRATING_TO_CPU;
    status = tu_managed_dma(object, true);
    if (status != TU_UAPI_OK) {
        object->residency = TU_MANAGED_POISONED;
        return status;
    }
    status = tu_managed_map_cpu(object);
    if (status != TU_UAPI_OK) {
        object->residency = TU_MANAGED_POISONED;
        return status;
    }
    object->residency = TU_MANAGED_CPU_RESIDENT;
    return TU_UAPI_OK;
}
```

`write` 来自 `scause`，用于区分 faulting access。当前 allocation 固定为 CPU/GPU 可读写，因此两种 fault 走相同迁移路径；参数仍保留在接口中，使后续只读 Managed mapping 能在同一位置增加权限判断。

### 7.1 恢复全部 CPU PTE

64 KiB block 对应 16 个 Sv39 4 KiB leaf：

```c
static int tu_managed_map_cpu(TuManagedObject *object)
{
    u32 mapped = 0;

    if (!object || !object->owner || !object->ram)
        return TU_UAPI_INVALID;
    for (u32 page = 0; page < object->bytes / PAGE_SIZE; ++page) {
        if (tu_task_map_page(object->owner,
                             object->address + (u64)page * PAGE_SIZE,
                             object->ram->phys_addr + (u64)page * PAGE_SIZE,
                             PTE_U | PTE_R | PTE_W) != 0) {
            if (mapped)
                PageTable_unmap_range(&object->owner->user_table,
                                      object->address,
                                      (u64)mapped * PAGE_SIZE);
            sfence_vma();
            return TU_UAPI_NO_MEMORY;
        }
        ++mapped;
    }
    sfence_vma();
    return TU_UAPI_OK;
}
```

如果中途无法分配下级页表，已经安装的 PTE 会被撤销。只有 16 个 leaf 全部成功后才返回 `TU_UAPI_OK`。最后的 `sfence.vma` 清除当前 hart 可能缓存的无效翻译，使重试指令重新遍历 Sv39。

## 8. Trap入口接入

U32 在 U 态 trap dispatcher 中增加 load/store page fault 分支：

> **示意片段**：说明 page fault 返回时保留 sepc，使原指令在页恢复后重试。

```c
else if (cause == 13U || cause == 15U) {
    if (tu_managed_cpu_fault(task, r_stval(), cause == 15U) !=
        TU_UAPI_OK)
        tu_task_exit(-1);
    /* sepc 不变，返回 U 态后重试 faulting instruction。 */
}
```

系统调用分支必须执行 `trap->sepc += 4`，因为 `ecall` 已经完成；page fault 分支不能这样做，因为 load/store 尚未产生架构结果。若跳过 faulting 指令，目标寄存器或内存将保持旧值，程序却会继续运行，形成难以定位的数据错误。

处理结束后，现有 `tu_user_return()` 会：

1. 设置 S 态 trap entry；
2. 保存内核 `satp`、内核栈和 trap handler；
3. 把 `stvec` 切到 U 态 trampoline；
4. 通过 `sret` 恢复 U 态寄存器；
5. 从未修改的 `sepc` 重试访问。

## 9. 真实迁移核验

只检查 residency 枚举无法证明 DMA 传输了数据。U32 固定程序对每个 4 KiB page 写入不同的首尾标记：

```c
for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
    volatile u32 *word = (volatile u32 *)(info.ram_physical +
                                          (u64)page * PAGE_SIZE);

    word[0] = 0x32000000U | (card << 16) | page;
    word[(PAGE_SIZE / sizeof(u32)) - 1U] =
        0x32ff0000U | (card << 8) | page;
}
```

接着执行 H2D 并确认 CPU PTE 已失效：

```c
status = tu_managed_publish_gpu(&owner, handle);
if (status != TU_UAPI_OK)
    return fail("publish-gpu", card, status);
if (PageTable_user_range(&owner.user_table, address, 1U, PTE_R,
                         &physical, &contiguous) == 0)
    return fail("cpu-still-valid", card, -1);
```

为了排除 RAM 中仍保留旧值造成的假通过，程序主动把整块 RAM 清零：

```c
memset((void *)info.ram_physical, 0, TU_MANAGED_BLOCK_BYTES);
status = tu_managed_cpu_fault(&owner, address + 12345U, false);
```

若 D2H 没有真正发生，后续 32 个边界字会全部是零。程序逐页核对：

```c
for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
    volatile u32 *word = (volatile u32 *)(info.ram_physical +
                                          (u64)page * PAGE_SIZE);

    if (word[0] != (0x32000000U | (card << 16) | page) ||
        word[(PAGE_SIZE / sizeof(u32)) - 1U] !=
            (0x32ff0000U | (card << 8) | page))
        return fail("d2h-data", card, -1);
}
```

`address + 12345` 位于 allocation 中间，用于证明 fault 查找按范围命中，而不是只接受 block 起始地址。

## 10. 非法与重复fault

固定程序还覆盖三个边界：

### 10.1 跨Task同址

> **示意片段**：展示外来 Task 访问 managed 页时的 owner 检查。

```c
tu_managed_cpu_fault(&foreign, address, false) == TU_UAPI_INVALID
```

地址数值相同不能越过 owner 边界。

### 10.2 allocation 末尾之外

> **示意片段**：说明超出 managed allocation 的地址被拒绝且不触发迁移。

```c
tu_managed_cpu_fault(&owner,
                     address + TU_MANAGED_BLOCK_BYTES,
                     false) == TU_UAPI_INVALID
```

区间采用左闭右开规则 `[address, address + bytes)`。

### 10.3 CPU驻留缺PTE

程序再次撤销 CPU PTE，然后调用 fault handler：

> **示意片段**：说明 CPU resident 页缺 PTE 时重建映射并保持原有内容。

```c
PageTable_unmap_range(&owner.user_table, address,
                      TU_MANAGED_BLOCK_BYTES);
sfence_vma();
tu_managed_cpu_fault(&owner, address, true);
```

此时 residency 已经是 `CPU_RESIDENT`，不需要再次 D2H。处理函数只重建缺失的 CPU PTE，并保持 RAM 数据不变。

## 11. 六卡隔离检查

`tu_test_unit32()` 在当前拓扑的每张卡上独立执行完整流程：

```c
int tu_test_unit32(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card))
            return -1;
    return 0;
}
```

每次迭代创建独立 Context、BO、GPUVA、GPU 页表和 RAM block。测试数据中编码 `card`，因此把某张卡的 VRAM 或完成结果错误地用于另一张卡会直接造成数值不匹配。

## 12. 实现顺序

在 `development/` 中按以下顺序完成，便于把错误限制在单一层：

1. 在 `managed.h` 增加 `MIGRATING_TO_CPU` 和函数声明；
2. 实现按 owner 与地址范围查找 Managed object；
3. 实现 16 次 4 KiB 的同步 DMA helper；
4. 实现 CPU PTE 全量恢复及失败回滚；
5. 实现 `tu_managed_publish_gpu()`；
6. 实现 `tu_managed_cpu_fault()`；
7. 在 `trap.c` 接入 `scause=13/15`；
8. 运行单卡程序并定位首个失败阶段；
9. 运行六卡程序，确认所有 device 都通过；
10. 检查完整输出包含 U00–U32 的累计 PASS。

## 13. 可观察不变量

完成 U32 后，任意时刻必须满足：

```text
CPU_RESIDENT:
    CPU PTE 有效
    GPU leaf 无效且带 MANAGED

GPU_RESIDENT:
    CPU PTE 无效
    GPU leaf 有效

MIGRATING_TO_CPU:
    CPU PTE 无效
    GPU leaf 无效且带 MANAGED

POISONED:
    CPU 不获得新映射
    GPU 不恢复旧 leaf
```

最关键的顺序不变量是：

```text
revoke GPU
→ GPU range invalidate
→ D2H
→ install CPU PTE
→ sfence.vma
→ retry CPU instruction
```

目标 CPU mapping 只能在 D2H 成功后发布。仅修改 residency、仅复制 RAM，或在 GPU leaf 仍有效时安装 CPU PTE，都不能满足排他 ownership。

## 14. 相关规范

- [RISC-V Privileged Architecture](https://github.com/riscv/riscv-isa-manual/releases)：`scause`、`stval`、`sepc`、`sret` 与 `sfence.vma` 的架构语义。
- [Linux HMM 文档](https://docs.kernel.org/mm/hmm.html)：CPU page fault、device-private memory 与镜像地址空间的系统设计背景。
- [Linux Device Memory TCP 文档](https://docs.kernel.org/networking/device_memory_tcp.html)：device memory 与页迁移机制在内核中的实际接口组织。

下一章进入 U33：Managed GPU 缺页，把 GPU 对无效 Managed leaf 的访问转换为设备 fault record，并区分 Managed miss、普通缺页和权限错误。

## 显式与缺页回迁

U32 固定程序使用显式 helper 先制造 GPU_RESIDENT，再触发 CPU fault；U35 的正常 Kernel 提交改为 GPU lease 加按需 H2D。两者都遵守排他顺序：CPU PTE 必须在 GPU leaf 发布前撤销，回到 CPU 时先撤销 GPU leaf，D2H 成功后才能安装 CPU PTE。显式 helper 只用于受信固定程序，不是应用可调用的公开 UAPI。

### GPU发布与回滚

第 4.2 节给出 `managed.c` 中完整的 `tu_managed_publish_gpu()`，固定测试通过它制造 GPU_RESIDENT 状态。其回滚边界在两处：H2D 失败时直接尝试恢复 CPU PTE；GPU leaf 发布或读回失败时，先撤销已发布的 GPU leaf，再尝试恢复 CPU PTE。GPU leaf 无法撤销或 CPU PTE 无法恢复时保留 `POISONED`，避免两侧同时取得有效映射。正常 U35 提交使用 GPU lease，不预拷贝，而是等待 GPU 的 Managed fault 后按需服务。

### CPU 故障与所有权回收

`managed.c` 的 CPU fault 路径先撤 GPU leaf、等待访问静止，再用 D2H 搬回完整 64 KiB 块并恢复 CPU PTE；释放与退出要在引用退净后回收对象。

```c
int tu_managed_cpu_fault(TuTask *owner, u64 address, bool write)
{
    TuManagedObject *object = tu_managed_for_address(owner, address);
    u64 unused = 0;
    bool contiguous = false;
    int status;

    (void)write;
    if (!object)
        return TU_UAPI_INVALID;
    if (object->residency == TU_MANAGED_CPU_RESIDENT) {
        if (PageTable_user_range(&owner->user_table, address, 1U,
                                 PTE_R | PTE_W, &unused,
                                 &contiguous) == 0)
            return TU_UAPI_OK;
        return tu_managed_map_cpu(object);
    }
    if (object->residency != TU_MANAGED_GPU_RESIDENT
#if TU_UNIT >= 35
        && object->residency != TU_MANAGED_GPU_LEASED
#endif
        )
        return TU_UAPI_EXECUTION;

#if TU_UNIT >= 35
    if (object->lease_seq &&
        tu_ring_wait(tu_bo_device_ring(object->device),
                     object->lease_seq) != 0)
        return TU_UAPI_BUSY;
#endif

```

`tu_gpu_vm_managed_set_gpu` 只在 GPU 侧持有数据时发布有效 leaf，CPU fault 回迁先撤销它并等待相关访问 quiet。随后 64 KiB D2H 完成才恢复 16 个 CPU PTE；任何失败均保持明确的 residency 或 POISONED 状态，不同时发布两侧有效映射。

> **示意片段**：示意 CPU fault 完成后切换 GPU 页表映射与所有权。

```c
    status = tu_gpu_vm_managed_set_gpu(owner, object->context_handle,
                                       object->address, object->bytes,
                                       false);
    if (status != TU_UAPI_OK)
        return status;
    object->residency = TU_MANAGED_MIGRATING_TO_CPU;
#if TU_UNIT >= 35
    status = object->migrated_pages ? tu_managed_dma(object, true) :
                                       TU_UAPI_OK;
#else
    status = tu_managed_dma(object, true);
#endif
    if (status != TU_UAPI_OK) {
        object->residency = TU_MANAGED_POISONED;
        return status;
    }
    status = tu_managed_map_cpu(object);
    if (status != TU_UAPI_OK) {
        object->residency = TU_MANAGED_POISONED;
        return status;
    }
    object->residency = TU_MANAGED_CPU_RESIDENT;
#if TU_UNIT >= 35
    object->lease_seq = 0;
    object->migrated_pages = 0;
    object->serviced_token = 0;
#endif
    return TU_UAPI_OK;
}

int tu_managed_free(TuTask *owner, u64 handle)
{
    TuManagedObject *object = tu_managed_owned(owner, handle);
    int status;

    if (!object)
        return TU_UAPI_STALE;
    if (object->residency != TU_MANAGED_CPU_RESIDENT)
        return TU_UAPI_BUSY;
    status = tu_gpu_vm_managed_unmap(owner, object->context_handle,
                                     object->address, object->bytes);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_gpuva_release(owner, object->context_handle,
                              object->address, object->bytes);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_destroy(owner, object->context_handle,
                           object->bo_handle);
    if (status != TU_UAPI_OK)
        return status;
    tu_managed_unmap_cpu(object);
    object->active = false;
    object->owner = NULL;
    object->ram = NULL;
    return TU_UAPI_OK;
}

```

这里先读 `TU_UAPI_OK` 的结果，再沿后段的 `tu_managed_drop_owner` 追踪状态变化。缺页处理属于当前 Task，外来地址不能借故障路径取得映射。返回码仍由原调用链向上层传播。

> **示意片段**：说明 CPU fault 后的 D2H、释放与 Task 退出按引用顺序完成。

```c
int tu_managed_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 index = 0; index < TU_MANAGED_CAPACITY; ++index) {
        TuManagedObject *object = &tu_managed_objects[index];

        if (object->active && object->owner == owner) {
            int status = tu_managed_free(owner,
                                         tu_managed_handle(object));

            if (status != TU_UAPI_OK)
                return status;
        }
    }
    return TU_UAPI_OK;
}
```

`lease_seq` 是最近已接纳 Kernel 的全局序号。CPU fault 在等待该序号时不持有迁移锁；若 GPU 还处于 WAITING、reset 或 error，不能提前发布 CPU PTE。成功路径先通过安静 VM 事务撤销 GPU leaf 与失效 TLB，再 D2H，最后安装 16 个 CPU 4 KiB PTE 并 `sfence.vma`。释放则要求 CPU_RESIDENT，不得销毁 GPU 租约或正在迁移的对象。

### 后续租约与故障服务

`managed.c` 中后续租约与故障服务属于 U35 条件分支：只在 token 匹配且 DMA 完整结束后发布新驻留状态，失败则保留可追踪对象。

```c
#if TU_UNIT >= 35
int tu_managed_submit_begin(TuTask *owner, u64 context_handle,
                             u32 *revoked_mask)
{
    u32 mask = 0;

    if (!owner || !revoked_mask)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_MANAGED_CAPACITY; ++i) {
        TuManagedObject *object = &tu_managed_objects[i];

        if (!object->active || object->owner != owner ||
            object->context_handle != context_handle)
            continue;
        if (object->residency != TU_MANAGED_CPU_RESIDENT &&
            object->residency != TU_MANAGED_GPU_RESIDENT &&
            object->residency != TU_MANAGED_GPU_LEASED) {
            tu_managed_submit_end(owner, context_handle, mask, false, 0);
            return TU_UAPI_BUSY;
        }
        if (object->residency == TU_MANAGED_CPU_RESIDENT) {
            tu_managed_unmap_cpu(object);
            sfence_vma();
            object->residency = TU_MANAGED_GPU_LEASED;
            mask |= 1U << i;
        }
    }
    *revoked_mask = mask;
    return TU_UAPI_OK;
}

void tu_managed_submit_end(TuTask *owner, u64 context_handle,
                            u32 revoked_mask, bool accepted, u64 seqno)
{
    for (u32 i = 0; i < TU_MANAGED_CAPACITY; ++i) {
        TuManagedObject *object = &tu_managed_objects[i];

        if (!object->active || object->owner != owner ||
            object->context_handle != context_handle)
            continue;
        if (accepted) {
            if (object->residency == TU_MANAGED_GPU_LEASED ||
                object->residency == TU_MANAGED_GPU_RESIDENT)
                object->lease_seq = seqno;
        } else if (revoked_mask & (1U << i)) {
            if (tu_managed_map_cpu(object) == TU_UAPI_OK)
                object->residency = TU_MANAGED_CPU_RESIDENT;
            else
                object->residency = TU_MANAGED_POISONED;
        }
    }
}

```

`TU_MANAGED_POISONED` 表示本次迁移无法安全发布任一新侧映射，`tu_managed_gpu_fault_service` 只在匹配 token 与完整 DMA 后进入正常发布。失败时 backing 和对象身份继续可追踪，CPU/GPU 两侧 leaf 不得同时有效。

```c
int tu_managed_gpu_fault_service(TuTask *owner, u64 handle,
                                  const TuGpuWaitInfo *wait)
{
    TuManagedObject *object = tu_managed_owned(owner, handle);
    TuGpuWaitInfo current;
    u64 offset;
    u32 page;
    int status;

    if (!object)
        return TU_UAPI_STALE;
    if (!wait || !wait->token ||
        (object->residency != TU_MANAGED_GPU_LEASED &&
         object->residency != TU_MANAGED_GPU_RESIDENT) ||
        wait->page < object->address ||
        wait->page - object->address >= object->bytes ||
        wait->access != TU_VM_ACCESS_R &&
        wait->access != TU_VM_ACCESS_W ||
        !object->lease_seq || wait->seqno > object->lease_seq ||
        (u32)(wait->seqno >> 32) != wait->reset_generation)
        return TU_UAPI_STALE;
    status = tu_gpu_vm_wait_query(owner, object->context_handle,
                                   &current);
    if (status != TU_UAPI_OK)
        return status;
    if (current.token != wait->token || current.seqno != wait->seqno ||
        current.page != wait->page || current.address != wait->address ||
        current.context != wait->context ||
        current.access != wait->access ||
        current.reset_generation != wait->reset_generation)
        return TU_UAPI_STALE;
    offset = wait->page - object->address;
    page = (u32)(offset >> TU_VM_PAGE_SHIFT);
    if (!(object->migrated_pages & (1U << page))) {
        object->residency = TU_MANAGED_MIGRATING_TO_GPU;
        status = tu_gpu_vm_fault_dma_page(owner, object->context_handle,
                                          object->ram->phys_addr + offset,
                                          object->vram_physical + offset,
                                          wait);
        if (status != TU_UAPI_OK) {
            object->residency = TU_MANAGED_POISONED;
            (void)tu_gpu_vm_wait_abort(owner, object->context_handle,
                                        wait);
            return status;
        }
        object->migrated_pages |= 1U << page;
    }
```

`tu_gpu_vm_fault_publish_page` 的发布必须晚于 DMA 完成和目标权限确认，CPU 回访仍要重新经过 Sv39 PTE 检查。若 `tu_gpu_vm_wait_abort` 已使本次设备工作终结，旧 fault token 不得再复用为新代迁移的完成凭据。

```c
    status = tu_gpu_vm_fault_publish_page(owner, object->context_handle,
                                           wait->page,
                                           1ULL << TU_VM_PAGE_SHIFT, wait);
    if (status == TU_UAPI_OK)
        status = tu_gpu_vm_wait_resume(owner, object->context_handle,
                                        wait);
    if (status != TU_UAPI_OK) {
        object->residency = TU_MANAGED_POISONED;
        (void)tu_gpu_vm_wait_abort(owner, object->context_handle, wait);
        return status;
    }
    object->serviced_token = wait->token;
    object->residency = TU_MANAGED_GPU_RESIDENT;
    return TU_UAPI_OK;
```

提交前仅撤销 CPU 映射，保留 GPU Managed-invalid leaf；`tu_managed_submit_end` 在 ring 接纳失败时恢复 PTE，接纳成功则记住 seqno。故障服务同时核对 owner、Context、VA、访问种类、seqno、reset generation 和 token。失败 POISON/ABORT，成功只发布该 token 的页，并恢复原 Warp PC；已迁移页不重复 H2D。这样 U32 CPU fault 能在后来章节与等待中的 GPU 执行正确互锁。

### GPU 叶项撤销条件

`gpu_vm.c` 撤销 GPU leaf 前要求相关访问达到全局静止；CPU fault 只有在旧 GPU 翻译失效后才能 D2H 并发布 CPU leaf。

```c
int tu_gpu_vm_managed_set_gpu(TuTask *owner, u64 context_handle,
                              u64 address, u64 bytes, bool gpu_owned)
{
    TuContext *context;
    TuVmMapping *mapping;
    TuVmSpace *space;
    int status = tu_vm_managed_mapping(owner, context_handle, address,
                                       bytes, &context, &mapping);

    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || !space->enabled || space->context != context ||
        space->unsafe || space->poisoned ||
        tu_gpu_vm_external_busy(context) ||
        tu_stream_device_busy(space->device)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    status = tu_vm_quiet(space);
    if (status == TU_UAPI_OK)
        status = tu_vm_disable(space);
    if (status == TU_UAPI_OK)
        status = tu_vm_managed_rewrite(space, mapping, gpu_owned);
    if (status == TU_UAPI_OK)
        status = tu_vm_publish(space, address, bytes);
    if (status != TU_UAPI_OK) {
        space->poisoned = true;
        if (space->enabled && tu_vm_disable(space) != TU_UAPI_OK)
            space->unsafe = true;
        status = TU_UAPI_EXECUTION;
    }
    tu_context_put(context);
    return status;
}

int tu_gpu_vm_managed_unmap(TuTask *owner, u64 context_handle,
                            u64 address, u64 bytes)
{
    TuContext *context;
    TuVmMapping *mapping;
    TuVmSpace *space;
    int status = tu_vm_managed_mapping(owner, context_handle, address,
                                       bytes, &context, &mapping);

```

前一块处理到 `tu_vm_managed_mapping`，后一块由 `TU_UAPI_OK` 推进下一步。CPU fault 先撤销 GPU 访问，再搬运并发布 CPU leaf。已经取得的引用须按原对象寿命释放。

> **示意片段**：说明撤销 GPU leaf 前等待所有相关工作 quiet。

```c
    if (status != TU_UAPI_OK)
        return status;
    space = &tu_vm_spaces[tu_context_slot(context)];
    if (!space->allocated || !space->enabled || space->context != context ||
        space->unsafe || space->poisoned ||
        tu_gpu_vm_external_busy(context) ||
        tu_stream_device_busy(space->device)) {
        tu_context_put(context);
        return TU_UAPI_BUSY;
    }
    status = tu_vm_quiet(space);
    if (status == TU_UAPI_OK)
        status = tu_vm_disable(space);
    if (status == TU_UAPI_OK) {
        u64 end = mapping->address + mapping->bytes;

        for (u64 va = mapping->address; va < end;) {
            u32 l1 = (u32)(va >> 24);
            u64 table = space->root + TU_VM_TABLE_ALIGN * (1U + l1);
            u64 next = ((va >> 24) + 1U) << 24;

            status = tu_vm_dma_page(space, table, true, true);
            if (status != TU_UAPI_OK)
                break;
            if (next > end)
                next = end;
            for (u64 page = va; page < next;
                 page += TU_VM_PAGE_BYTES) {
                u32 l2 = ((u32)page >> TU_VM_PAGE_SHIFT) & 0xffU;
                u8 *at = (u8 *)space->bounce.cpu_addr +
                         l2 * sizeof(u64);
                u64 backing = mapping->physical + page - mapping->address;
                u64 observed = tu_vm_load_le64(at);

```

`tu_vm_managed_leaf` 解析同 Context 的 64 KiB 对象，fault 路径还要核 `sepc`、Task owner 和地址范围。foreign Task 或不属于该 Managed 区间的 VA 返回错误，不分配新 PTE；已有页与 BO 引用留给原 owner 的清理路径。

```c
                if (observed != tu_vm_managed_leaf(backing) &&
                    observed != tu_vm_leaf(backing,
                                            mapping->permissions)) {
                    status = TU_UAPI_EXECUTION;
                    break;
                }
                tu_vm_store_le64(at, 0);
            }
            if (status != TU_UAPI_OK)
                break;
            status = tu_vm_dma_page(space, table, false, true);
            if (status != TU_UAPI_OK)
                break;
            va = next;
        }
    }
    if (status == TU_UAPI_OK)
        status = tu_vm_publish(space, address, bytes);
    if (status != TU_UAPI_OK) {
        space->poisoned = true;
        if (space->enabled && tu_vm_disable(space) != TU_UAPI_OK)
            space->unsafe = true;
        status = TU_UAPI_EXECUTION;
    } else {
        tu_vm_release_mapping(mapping);
    }
    tu_context_put(context);
    return status;
}
```

普通 VM 事务只能在已接纳工作退休后运行。U34 WAITING Warp 上的 fault 服务使用另一条窄路径，不调用这里的 global quiet；CPU 回迁则必须先等待 Context 执行引用，确保 quiet 可以收敛。整块撤销发生在 D2H 前，禁止两侧同时访问。

### 固定数据与负路径

`tests/units/u32.c` 的固定数据与负路径验证 GPU leaf 撤销后逐个 4 KiB DMA 搬回 64 KiB 块，任一失败都不能让两侧同时有效。

```c
#include "context.h"
#include "managed.h"
#include "task.h"
#include "tu_contract.h"

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U32 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card=");
    tu_print_dec(card);
    tu_puts(" status=");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int run_card(u32 card)
{
    TuTask owner = {0};
    TuTask foreign = {0};
    TuManagedInfo info = {0};
    u64 root = 0;
    u64 context = 0;
    u64 handle = 0;
    u64 address = 0;
    u64 physical = 0;
    bool contiguous = false;
    bool gpu_valid = false;
    bool managed_invalid = false;
    int status;

    owner.slot = 0U;
    owner.generation = 0x3200U + card;
    foreign.slot = 1U;
    foreign.generation = 0x32f0U + card;
    if (tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        return fail("root", card, -1);
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    status = tu_context_create(&owner, card, &context);
    if (status != TU_UAPI_OK)
        return fail("context", card, status);
    status = tu_managed_alloc(&owner, context, TU_MANAGED_BLOCK_BYTES,
                              &handle, &address);
    if (status != TU_UAPI_OK)
        return fail("allocate", card, status);
    status = tu_managed_query(&owner, handle, &info);
    if (status != TU_UAPI_OK)
        return fail("query-cpu", card, status);

```

GPU 有效 leaf 撤销后，CPU fault 服务按 4 KiB 有界 DMA 片段搬回整个 64 KiB block。每段的真实完成是发布 CPU PTE 的前提；任一段失败都不能把 GPU 与 CPU 两侧同时标记有效。

```c
    for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
        volatile u32 *word = (volatile u32 *)(info.ram_physical +
                                              (u64)page * PAGE_SIZE);

        word[0] = 0x32000000U | (card << 16) | page;
        word[(PAGE_SIZE / sizeof(u32)) - 1U] =
            0x32ff0000U | (card << 8) | page;
    }
    status = tu_managed_publish_gpu(&owner, handle);
    if (status != TU_UAPI_OK)
        return fail("publish-gpu", card, status);
    if (PageTable_user_range(&owner.user_table, address, 1U, PTE_R,
                             &physical, &contiguous) == 0)
        return fail("cpu-still-valid", card, -1);
    status = tu_gpu_vm_managed_state(&owner, context, address,
                                     TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                     &managed_invalid, &physical);
    if (status != TU_UAPI_OK || !gpu_valid || managed_invalid ||
        physical != info.vram_physical)
        return fail("gpu-valid", card, status);

    memset((void *)info.ram_physical, 0, TU_MANAGED_BLOCK_BYTES);
    status = tu_managed_cpu_fault(&owner, address + 12345U, false);
    if (status != TU_UAPI_OK)
        return fail("cpu-fault", card, status);
    status = tu_managed_query(&owner, handle, &info);
    if (status != TU_UAPI_OK || info.residency != TU_MANAGED_CPU_RESIDENT)
        return fail("query-restored", card, status);
    status = tu_gpu_vm_managed_state(&owner, context, address,
                                     TU_MANAGED_BLOCK_BYTES, &gpu_valid,
                                     &managed_invalid, &physical);
    if (status != TU_UAPI_OK || gpu_valid || !managed_invalid)
        return fail("gpu-revoked", card, status);
    if (PageTable_user_range(&owner.user_table, address,
                             TU_MANAGED_BLOCK_BYTES, PTE_R | PTE_W,
                             &physical, &contiguous) != 0 || !contiguous ||
        physical != info.ram_physical)
        return fail("cpu-remap", card, -1);
    for (u32 page = 0; page < TU_MANAGED_BLOCK_BYTES / PAGE_SIZE; ++page) {
        volatile u32 *word = (volatile u32 *)(info.ram_physical +
                                              (u64)page * PAGE_SIZE);

        if (word[0] != (0x32000000U | (card << 16) | page) ||
            word[(PAGE_SIZE / sizeof(u32)) - 1U] !=
                (0x32ff0000U | (card << 8) | page))
            return fail("d2h-data", card, -1);
    }

```

`TU_MANAGED_BLOCK_BYTES` 约束本次 D2H 为一个完整 64 KiB 对象，边界外访问先于搬运被拒绝。发布后 CPU 的 load/store 重新经过 Sv39 权限检查并重试原 `sepc`；若搬运未完整成功，保留 backing 与错误状态供后续回收。

```c
    PageTable_unmap_range(&owner.user_table, address,
                          TU_MANAGED_BLOCK_BYTES);
    sfence_vma();
    if (tu_managed_cpu_fault(&owner, address, true) != TU_UAPI_OK ||
        PageTable_user_range(&owner.user_table, address, 1U,
                             PTE_R | PTE_W, &physical,
                             &contiguous) != 0)
        return fail("resident-remap", card, -1);
    if (tu_managed_cpu_fault(&foreign, address, false) != TU_UAPI_INVALID ||
        tu_managed_cpu_fault(&owner,
                             address + TU_MANAGED_BLOCK_BYTES,
                             false) != TU_UAPI_INVALID)
        return fail("fault-ownership", card, -1);

    status = tu_managed_free(&owner, handle);
    if (status != TU_UAPI_OK)
        return fail("free", card, status);
    status = tu_context_destroy(&owner, context);
    if (status != TU_UAPI_OK)
        return fail("context-destroy", card, status);
    tu_task_release(&owner);
    return 0;
}

int tu_test_unit32(void)
{
    for (u32 card = 0; card < tu_device_count; ++card)
        if (run_card(card))
            return -1;
    return 0;
}
```

固定程序在 16 个 CPU 页首尾写不同哨兵，真实 H2D 后清空 RAM，再由 CPU fault 触发 D2H 并逐页比对；还测试 foreign Task、越界和再次 CPU resident fault。单卡、六卡分别运行 `make -C examples/tutorial run UNIT=32 PROFILE=reference DEVICES=1` 与 `DEVICES=6`；development 同拓扑独立核对，不借 reference 结果。

[U33](33-managed-gpu-fault.md) 在相反方向观察 GPU 页表访问：无效 Managed leaf、权限拒绝和普通缺页必须生成不同 reason。U32 留下的 CPU/GPU PTE 有效性与 backing 身份成为它判因的前提；GPU fault snapshot 只报告访问，尚不自动执行迁移或重试。撤销—D2H—发布的所有权顺序可与 [Linux HMM](https://docs.kernel.org/mm/hmm.html) 对照，但本项目的页表、状态码和固定对象仍由 RVOS 自己实现。

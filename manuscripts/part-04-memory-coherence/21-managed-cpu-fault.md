# 第21章：CPU缺页与D2H回迁实现

配套程序：U20；运行时使用 `UNIT=20`。

[U19](20-managed-address-space.md) 已为每块 Managed allocation 建立同数值 CPU/GPU VA，CPU Sv39 指向 guest RAM，GPU 页表保留无效 Managed leaf。U20 处理 GPU 已持有数据后的 CPU load/store 缺页：先等待 GPU 工作静止，再撤销 GPU 映射并完成失效，随后以 D2H 搬回 64 KiB、安装 CPU PTE，并从原 `sepc` 重试指令。owner 与故障地址绑定本次 Task；DMA 或页表发布失败时保留 backing，并按失败位置记录错误状态。

## 运行入口

`make run` 会先构建所选 profile，再启动对应设备数的固定程序。完成本章 development 实现后，分别检查单卡与六卡的 fault、数据和资源收口路径：

```bash
make -C examples/tutorial run UNIT=20 PROFILE=development DEVICES=1
make -C examples/tutorial run UNIT=20 PROFILE=development DEVICES=6
```

两种设备数使用同一 CPU/GPU 所有权规则。单卡核对 fault、迁回数据与释放。六卡还检查卡号和对象归属隔离。

## CPU缺页原因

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

## 状态机

U20 使用四种 block 状态：

> **示意片段**：说明 managed residency 的 CPU/GPU/迁移/poison 状态转换。

```c
typedef enum TuManagedResidency {
    TU_MANAGED_CPU_RESIDENT = 1,
    TU_MANAGED_GPU_RESIDENT = 2,
    TU_MANAGED_MIGRATING_TO_CPU = 3,
    TU_MANAGED_POISONED = 4,
} TuManagedResidency;
```

CPU fault 先等待相关 GPU 工作静止，再进入图示所有权转换；图中只画映射和驻留状态变化：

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

`POISONED` 不会被当作成功状态继续访问。这样可以避免一侧持有旧数据时，另一侧又获得有效映射。

## GPU驻留状态

CPU fault 必须从真实 GPU resident 状态开始。`tu_managed_publish_gpu()` 先撤销 CPU PTE 并执行 `sfence.vma`，再将 64 KiB RAM 内容通过 H2D 传到 allocation 对应的 BO，最后发布 GPU leaf。CPU 访问在 H2D 开始前就已撤销；DMA 或发布失败时恢复 CPU mapping，无法安全恢复则进入 `POISONED`。

### 以页为单位提交 DMA

Managed 对象的 64 KiB backing 由 [U19](20-managed-address-space.md) 建立；`tu_managed_dma` 在方向参数控制下按 4 KiB 页搬运，所有权转换仍以整个 64 KiB 对象为边界。

### 发布 GPU ownership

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
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_bind_pending_for(owner, object->context_handle))
        return TU_UAPI_BUSY;
#endif
    if (object->residency != TU_MANAGED_CPU_RESIDENT)
        return TU_UAPI_BUSY;
    /* Compatibility fixture: revoke CPU access before even the first DMA. */
    tu_managed_unmap_cpu(object);
    sfence_vma();
#if TU_HAS_UNIT_23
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
#if TU_HAS_UNIT_23
    object->migrated_pages = 0xffffU;
#endif
    return TU_UAPI_OK;
}
```

H2D 失败时重建 CPU mapping；GPU leaf 发布或校验失败时，先把已发布的 leaf 恢复为无效 Managed marker，再重建 CPU mapping。若 leaf 无法安全撤销或 CPU mapping 无法恢复，对象进入 `POISONED`，不把失败当作所有权交接成功。

## Trap入口接入

U20 在 U 态 trap dispatcher 中增加 load/store page fault 分支：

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

## 迁移检查

固定测试先在 CPU 映射下写入 16 页，再发布 GPU ownership；CPU fault 等 GPU 工作静止、撤 GPU 权限并完成失效后，D2H 搬回数据并恢复 Sv39，随后逐页回读核对。跨 Task 同址和对象末尾之外的 fault 必须拒绝；对象已在 CPU 驻留但缺 PTE 时，则检查并补齐 CPU 映射，不走 D2H。

## 相关规范

- [RISC-V Privileged Architecture](https://github.com/riscv/riscv-isa-manual/releases)：`scause`、`stval`、`sepc`、`sret` 与 `sfence.vma` 的架构语义。
- [Linux HMM 文档](https://docs.kernel.org/mm/hmm.html)：CPU page fault、device-private memory 与镜像地址空间的系统设计背景。
- [Linux Device Memory TCP 文档](https://docs.kernel.org/networking/device_memory_tcp.html)：device memory 与页迁移机制在内核中的实际接口组织。

## CPU缺页回迁

`tu_managed_cpu_fault()` 先按当前 Task 和地址找到对象。对象已在 CPU 驻留时，检查或补齐 CPU PTE；GPU 驻留时继续执行回迁。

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
#if TU_HAS_UNIT_26
    if (tu_gpu_vm_bind_pending_for(owner, object->context_handle))
        return TU_UAPI_BUSY;
#endif
    if (object->residency == TU_MANAGED_CPU_RESIDENT) {
        if (PageTable_user_range(&owner->user_table, address, 1U,
                                 PTE_R | PTE_W, &unused,
                                 &contiguous) == 0)
            return TU_UAPI_OK;
        return tu_managed_map_cpu(object);
    }
    if (object->residency != TU_MANAGED_GPU_RESIDENT
#if TU_HAS_UNIT_23
        && object->residency != TU_MANAGED_GPU_LEASED
#endif
        )
        return TU_UAPI_EXECUTION;

#if TU_HAS_UNIT_23
    if (object->lease_seq &&
        tu_ring_wait(tu_bo_device_ring(object->device),
                     object->lease_seq) != 0)
        return TU_UAPI_BUSY;
#endif

```

`tu_gpu_vm_managed_set_gpu(..., false)` 先等待 VM 静止，再禁用翻译、改写 GPU leaf 并发布失效结果。成功后才进入回迁状态；D2H 和 CPU PTE 安装完成后转为 CPU 驻留，失败则保留错误状态。

> **示意片段**：示意 CPU fault 完成后切换 GPU 页表映射与所有权。

```c
    status = tu_gpu_vm_managed_set_gpu(owner, object->context_handle,
                                       object->address, object->bytes,
                                       false);
    if (status != TU_UAPI_OK)
        return status;
    object->residency = TU_MANAGED_MIGRATING_TO_CPU;
#if TU_UNIT >= 37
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
#if TU_UNIT >= 37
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

前一段的 Managed free 只有在 GPU 映射撤销、CPU PTE 清除以及 backing 可归还后才把对象标为 inactive，并清掉 owner 与 RAM 指针。`tu_managed_drop_owner` 在 Task 退出时遍历该 Task 的每个活动 Managed 对象，逐个调用同一 free 路径。若任一对象仍被 GPU 使用或处于无法安全回收的状态，它返回错误并停止遍历，不把剩余对象的 RAM 提前交还分配器。这样 Task 退出与显式 free 共用同一页表和引用条件。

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

`lease_seq` 是最近已接纳 Kernel 的全局序号。CPU fault 在等待该序号时不持有迁移锁；若 GPU 还处于 WAITING、reset 或 error，不能提前发布 CPU PTE。成功路径先通过安静 VM 事务撤销 GPU leaf 并确认设备失效，再 D2H，最后安装 16 个 CPU 4 KiB PTE 并 `sfence.vma`；U24 启用 TLB 后，同一失效边界还会清除相关缓存。释放则要求 CPU_RESIDENT，不得销毁 GPU 租约或正在迁移的对象。

## U20 完整源码增量

本章只在 U19 累计源码上加入 CPU fault 的 H2D/D2H 和 trap 重试。kernel/trap.c 以前一完整版本为基础接入 cause 13/15，不复制后续 GPU WAIT 实现。

以下文件只在本章确有变化；替换时先核对前一章文件哈希，create 要求目标原本不存在。单卡和六卡固定测试仍须在服务器实际运行，下载记录不等于验收通过。

- {download}`kernel/managed.c <../../examples/tutorial/chapter_sources/u20/kernel/managed.c>`（替换）。
<!-- tu-source-file unit=20 path=kernel/managed.c source=examples/tutorial/chapter_sources/u20/kernel/managed.c mode=replace -->

- {download}`kernel/managed.h <../../examples/tutorial/chapter_sources/u20/kernel/managed.h>`（替换）。
<!-- tu-source-file unit=20 path=kernel/managed.h source=examples/tutorial/chapter_sources/u20/kernel/managed.h mode=replace -->

- {download}`kernel/trap.c <../../examples/tutorial/chapter_sources/u20/kernel/trap.c>`（替换）。
<!-- tu-source-file unit=20 path=kernel/trap.c source=examples/tutorial/chapter_sources/u20/kernel/trap.c mode=replace -->


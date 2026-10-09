# U29：内存池的固定块与私有背书对象

[U28](../part-06-copy-engines/28-cross-engine-dependencies.md) 已让 Copy、Compute 和 Event 按 Stream 前缀传递完成依赖；U29 为后续重复分配建立固定块 Pool。一个 Pool 由 Context 拥有，以一份 BO、GPUVA reservation 和整段 VM 映射背书；Alloc/Free 只改变 64 KiB 块的活位与代际 token，不拆掉共享 backing。`pool.h/.c` 的对象表、bitmap、token 校验与创建回滚共同决定块是否可交给用户或再次分配。

## Pool 身份与创建

当前完整源码：{download}`pool.h <../../examples/tutorial/reference/kernel/pool.h>`、{download}`pool.c <../../examples/tutorial/reference/kernel/pool.c>`。代码中的 `TU_UNIT>=30` 分支是当前参考版后续 FREE 控制项，不应误当作 U29 首版必须额外发出的硬件命令。

### 内存池接口

`kernel/pool.h` 第 1–45 行声明 Pool 容量、块句柄与作用域清理入口；一份 BO/VA/映射支撑多次 Alloc，后续 FREE 走条件声明。

```c
#ifndef RVOS_TUTORIAL_POOL_H
#define RVOS_TUTORIAL_POOL_H

#include "context.h"

#define TU_POOL_CAPACITY 8U
#define TU_POOL_BLOCK_CAPACITY 16U
#define TU_POOL_BLOCK_BYTES 65536ULL

typedef struct TuPool TuPool;
#if TU_UNIT >= 30
typedef struct TuPoolFreeToken {
    TuPool *pool;
    TuContext *context;
    TuTask *owner;
    u64 pool_handle;
    u64 block_handle;
    u64 resource_epoch;
    u32 device_generation;
    u32 block_index;
    bool active;
} TuPoolFreeToken;
#endif

int tu_pool_create(TuTask *owner, u64 context_handle, u64 capacity_bytes,
                   u64 *pool);
int tu_pool_destroy(TuTask *owner, u64 pool);
int tu_pool_alloc(TuTask *owner, u64 pool, u64 bytes, u64 *block,
                  u64 *bo, u64 *bo_offset, u64 *gpu_va);
int tu_pool_free(TuTask *owner, u64 pool, u64 block);
int tu_pool_span_check(const TuPool *pool, const TuContext *context,
                       u64 offset, u64 bytes);
int tu_pool_scope_preflight(TuContext *context);
int tu_pool_scope_drop(TuContext *context);
int tu_pool_drop_owner(TuTask *owner);
#if TU_UNIT >= 30
int tu_pool_free_async_prepare(TuTask *owner, u64 context_handle,
                                u64 pool_handle, u64 block_handle,
                                TuPoolFreeToken *token);
int tu_pool_free_async_poll(TuPoolFreeToken *token);
void tu_pool_free_async_cancel(TuPoolFreeToken *token);
bool tu_pool_context_closing(TuContext *context);
#endif

#endif
```

Pool 接口把容量、活块句柄与作用域清理分开。一个 Pool 借一份 BO、VA 和映射，Alloc 不重新创建背书对象。后续 FREE 控制项用条件声明接入同一对象。

### 内存池句柄

`kernel/pool.c` 第 43–47 行把全局槽位与 generation 编成 Pool handle，槽位重用后旧句柄不能命中新对象。

```c
static u64 tu_pool_handle(const TuPool *pool)
{
    return ((u64)pool->generation << 32) |
           (u32)(pool - tu_pools + 1U);
}
```

Pool handle 把全局槽索引与 generation 组成不透明值。槽位重用以后旧 handle 不能碰到新的 Pool。用户不能把 BO 句柄伪装为 Pool 句柄。

### 内存池代际

`kernel/pool.c` 第 49–63 行同时比对 Context 资源 epoch 和设备 Reset generation，旧 Pool 因而不能继续 Alloc。

```c
static int tu_pool_epoch(const TuPool *pool)
{
    TuRing *ring;

    if (!pool || !pool->context)
        return TU_UAPI_STALE;
    ring = tu_bo_device_ring(tu_context_device(pool->context));
    if (!ring ||
        tu_context_validate_identity(pool->owner, pool->context_handle,
                                      NULL) != TU_UAPI_OK ||
        ring->generation != pool->device_generation ||
        tu_context_resource_epoch(pool->context) != pool->resource_epoch)
        return TU_UAPI_STALE;
    return TU_UAPI_OK;
}
```

epoch 同时核对 Context 资源代际与卡级 Reset generation。Reset 后旧 Pool 即使结构仍可追踪，也不能继续 Alloc。静止后的清理由独立退役路径负责。

### 所属内存池查找

`kernel/pool.c` 第 65–78 行按 owner 槽、代际与 Pool 槽查对象，另一 Task 猜中数值 handle 也拿不到指针。

```c
static TuPool *tu_pool_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    TuPool *pool;

    if (!owner || !slot || slot > TU_POOL_CAPACITY)
        return NULL;
    pool = &tu_pools[slot - 1U];
    if (!pool->active || pool->generation != (u32)(handle >> 32) ||
        pool->owner_slot != owner->slot ||
        pool->owner_generation != owner->generation)
        return NULL;
    return pool;
}
```

查找按 owner slot、generation 与 Pool 槽代际筛选。另一个 Task 即使猜到数值 handle 也不会得到 Pool 指针。此处不修改硬件或引用。

### 内存池静止检查

`kernel/pool.c` 第 80–95 行先排除 poisoned，再核 Context hold 和 BO 传输引用，全部安静才允许改变活块位。

```c
static int tu_pool_quiet(TuPool *pool)
{
    int status;

    if (pool->poisoned)
        return TU_UAPI_EXECUTION;
    if (tu_gpu_vm_external_busy(pool->context))
        return TU_UAPI_BUSY;
    if (pool->bo_created) {
        status = tu_bo_pool_quiet(pool->owner, pool->context, pool->bo,
                                   pool);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}
```

安静门先拒绝 poisoned 对象，再查看 Context hold 与 BO 传输引用。错误状态不靠隐式 Reset 变成 OK。只有实际软件和硬件引用都安静，Free 才能修改活块位。

### 内存池退役

`kernel/pool.c` 第 98–147 行拒绝带 pending FREE 或残留 token 的 Pool，然后按映射、VA、BO 顺序退役子资源。

```c
static int tu_pool_retire(TuPool *pool)
{
    int status;

#if TU_UNIT >= 30
    if (pool->pending_free)
        return TU_UAPI_BUSY;
#endif
    if (pool->poisoned)
        return TU_UAPI_EXECUTION;
    if ((!pool->bo_created && tu_bo_pool_retained(pool)) ||
        (!pool->mapped && tu_gpu_vm_pool_retained(pool))) {
        pool->poisoned = true;
        return TU_UAPI_EXECUTION;
    }
    status = tu_pool_quiet(pool);
    if (status != TU_UAPI_OK)
        return status;
    if (pool->mapped) {
        status = tu_gpu_vm_pool_unmap(pool->owner, pool->context_handle,
                                       pool->gpu_va, pool->capacity_bytes,
                                       pool);
        if (status != TU_UAPI_OK)
            return status;
        pool->mapped = false;
    }
    if (pool->va_reserved) {
        status = tu_gpuva_pool_release(pool->owner, pool->context_handle,
                                        pool->gpu_va, pool->capacity_bytes,
                                        pool);
        if (status != TU_UAPI_OK)
            return status;
        pool->va_reserved = false;
    }
    if (pool->bo_created) {
        status = tu_bo_pool_destroy(pool->owner, pool->context_handle,
                                     pool->bo, pool);
        if (status != TU_UAPI_OK)
            return status;
        pool->bo_created = false;
    }
    if (tu_bo_pool_retained(pool) || tu_gpu_vm_pool_retained(pool)) {
        pool->poisoned = true;
        return TU_UAPI_EXECUTION;
    }
    tu_context_put(pool->context);
    pool->context = NULL;
    pool->active = false;
    return TU_UAPI_OK;
}
```

retire 先排除 pending FREE 与中毒或残留的子对象 token。随后依次解除映射、释放 VA、销毁 BO；任何不确定阶段保留 Pool/Context 引用。末尾再次扫描 BO/VM token，防止半构造资源被当作已释放。

### 内存池创建（上段）

`kernel/pool.c` 第 149–187 行的内存池创建上段检查 64 KiB 块容量、Context 与 Ring 代际，先占槽但尚不交付句柄。

```c
int tu_pool_create(TuTask *owner, u64 context_handle, u64 capacity_bytes,
                   u64 *out_pool)
{
    TuPool *pool = NULL;
    TuContext *context;
    TuRing *ring;
    int status;

    if (!owner || !out_pool || !capacity_bytes ||
        (capacity_bytes & (TU_POOL_BLOCK_BYTES - 1U)) ||
        capacity_bytes > TU_POOL_BLOCK_CAPACITY * TU_POOL_BLOCK_BYTES)
        return TU_UAPI_INVALID;
    *out_pool = 0;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    ring = tu_bo_device_ring(tu_context_device(context));
    if (!ring) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i)
        if (!tu_pools[i].active && tu_pools[i].generation != ~0U) {
            pool = &tu_pools[i];
            break;
        }
    if (!pool) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    ++pool->generation;
    pool->owner = owner;
    pool->context = context;
    pool->context_handle = context_handle;
    pool->resource_epoch = tu_context_resource_epoch(context);
    pool->device_generation = ring->generation;
    pool->owner_slot = owner->slot;
    pool->owner_generation = owner->generation;
    pool->capacity_bytes = capacity_bytes;
```

Create 校验容量是固定 64KiB 块的整数倍，且不超过单 Pool 的上限。它取得 Context、Ring 代际并选空槽，记录 owner tuple 和容量。还未完成 BO/VA/VM 取得前不会返回可用句柄。

### 内存池创建（下段）

`kernel/pool.c` 第 188–225 行的内存池创建下段依次取得私有 POOL BO、VA 和 RW 映射，失败沿退役路径回收。

```c
    pool->block_count = (u32)(capacity_bytes / TU_POOL_BLOCK_BYTES);
#if TU_UNIT >= 30
    pool->pending_free = 0;
#endif
    pool->bo = 0;
    pool->gpu_va = 0;
    pool->active = true;
    pool->poisoned = false;
    pool->bo_created = false;
    pool->va_reserved = false;
    pool->mapped = false;
    for (u32 i = 0; i < TU_POOL_BLOCK_CAPACITY; ++i)
        pool->blocks[i].active = false;
#if TU_UNIT >= 30
    for (u32 i = 0; i < TU_POOL_BLOCK_CAPACITY; ++i)
        pool->blocks[i].closing = false;
#endif
    status = tu_bo_pool_create(owner, context_handle, capacity_bytes, pool,
                                &pool->bo);
    if (status == TU_UAPI_OK) {
        pool->bo_created = true;
        status = tu_gpuva_pool_reserve(owner, context_handle, capacity_bytes,
                                       pool, &pool->gpu_va);
    }
    if (status == TU_UAPI_OK) {
        pool->va_reserved = true;
        status = tu_gpu_vm_pool_map(owner, context_handle, pool->gpu_va,
                                    pool->bo, capacity_bytes, pool);
    }
    if (status == TU_UAPI_OK) {
        pool->mapped = true;
        *out_pool = tu_pool_handle(pool);
        return TU_UAPI_OK;
    }
    if (tu_pool_retire(pool) != TU_UAPI_OK)
        pool->poisoned = true;
    return status;
}
```

第二段创建私有 POOL BO、VA reservation 和整段 RW 映射。每成功一层就设置对应标志，失败走同一个 retire 逆序路径。若底层安全状态未知，Pool 保留 poisoned token 而不复用槽位。

### 内存池销毁

`kernel/pool.c` 第 227–241 行要求所有块已释放且异步引用静止，才允许销毁整份 Pool backing。

```c
int tu_pool_destroy(TuTask *owner, u64 handle)
{
    TuPool *pool = tu_pool_owned(owner, handle);

    if (!pool || tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
#if TU_UNIT >= 30
    if (pool->pending_free)
        return TU_UAPI_BUSY;
#endif
    for (u32 i = 0; i < pool->block_count; ++i)
        if (pool->blocks[i].active)
            return TU_UAPI_BUSY;
    return tu_pool_retire(pool);
}
```

Destroy 解析当前 owner 的 Pool，并检查没有任何 live block。仍有异步引用或 pending FREE 时不能提前释放整个 BO。只有 quiet 成功才进入统一 retire。

## 活块和单块跨度

### 内存池分配

`kernel/pool.c` 第 243–277 行从 bitmap 取一个 64 KiB 空块，递增块代际并返回同一 backing 派生的 BO、offset 和 GPUVA。

```c
int tu_pool_alloc(TuTask *owner, u64 handle, u64 bytes, u64 *block,
                  u64 *bo, u64 *bo_offset, u64 *gpu_va)
{
    TuPool *pool = tu_pool_owned(owner, handle);
    int status;

    if (!block || !bo || !bo_offset || !gpu_va || bytes != TU_POOL_BLOCK_BYTES)
        return TU_UAPI_INVALID;
    *block = *bo = *bo_offset = *gpu_va = 0;
    if (!pool || tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
#if TU_UNIT >= 30
    if (pool->pending_free)
        return TU_UAPI_BUSY;
#endif
    status = tu_pool_quiet(pool);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < pool->block_count; ++i) {
        TuPoolBlock *entry = &pool->blocks[i];

        if (entry->active || entry->generation == ~0U)
            continue;
        ++entry->generation;
        entry->active = true;
        *block = ((u64)entry->generation << 32) |
                 ((u32)(pool - tu_pools) * TU_POOL_BLOCK_CAPACITY +
                  i + 1U);
        *bo = pool->bo;
        *bo_offset = (u64)i * TU_POOL_BLOCK_BYTES;
        *gpu_va = pool->gpu_va + *bo_offset;
        return TU_UAPI_OK;
    }
    return TU_UAPI_NO_MEMORY;
}
```

Alloc 只接受一块 64KiB，按 bitmap 找空块并递增该块代际。返回的 BO、BO offset 和 GPU VA 均由一份 Pool 背书派生。块 handle 的低位编码全局 8×16 槽，不会与别的 Pool 的首块相同。

### 内存池释放

`kernel/pool.c` 第 279–310 行验证 block 确属给定 Pool 且代际有效，设备静止后才把该块标为空闲。

```c
int tu_pool_free(TuTask *owner, u64 handle, u64 block)
{
    TuPool *pool = tu_pool_owned(owner, handle);
    TuPoolBlock *entry;
    u32 slot = (u32)block;
    u32 pool_slot;
    u32 local_slot;
    int status;

    if (!pool || tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    if (!slot || slot > TU_POOL_CAPACITY * TU_POOL_BLOCK_CAPACITY)
        return TU_UAPI_STALE;
    --slot;
    pool_slot = slot / TU_POOL_BLOCK_CAPACITY;
    local_slot = slot % TU_POOL_BLOCK_CAPACITY;
    if (pool_slot != (u32)(pool - tu_pools) ||
        local_slot >= pool->block_count)
        return TU_UAPI_STALE;
    entry = &pool->blocks[local_slot];
    if (!entry->active || entry->generation != (u32)(block >> 32))
        return TU_UAPI_STALE;
#if TU_UNIT >= 30
    if (pool->pending_free || entry->closing)
        return TU_UAPI_BUSY;
#endif
    status = tu_pool_quiet(pool);
    if (status != TU_UAPI_OK)
        return status;
    entry->active = false;
    return TU_UAPI_OK;
}
```

Free 先解码全局 block slot，明确验证它属于给定 Pool。旧 generation、跨 Pool 句柄或不活跃块都不能修改 bitmap。实际 quiet 后才把该块标成 free，新一轮内容不承诺保留。

### 内存池地址跨度

`kernel/pool.c` 第 449–466 行要求整段 Copy/BO 范围落在同一活块，越过块边界即使仍在 Pool 容量内也拒绝。

```c
int tu_pool_span_check(const TuPool *pool, const TuContext *context,
                       u64 offset, u64 bytes)
{
    u32 slot;

    if (!pool || !context || !pool->active || pool->poisoned ||
        pool->context != context || !bytes ||
        offset >= pool->capacity_bytes ||
        bytes > pool->capacity_bytes - offset)
        return TU_UAPI_INVALID;
    if (tu_pool_epoch(pool) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    slot = (u32)(offset / TU_POOL_BLOCK_BYTES);
    if (!pool->blocks[slot].active ||
        bytes > TU_POOL_BLOCK_BYTES - (offset % TU_POOL_BLOCK_BYTES))
        return TU_UAPI_INVALID;
    return TU_UAPI_OK;
}
```

每次 Copy/BO 借用都确认整个跨度落在同一 live block。越过块边界即便仍在 Pool 总容量内也返回 INVALID。Context epoch 与 Pool 身份仍要保持一致。

### 作用域预检

`kernel/pool.c` 第 468–489 行逐个检查目标 Context 的 Pool，pending FREE、poisoned 或传输未静止会挡住 Primary Reset。

```c
int tu_pool_scope_preflight(TuContext *context)
{
    if (!context)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i) {
        TuPool *pool = &tu_pools[i];
        int status;

        if (!pool->active || pool->context != context)
            continue;
#if TU_UNIT >= 30
        if (pool->pending_free)
            return TU_UAPI_BUSY;
#endif
        if (pool->poisoned)
            return TU_UAPI_EXECUTION;
        status = tu_pool_quiet(pool);
        if (status != TU_UAPI_OK)
            return status;
    }
    return TU_UAPI_OK;
}
```

Primary Reset 先对目标 Context 的所有 Pool 做整体预检。pending FREE、poisoned 或真实传输未静止会阻止作用域清理。它不会扫掉同卡别的 Context 的 Pool。

### 作用域清理

`kernel/pool.c` 第 491–502 行只在预检通过后按 Context 退役 Pool，某项失败便保留后续对象供诊断。

```c
int tu_pool_scope_drop(TuContext *context)
{
    int status = tu_pool_scope_preflight(context);

    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i)
        if (tu_pools[i].active && tu_pools[i].context == context &&
            tu_pool_retire(&tu_pools[i]) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    return TU_UAPI_OK;
}
```

通过预检后，scope drop 才按 Context 逐个 retire。某个 Pool 释放失败会停止，保留后续对象可追踪。这里不通过 owner-wide 删除来误伤 peer Context。

### 所有者清理

`kernel/pool.c` 第 504–522 行按 owner tuple 清理 Pool，pending FREE 必须先取消或退休，不能直接丢 token。

```c
int tu_pool_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_POOL_CAPACITY; ++i) {
        TuPool *pool = &tu_pools[i];

        if (!pool->active || pool->owner_slot != owner->slot ||
            pool->owner_generation != owner->generation)
            continue;
#if TU_UNIT >= 30
        if (pool->pending_free)
            return TU_UAPI_BUSY;
#endif
        if (tu_pool_retire(pool) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_OK;
}
```

Task 退出按 owner tuple 清理所拥有的 Pool。pending FREE 控制项需要先取消或真正退休，不能直接丢 token。每个 Pool 仍要经统一 retire 和子资源配对释放。

## BO、VA 与 VM 私有 token

完整当前文件：{download}`bo.c <../../examples/tutorial/reference/kernel/bo.c>`、{download}`gpuva.c <../../examples/tutorial/reference/kernel/gpuva.c>`、{download}`gpu_vm.c <../../examples/tutorial/reference/kernel/gpu_vm.c>`。

### 池内 BO 创建

`kernel/bo.c` 第 215–222 行在创建 POOL BO 前写入受信 Pool token，使失败后 retained 扫描仍能追溯对象归属。

```c
int tu_bo_pool_create(TuTask *owner, u64 context_handle, u64 bytes,
                       TuPool *pool, u64 *handle)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_bo_create_inner(owner, context_handle, bytes, handle, false,
                               pool);
}
```

POOL 角色在 BO 初始化前写入受信 Pool token。失败时就算 BO 槽被隔离，retained 扫描仍可找回原 Pool。普通 PUBLIC BO 不使用这个私有入口。

### 池内 BO 销毁

`kernel/bo.c` 第 274–281 行要求 BO 角色与原 Pool token 精确匹配，普通 BO 句柄不能越过私有销毁门。

```c
int tu_bo_pool_destroy(TuTask *owner, u64 context_handle, u64 handle,
                        TuPool *pool)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_bo_destroy_inner(owner, context_handle, handle,
                                TU_BO_ROLE_POOL, pool);
}
```

销毁要求精确的 Pool token 与 BO 角色配对。单靠同 Context 或 BO 数值相等不足以越过私有门。失败不会清除 retained 证据。

### 池内 VA 预留

`kernel/gpuva.c` 第 115–122 行为整份 Pool 容量建立带私有 token 的 VA reservation，Alloc 不重复预留地址。

```c
int tu_gpuva_pool_reserve(TuTask *owner, u64 context_handle, u64 bytes,
                          TuPool *pool, u64 *address)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpuva_reserve_inner(owner, context_handle, 0, bytes, address,
                                   pool);
}
```

POOL VA reservation 保存同一个私有 token。容量对应整份 Pool，不按每次 Alloc 重走 VA 分配。公开 VA 路径没有这个 token。

### 池内 VA 释放

`kernel/gpuva.c` 第 179–186 行只按原 Pool token 释放 reservation，仍有 VM 映射引用时不能归还 VA。

```c
int tu_gpuva_pool_release(TuTask *owner, u64 context_handle, u64 address,
                          u64 bytes, TuPool *pool)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpuva_release_inner(owner, context_handle, address, bytes,
                                   false, pool);
}
```

释放只接受与原 reservation 对应的 Pool token。仍有映射引用时不能把 VA 还给别的对象。该动作发生在 VM unmap 之后。

### 池内 VA 映射获取

`kernel/gpuva.c` 第 296–304 行在建映射前核私有 VA token 与完整容量，公开 MAP 请求不能冒充 Pool 映射。

```c
int tu_gpuva_pool_map_acquire(TuTask *owner, u64 context_handle,
                              u64 address, u64 bytes, TuPool *pool,
                              TuGpuVaRange **token)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpuva_map_acquire_inner(owner, context_handle, address,
                                       bytes, token, pool);
}
```

创建映射前再次核对私有 VA token 和完整容量。Public MAP 请求不能伪装成 Pool 的受信内部映射。成功借用结束后由 VM 路径成对释放。

### 池内 VM 映射

`kernel/gpu_vm.c` 第 1295–1303 行经私有入口把 Pool 全容量映射为 RW，并把 Pool token 留在 mapping 供清理校验。

```c
int tu_gpu_vm_pool_map(TuTask *owner, u64 context_handle, u64 address,
                       u64 bo_handle, u64 bytes, TuPool *pool)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpu_vm_map_inner(owner, context_handle, address, bo_handle,
                                0, bytes, TU_VM_ACCESS_R | TU_VM_ACCESS_W,
                                false, pool);
}
```

Pool 创建时通过私有入口把整段容量映射为 RW。mapping 中保存 Pool token 供之后的 span 与清理检查。外部 VM_BIND、MAP 或 UNMAP 不能改写这份私有映射。

### 池内 VM 解映射

`kernel/gpu_vm.c` 第 1491–1496 行只让正常 Pool retire 以精确 token 解映射，先于 VA 与 BO 的归还。

```c
int tu_gpu_vm_pool_unmap(TuTask *owner, u64 context_handle, u64 address,
                         u64 bytes, TuPool *pool)
{
    return pool ? tu_gpu_vm_unmap_inner(owner, context_handle, address,
                                        bytes, false, pool) : TU_UAPI_INVALID;
}
```

正常 Pool retire 才通过精确 token 解映射。普通用户 UNMAP 不拥有这份受信权限。解除映射是归还 VA 与 BO 前的第一层。

## 两轮真实用户数值链

完整当前用户程序：{download}`u29.c <../../examples/tutorial/tests/user/u29.c>`。

### 数值测试数据

`tests/user/u29.c` 第 196–199 行按 card、slot、round 和 lane 生成可复算输入，后续逐项比较实际输出。

```c
static TuU32 word(TuU32 card, TuU32 slot, TuU32 round, TuU32 lane)
{
    return 2700U + card * 1009U + slot * 107U + round * 37U + lane * 3U;
}
```

用户例程按 card、Task slot、round 和 lane 构造可复算输入值。每轮输出用同一公式逐项比较，避免只检查完成标记。这个小函数不搬运 GPU 数据。

### 数值内核轮次

`tests/user/u29.c` 第 249–285 行按 FIFO 串起 HostCopy、D2D、RV32 Launch 与回读，Sync 后逐 lane 核结果。

```c
static int kernel_round(TuU32 card, TuU32 slot, TuU32 round,
                        TuU64 context, TuU64 stream, TuU64 function,
                        const PoolBlock *source, const PoolBlock *target,
                        const PoolBlock *result, TuU64 input_pin,
                        TuU64 output_pin)
{
    TuLaunchAsync launch = {0};

    for (TuU32 lane = 0; lane < U29_WORDS; ++lane) {
        input[lane] = word(card, slot, round, lane);
        output[lane] = 0xeeeeeeeeU;
    }
    parameters[0] = (TuU32)target->gpu_va;
    parameters[1] = (TuU32)target->gpu_va;
    parameters[2] = (TuU32)result->gpu_va;
    header(&launch.header, sizeof(launch));
    launch.context = context;
    launch.stream = stream;
    launch.function = function;
    launch.params_uva = (TuU64)parameters;
    launch.param_bytes = sizeof(parameters);
    launch.grid = 1U;
    launch.block = 32U;
    if (copy_host(context, stream, input_pin, source,
                  TU_BO_COPY_H2D) != TU_UAPI_OK ||
        copy_d2d(context, stream, source, target) != TU_UAPI_OK ||
        request(TU_UAPI_LAUNCH_ASYNC, &launch,
                sizeof(launch)) != TU_UAPI_OK ||
        copy_host(context, stream, output_pin, result,
                  TU_BO_COPY_D2H) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_SYNC, stream) != TU_UAPI_OK)
        return -1;
    for (TuU32 lane = 0; lane < U29_WORDS; ++lane)
        if (output[lane] != 2U * word(card, slot, round, lane))
            return -1;
    return 0;
}
```

一轮按 FIFO 接受 HostCopy、卡内 D2D、真实 RV32 Launch 与回读。Sync 之后逐 lane 检查数学结果。Pool 对象在作业运行期间仍由 Context 和 BO 引用保护。

### 双池单卡流程（上段）

`tests/user/u29.c` 第 287–338 行的双池单卡流程上段为每 Task 建两 Pool、Context、Pin 和 Stream，准备真实数值链。

```c
static int one_card(TuU32 card, TuU32 slot, int keep_live)
{
    TuContextCreate create = {0};
    TuContextDestroy destroy = {0};
    TuStreamCreate stream_create = {0};
    TuModuleUnload unload = {0};
    PoolBlock block[2][3];
    PoolBlock previous;
    TuU64 context, stream, pool[2] = {0};
    TuU64 input_pin = 0, output_pin = 0, module = 0, function = 0;

    header(&create.header, sizeof(create));
    create.device = card;
    if (request(TU_UAPI_CONTEXT_CREATE, &create,
                sizeof(create)) != TU_UAPI_OK)
        return 1;
    context = create.handle;
    if (pool_create(context, &pool[0]) != TU_UAPI_OK ||
        pool_create(context, &pool[1]) != TU_UAPI_OK)
        return 2;
    for (TuU32 group = 0; group < 2U; ++group)
        for (TuU32 index = 0; index < 3U; ++index)
            if (pool_alloc(pool[group], &block[group][index]) != TU_UAPI_OK ||
                (block[group][index].bo_offset & (U29_BLOCK - 1U)) ||
                (block[group][index].gpu_va & (U29_BLOCK - 1U)))
                return 3;
    header(&stream_create.header, sizeof(stream_create));
    stream_create.context = context;
    if (request(TU_UAPI_STREAM_CREATE, &stream_create,
                sizeof(stream_create)) != TU_UAPI_OK)
        return 4;
    stream = stream_create.stream;
    if (pin(input, TU_HOST_ACCESS_READ, &input_pin) != TU_UAPI_OK ||
        pin(output, TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
            &output_pin) != TU_UAPI_OK ||
        load_kernel(context, &module, &function) != TU_UAPI_OK)
        return 5;
    if (card == 0U && tu_user_yield() != TU_UAPI_OK)
        return 6;
    for (TuU32 index = 0; index < 3U; ++index)
        if (seed_block(context, &block[1][index], card, slot, 0U,
                       index + 3U))
            return 7;
    for (TuU32 round = 0; round < 2U; ++round) {
        for (TuU32 index = 0; index < 3U; ++index)
            if (seed_block(context, &block[0][index], card, slot,
                           round, index))
                return 8;
        if (kernel_round(card, slot, round, context, stream, function,
                         &block[0][0], &block[0][1], &block[0][2],
                         input_pin, output_pin))
            return 9;
```

每个 Task 在每张卡创建两个 Pool 和多个块，用实际 BO offset/GPU VA 做两轮数值链。首卡资源活跃时会产生真实 yield，满足 Task 调度观察。此段先建立 Context、模块、Pin 和 Stream，后续段才检查复用。

### 双池单卡流程（下段）

`tests/user/u29.c` 第 339–389 行的双池单卡流程下段检查 guards 与块代际，再释放并重新 Alloc 以验证旧 handle 失效。

```c
        for (TuU32 index = 0; index < 3U; ++index)
            if (check_work_block(context, &block[0][index], card, slot,
                                 round, index))
                return 16;
        for (TuU32 index = 0; index < 3U; ++index)
            if (check_block(context, &block[1][index], card, slot,
                            index == 1U && round == 1U ? 1U : 0U,
                            index + 3U))
                return 10;
        if (round == 0U) {
            previous = block[1][1];
            if (pool_free(pool[1], previous.block) != TU_UAPI_OK ||
                pool_alloc(pool[1], &block[1][1]) != TU_UAPI_OK ||
                block[1][1].bo != previous.bo ||
                block[1][1].bo_offset != previous.bo_offset ||
                block[1][1].gpu_va != previous.gpu_va ||
                block[1][1].block == previous.block ||
                pool_free(pool[1], previous.block) != TU_UAPI_STALE ||
                seed_block(context, &block[1][1], card, slot, 1U, 4U))
                return 11;
        }
    }
    if (unpin(input_pin) != TU_UAPI_OK ||
        unpin(output_pin) != TU_UAPI_OK)
        return 12;
    header(&unload.header, sizeof(unload));
    unload.module = module;
    if (request(TU_UAPI_MODULE_UNLOAD, &unload,
                sizeof(unload)) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_DESTROY, stream) != TU_UAPI_OK)
        return 13;
    for (TuU32 index = 0; index < 3U; ++index)
        if (pool_free(pool[0], block[0][index].block) != TU_UAPI_OK)
            return 14;
    if (pool_destroy(pool[0]) != TU_UAPI_OK)
        return 15;
    if (!keep_live) {
        for (TuU32 index = 0; index < 3U; ++index)
            if (pool_free(pool[1], block[1][index].block) != TU_UAPI_OK)
                return 17;
        if (pool_destroy(pool[1]) != TU_UAPI_OK)
            return 18;
        header(&destroy.header, sizeof(destroy));
        destroy.handle = context;
        if (request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                    sizeof(destroy)) != TU_UAPI_OK)
            return 19;
    }
    /* Only the last card keeps one live pool and Context for Task exit. */
    return 0;
}
```

第二段核已完成块的数据、跨轮 guards 与 block 代际，然后按顺序释放资源。释放后重新 Alloc 可得到相同物理位置但新的块 handle，旧 handle 必须失效。只有最后可见卡留一份 live Pool 给真实 TaskExit 收口。

## 两套实现分别验证

参考版分别用 `make -C examples/tutorial run UNIT=29 PROFILE=reference DEVICES=1` 和 `DEVICES=6` 验证两种拓扑。development 完成后，以相同命令改用 `PROFILE=development` 独立运行，记录对应源码指纹和串口结果。Pool 在未知静止或部分构造失败时保留 token，直到持有资源的作业完成或确认 quiet；失败不会隐式触发 Reset。

## 跨对象引用与释放

Pool 的 64 KiB block 只是生命周期单位，不是另一份物理分配。创建先为整个 Pool 取得专用 BO，然后预留同样跨度的 GPUVA，再安装 VM leaf；任一阶段失败都逆序释放已取得的 token。下面的 BO 路径显示专用角色如何阻止普通 Destroy 越权释放；`quiet` 同时核对 Copy 引用和在途执行，不把“未见错误”误当成安静。

这条引用链也解释了为什么内存池章节必须排在双引擎之后：双引擎接纳窗口与全局前缀先独立建立，Pool 才能复用已有的安静判定。在任一生产者仍持有 BO/VA/VM lease 时，销毁只能返回 BUSY；不能只观察 ring head 或把 reset 当作隐式清理。

### BO 角色与静止边界

当前 `reference/kernel/bo.c` 展示 BO 角色与静止边界：Pool 的活块和映射退尽、设备确已安静后，`tu_bo_destroy` 才能回收 backing。

```c
int tu_bo_pool_create(TuTask *owner, u64 context_handle, u64 bytes,
                       TuPool *pool, u64 *handle)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_bo_create_inner(owner, context_handle, bytes, handle, false,
                               pool);
}
#endif

static int tu_bo_destroy_inner(TuTask *owner, u64 context_handle,
                                u64 handle, u32 role, void *pool_token)
{
    TuContext *context;
    TuBo *bo;
    int status = tu_context_resolve(owner, context_handle, &context);

    if (status != TU_UAPI_OK)
        return status;
    bo = tu_bo_owned(owner, context, handle);
    if (!bo)
        return TU_UAPI_STALE;
#if TU_UNIT >= 20
    if (bo->role != role)
        return TU_UAPI_BUSY;
#else
    (void)role;
#endif
#if TU_UNIT >= 29
    if (bo->pool != pool_token)
        return TU_UAPI_BUSY;
#else
    (void)pool_token;
#endif
#if TU_UNIT >= 17
    if (tu_gpu_vm_external_busy(context))
        return TU_UAPI_BUSY;
#endif
    if (bo->references || bo->quarantined)
        return TU_UAPI_BUSY;
    if (tu_vram_free(&tu_bo_arenas[bo->device], bo->arena_offset,
                     bo->bytes) != 0)
        return TU_UAPI_EXECUTION;
    bo->active = false;
    tu_context_put(bo->context);
    bo->context = NULL;
#if TU_UNIT >= 29
    bo->pool = NULL;
#endif
    return TU_UAPI_OK;
}

```

Pool 创建取得 BO 与 GPUVA 的同 Context 引用后才发布块 token；`tu_bo_destroy` 只在全部活块释放、映射撤销且设备 quiet 时可执行。若中途失败，回滚按 VA、BO、Pool 表项的取得顺序逆向归还，不能留下只清空 bitmap 的半个对象。

```c
int tu_bo_destroy(TuTask *owner, u64 context_handle, u64 handle)
{
    return tu_bo_destroy_inner(owner, context_handle, handle,
                                TU_BO_ROLE_PUBLIC, NULL);
}

#if TU_UNIT >= 29
int tu_bo_pool_destroy(TuTask *owner, u64 context_handle, u64 handle,
                        TuPool *pool)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_bo_destroy_inner(owner, context_handle, handle,
                                TU_BO_ROLE_POOL, pool);
}

int tu_bo_pool_quiet(TuTask *owner, TuContext *context, u64 handle,
                      TuPool *pool)
{
    TuBo *bo = tu_bo_owned(owner, context, handle);

    if (!pool || !bo)
        return TU_UAPI_STALE;
    if (bo->pool != pool || bo->role != TU_BO_ROLE_POOL)
        return TU_UAPI_BUSY;
    return bo->quarantined ? TU_UAPI_EXECUTION :
           bo->transfer_refs ? TU_UAPI_BUSY : TU_UAPI_OK;
}

bool tu_bo_pool_retained(const TuPool *pool)
{
    if (!pool)
        return false;
    for (u32 i = 0; i < TU_BO_CAPACITY; ++i) {
        const TuBo *bo = &tu_bos[i];

        if (bo->pool == pool &&
            (bo->active || bo->quarantined || bo->held_page.cpu_addr))
            return true;
```

BO 的 `pool` 指针与 handle 代际形成双向身份检查。特别是 `tu_bo_pool_destroy` 只让相同 owner、Context 与 Pool 销毁；普通 BO 接口没有这个权限。失败时保留对象而非释放 backing，所以后续完成路径仍可归还引用。

### GPUVA 预留凭据

当前 `reference/kernel/gpuva.c` 的 GPUVA 预留 token 绑定原 Context 与 Pool；`tu_gpuva_release` 必须核实私有背书已撤下。

```c
int tu_gpuva_pool_reserve(TuTask *owner, u64 context_handle, u64 bytes,
                          TuPool *pool, u64 *address)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpuva_reserve_inner(owner, context_handle, 0, bytes, address,
                                   pool);
}
#endif

static int tu_gpuva_release_inner(TuTask *owner, u64 context_handle,
                                   u64 address, u64 bytes,
                                   bool module_private
#if TU_UNIT >= 29
                                   , TuPool *pool
#endif
                                   )
{
    TuContext *context;
    int status;

    if (!tu_gpuva_valid(address, bytes))
        return TU_UAPI_INVALID;
    status = tu_context_resolve(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 slot = 0; slot < TU_GPUVA_CAPACITY; ++slot) {
        TuGpuVaRange *range = &tu_gpuva_ranges[slot];

        if (!range->active || range->context != context ||
            range->address != address || range->bytes != bytes)
            continue;
#if TU_UNIT >= 20
        if (range->module_private != module_private)
            return TU_UAPI_BUSY;
#else
        (void)module_private;
#endif
#if TU_UNIT >= 29
        if (range->pool != pool)
            return TU_UAPI_BUSY;
#endif
        if (range->mapping_refs)
            return TU_UAPI_BUSY;
        range->active = false;
        tu_context_put(range->context);
        range->context = NULL;
        return TU_UAPI_OK;
    }
    return TU_UAPI_INVALID;
}

```

`tu_gpuva_release` 接收原 Context 的 reservation 身份，释放前还要确认 Pool 对该 VA 的背书已撤下。数值相同的 GPUVA 在另一 Task 中不构成同一对象，foreign owner 必须返回受检错误；正常清理后原 Context 的 BO/VA 容量恢复。

```c
int tu_gpuva_release(TuTask *owner, u64 context_handle, u64 address,
                     u64 bytes)
{
    return tu_gpuva_release_inner(owner, context_handle, address, bytes,
                                   false
#if TU_UNIT >= 29
                                   , NULL
#endif
                                   );
}

#if TU_UNIT >= 29
int tu_gpuva_pool_release(TuTask *owner, u64 context_handle, u64 address,
                          u64 bytes, TuPool *pool)
```

GPUVA 的 reservation 在 Pool 创建时一次性占用整段地址。块的 Alloc/Free 不重新预留地址；这避免同一块被不同 Context 或普通 VA reservation 偷换。释放前必须确认映射引用和 Pool 身份，而不是拿数值相等的 VA 代替 token。

### VM 映射入口

当前 `reference/kernel/gpu_vm.c` 的 VM 映射入口同时核 BO、VA、Context 和 Pool 身份，成功发布 PTE 后保留独立映射引用。

```c
int tu_gpu_vm_pool_map(TuTask *owner, u64 context_handle, u64 address,
                       u64 bo_handle, u64 bytes, TuPool *pool)
{
    if (!pool)
        return TU_UAPI_INVALID;
    return tu_gpu_vm_map_inner(owner, context_handle, address, bo_handle,
                                0, bytes, TU_VM_ACCESS_R | TU_VM_ACCESS_W,
                                false, pool);
}
#endif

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

#if TU_UNIT >= 26
/* An explicit Reset joined the old worker; its PTEs are no longer installed. */
static bool tu_vm_retired_generation_quiet(TuVmSpace *space)
{
    TuRing *ring = tu_bo_device_ring(space->device);
    volatile u32 *regs = tu_vm_regs(space->device);

    return ring && regs &&
           space->device_generation != ring->generation &&
           regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] ==
               ring->generation &&
           !regs[GPGPU_REG_ERROR_STATUS / sizeof(u32)] &&
           regs[GPGPU_REG_RING_HEAD / sizeof(u32)] ==
               regs[GPGPU_REG_RING_TAIL / sizeof(u32)] &&
           !(regs[GPGPU_REG_GLOBAL_STATUS / sizeof(u32)] &
             GPGPU_STATUS_BUSY);
}
#endif

static int tu_gpu_vm_unmap_inner(TuTask *owner, u64 context_handle,
                                  u64 address, u64 bytes,
                                  bool module_private, void *pool_token)
{
    TuContext *context;
    TuVmMapping *mapping = NULL;
    TuVmSpace *space;
    bool recover = !module_private && !pool_token;
```

VM 层核对 BO、VA、Context 三者的 owner 与 Pool，之后发布 PTE。发布失败保留可诊断状态；成功后映射的独立引用使 Pool Destroy 等待显式 unmap。BO 约束物理 backing，GPUVA 约束虚拟范围，VM 将两者绑定到同一 Context。

### 固定验证与清理

当前 `tests/units/u29.c` 的固定门禁与清理先记录各卡 BO 空闲字节和 Reset 代际，执行后逐卡复核，再压测 Pool 与块句柄复用。

```c
int tu_test_unit29(void)
{
    TuU29Fixture *fixture = &tu_u29_fixture;
    u64 before_bytes[6] = {0};
    u32 before_generation[6] = {0};

    if (!tu_device_count || tu_device_count > 6U)
        return fail("device-count", (int)tu_device_count);
    for (u32 card = 0; card < tu_device_count; ++card) {
        before_bytes[card] = tu_bo_free_bytes(card);
        before_generation[card] = generation(card);
    }

    if (tu_run_user_unit(29U) != 0)
        return fail("user", -1);
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_free_bytes(card) != before_bytes[card] ||
            generation(card) != before_generation[card])
            return fail("task-exit-backend", (int)card);
    if (setup(fixture) || exhausted_bo_slots(fixture) ||
        capacity_blocks(fixture) ||
        uapi_permissions(fixture) || capacity_pools(fixture) ||
        syntax_and_roles(fixture) || cross_pool_handle(fixture) ||
        exhausted_va_slots(fixture) || pool_copy_lifetime(fixture) ||
        opaque_kernel_hold(fixture) || primary_and_reset(fixture))
        return -1;
    if (tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("context-destroy", -1);
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    tu_puts("TU U29 CHECK pools=8 blocks=16 BOslots=64 VAslots=64 peers=");
    tu_print_dec(tu_device_count - 1U);
    tu_puts(" cross-pool, whole-block, Copy/Kernel holds, Reset quiet\n");
    return 0;
}
```

固定用例在调用真实用户程序之前记录每张卡的 BO 空闲字节与 reset generation，返回后逐卡复核；随后再用受信 fixture 压测 8 个 Pool、16 块代际及 64 个 BO/VA 槽位。`TU UNIT PASS unit=29` 只有在所有路径返回成功后才打印。单卡与六卡分别运行 `make -C examples/tutorial run UNIT=29 PROFILE=reference DEVICES=1` 和 `DEVICES=6`；development 使用同样拓扑，但其 TODO 不能由 reference 结果替代。

官方设计参照：[Linux HMM 的迁移与设备私有内存](https://docs.kernel.org/mm/hmm.html)、[DRM VM_BIND locking](https://docs.kernel.org/gpu/drm-vm-bind-locking.html)。本项目采用固定块 token 和私有 VM 接口，按 Task owner、Context 与映射引用管理 Pool 生命周期。

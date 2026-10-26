# 第58章：Host Fast映射缓存实现

配套程序：U57；运行时使用 `UNIT=57`。

[U56](../part-11-transformer-generation/57-asynchronous-fast-operators.md) 已建立异步 Fast GEMV/residual 路径；U57 在每个 Worker 加入十六槽精确 span 缓存。缓存键包含资源身份、代际、VA、长度和权限，值保存物理偏移；运行中映射的生命期由 execution hold 保证。设备等级为 26，累计标记数为 58。

```bash
make -C examples/tutorial run UNIT=57 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=57 PROFILE=reference DEVICES=6
make -C examples/tutorial build UNIT=57 PROFILE=development
```

本章把缓存看作成功翻译的有限备忘录。Context、Root、VM generation、reset generation、VA、长度和访问权限共同限定可复用的内容；下文依次检查命中、失效、重绑和淘汰。

## 一、地址空间与缓存键

### 1. VM 数据结构

`examples/tutorial/reference/device/tu_vm.h` 第 1–30 行：

```c
#ifndef TU_VM_H
#define TU_VM_H

#include <stdbool.h>
#include <stdint.h>

#include "tu_device_abi.h"
#if TU_STAGE >= 26
#include "qemu/thread.h"
#endif
#if TU_HAS_LOCKED_VRAM
#include "tu_memory.h"
#endif

/* The card owns configurations under the BQL.  A dispatch copies one
 * snapshot before workers start; workers never read live MMIO registers. */
typedef struct TuVmConfig {
    uint64_t root;
    uint32_t generation;
    bool enabled;
} TuVmConfig;

typedef struct TuVmSnapshot {
    uint64_t root;
    uint32_t context;
    uint32_t generation;
    bool translated;
} TuVmSnapshot;

typedef struct TuVmFault {
```

缓存不是页表或 BO，首先要看原 VM 状态如何表示。此处的字段决定后续键值能否区分地址空间。任何新捷径都不能抹去这些原始约束。

### 2. 页级翻译的身份

`examples/tutorial/reference/device/tu_vm.h` 第 31–60 行：

```c
    uint32_t va;
    uint32_t context;
    uint32_t access;
    uint32_t reason;
    bool valid;
} TuVmFault;

typedef struct TuVmCounts {
    /* Only successful, observed translated accesses count.  Raw accesses,
     * speculative decode, and faults leave both counters unchanged. */
    uint32_t hits;
    uint32_t misses;
} TuVmCounts;

#define TU_VM_TLB_ENTRIES 16U

typedef struct TuVmTlbEntry {
    uint32_t context;
    uint32_t generation;
    uint32_t vpn;
    uint32_t permissions;
    uint64_t physical_page;
    bool valid;
} TuVmTlbEntry;

typedef struct TuVmTlb {
    TuVmTlbEntry entries[TU_VM_TLB_ENTRIES];
} TuVmTlb;

#if TU_STAGE >= 26
```

这一段保存页表与权限相关状态。Fast cache 的条目身份必须比单独 VA 更强。否则不同 Context 的同一地址会误用旧物理偏移。

### 3. 精确 span 条目

`examples/tutorial/reference/device/tu_vm.h` 第 61–90 行：

```c
#define TU_FAST_CACHE_ENTRIES 16U
typedef struct TuFastCacheEntry {
    uint64_t root, physical;
    uint32_t context, vm_generation, reset_generation;
    uint32_t va, bytes, access;
    bool valid;
} TuFastCacheEntry;

typedef struct TuFastCacheCounters {
    uint32_t hits, misses, invalidations, entries;
} TuFastCacheCounters;

typedef struct TuFastCache {
    QemuMutex lock;
    TuFastCacheEntry entries[TU_FAST_CACHE_ENTRIES];
    TuFastCacheCounters counters;
    uint32_t victim;
} TuFastCache;
#endif

/* Fault and count pointers may be null for a speculative candidate fetch.
 * observe=false must not change either counters or the worker's TLB. */
typedef struct TuVmRun {
    const uint8_t *vram;
    uint64_t vram_size;
#if TU_HAS_LOCKED_VRAM
    TuMemory *memory;
#endif
    const TuVmSnapshot *snapshot;
    TuVmTlb *tlb;
```

`TuVmRun` 把本次执行所用 VRAM 容量、VM snapshot 和 Worker 自己的 TLB 交给地址翻译函数；较高阶段还通过 `TuMemory` 读取受锁保护的显存页。运行期缓存稍后只保存数值化的 VA 跨度、物理起点、权限和身份，不持有 VRAM 的宿主指针。命令提交路径仍负责保留 BO 与映射引用，直到 Worker 停止访问；缓存命中不能延长对象寿命，也不能绕开 reset 后的身份复核。

### 4. 运行期缓存指针

`examples/tutorial/reference/device/tu_vm.h` 第 91–120 行：

```c
    TuVmFault *fault;
    TuVmCounts *counts;
#if TU_STAGE >= 26
    TuFastCache *fast_cache;
    uint32_t reset_generation;
#endif
#if TU_HAS_UNIT_22
    void *wait_opaque;
    bool (*wait_fault)(void *opaque, const TuVmFault *fault);
#endif
} TuVmRun;

bool tu_vm_capture(const TuVmConfig configs[TU_VM_MAX_CONTEXTS],
                   uint32_t flags, uint64_t vram_size,
                   TuVmSnapshot *out_snapshot, TuVmFault *fault);
bool tu_vm_translate(const TuVmRun *run, uint64_t va, uint32_t bytes,
                     uint32_t access, bool observe, uint64_t *out_physical);
void tu_vm_tlb_clear(TuVmTlb *tlb);
void tu_vm_tlb_invalidate(TuVmTlb *tlb, uint32_t context,
                          uint32_t first_vpn, uint32_t pages, bool all);
#if TU_STAGE >= 26
void tu_fast_cache_init(TuFastCache *cache);
void tu_fast_cache_destroy(TuFastCache *cache);
void tu_fast_cache_clear(TuFastCache *cache);
void tu_fast_cache_invalidate(TuFastCache *cache, uint32_t context,
                              uint32_t first_vpn, uint32_t pages, bool all);
void tu_fast_cache_read(TuFastCache *cache, TuFastCacheCounters *out);
bool tu_vm_fast_translate(TuVmRun *run, uint32_t va, uint32_t bytes,
                          uint32_t access, uint64_t *physical);
uint32_t tu_fast_cache_selftest(void);
```

运行结构显式接收 Worker 自己的缓存。调用者不能把它当成全局对象。接口同时暴露清理和只读计数。

### 5. 翻译器的输入检查

`examples/tutorial/reference/device/tu_vm.c` 第 1–30 行：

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
```

Fast cache 的 Miss 仍回到已有翻译器。旧入口负责基本跨度合法性。失败不能填充缓存。

### 6. 页表访问与 TLB

`examples/tutorial/reference/device/tu_vm.c` 第 100–129 行：

```c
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
```

原有 TLB 缓存页级结果。Fast cache 只服务受限算子的 span。两者共享失效条件但保留独立统计。

### 7. 代数与权限

`examples/tutorial/reference/device/tu_vm.c` 第 130–159 行：

```c
        *reason = TU_VM_REASON_MISSING;
#endif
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

bool tu_vm_translate(const TuVmRun *run, uint64_t va, uint32_t bytes,
                     uint32_t access, bool observe, uint64_t *out_physical)
{
    const TuVmSnapshot *snapshot;
    uint32_t vpn, permissions, required, reason = TU_VM_REASON_RANGE;
    uint64_t page, physical;
    TuVmTlbEntry *entry = NULL;
    bool hit = false;

    if (!run || !run->snapshot || !run->vram || !out_physical)
```

VM generation 的变化会让旧翻译失效。R 与 W 也必须按请求分别核对。缓存命中不能升级权限。

## 二、命中、回退和固定容量

### 8. 物理偏移的来源

`examples/tutorial/reference/device/tu_vm.c` 第 160–189 行：

```c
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
```

物理结果来自实际 PTE 解释。条目不能猜测或用上一次指针代替。这样重绑后才有可靠的回退路径。

### 9. 翻译成功路径

`examples/tutorial/reference/device/tu_vm.c` 第 190–219 行：

```c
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

            if (*counter != UINT32_MAX)
                ++*counter;
        }
        if (!hit && entry) {
```

成功意味着地址与权限都已验证。仅这个分支允许形成 Fast 缓存条目。失败路径保留原错误。

### 10. 旧 TLB 失效

`examples/tutorial/reference/device/tu_vm.c` 第 220–249 行：

```c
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
```

已有范围事务会清掉相关页级翻译。Fast cache 接入同一 quiet 点。两个层次不能只清其一。

### 11. 缓存初始化与全清

`examples/tutorial/reference/device/tu_vm.c` 第 250–279 行：

```c
                     (uint64_t)entry->vpn - first_vpn < pages)))
            entry->valid = false;
    }
}

#if TU_STAGE >= 26
static void tu_fast_count(uint32_t *value)
{
    if (*value != UINT32_MAX)
        ++*value;
}

void tu_fast_cache_init(TuFastCache *cache)
{
    memset(cache, 0, sizeof(*cache));
    qemu_mutex_init(&cache->lock);
}

void tu_fast_cache_destroy(TuFastCache *cache)
{
    tu_fast_cache_clear(cache);
    qemu_mutex_destroy(&cache->lock);
}

void tu_fast_cache_clear(TuFastCache *cache)
{
    qemu_mutex_lock(&cache->lock);
    memset(cache->entries, 0, sizeof(cache->entries));
    memset(&cache->counters, 0, sizeof(cache->counters));
    cache->victim = 0;
```

每个 Worker 的缓存锁先初始化再访问。全清对重置与关闭是必要的。计数清零能区分新代与旧代观察。

### 12. 范围失效与计数

`examples/tutorial/reference/device/tu_vm.c` 第 280–309 行：

```c
    qemu_mutex_unlock(&cache->lock);
}

void tu_fast_cache_invalidate(TuFastCache *cache, uint32_t context,
                              uint32_t first_vpn, uint32_t pages, bool all)
{
    qemu_mutex_lock(&cache->lock);
    for (uint32_t i = 0; i < TU_FAST_CACHE_ENTRIES; ++i) {
        TuFastCacheEntry *entry = &cache->entries[i];
        uint32_t vpn = entry->va >> TU_VM_PAGE_SHIFT;

        if (entry->valid && entry->context == context &&
            (all || (vpn >= first_vpn && (uint64_t)vpn - first_vpn < pages))) {
            entry->valid = false;
            --cache->counters.entries;
            tu_fast_count(&cache->counters.invalidations);
        }
    }
    qemu_mutex_unlock(&cache->lock);
}

void tu_fast_cache_read(TuFastCache *cache, TuFastCacheCounters *out)
{
    qemu_mutex_lock(&cache->lock);
    *out = cache->counters;
    qemu_mutex_unlock(&cache->lock);
}

bool tu_vm_fast_translate(TuVmRun *run, uint32_t va, uint32_t bytes,
                          uint32_t access, uint64_t *physical)
```

相交测试只移除确实受影响的条目。无关 span 留存便于发现粗暴全清。读取计数时同样要持锁。

### 13. 命中判定

`examples/tutorial/reference/device/tu_vm.c` 第 310–339 行：

```c
{
    TuFastCache *cache = run->fast_cache;
    const TuVmSnapshot *snapshot = run->snapshot;
    uint64_t translated;

    if (!cache || !snapshot || !snapshot->translated || !bytes || !access ||
        (access & ~(TU_VM_ACCESS_R | TU_VM_ACCESS_W | TU_VM_ACCESS_X)))
        return tu_vm_translate(run, va, bytes, access, true, physical);
    qemu_mutex_lock(&cache->lock);
    for (uint32_t i = 0; i < TU_FAST_CACHE_ENTRIES; ++i) {
        const TuFastCacheEntry *entry = &cache->entries[i];

        if (entry->valid && entry->context == snapshot->context &&
            entry->root == snapshot->root &&
            entry->vm_generation == snapshot->generation &&
            entry->reset_generation == run->reset_generation &&
            va >= entry->va && bytes <= entry->bytes &&
            (uint64_t)va - entry->va <= entry->bytes - bytes &&
            (access & entry->access) == access) {
            *physical = entry->physical + (va - entry->va);
            tu_fast_count(&cache->counters.hits);
            qemu_mutex_unlock(&cache->lock);
            return true;
        }
    }
    tu_fast_count(&cache->counters.misses);
    qemu_mutex_unlock(&cache->lock);

    if (!tu_vm_translate(run, va, bytes, access, true, &translated))
        return false;
```

缓存命中先要求条目仍有效，且 Context、页表 root、VM generation 和设备 reset generation 都与本次运行快照相同；任一身份变化都要重新走页表。请求的所有 R/W/X 权限位必须包含在条目权限内，起点及整个 `bytes` 范围也必须落在缓存跨度内，减法比较避免终点加法溢出。满足这些条件时，返回 `entry->physical + (va - entry->va)`，即条目物理起点加页内偏移，同时增加 hit 计数。找不到可用条目则增加 miss，解锁后调用 `tu_vm_translate` 做正常页表遍历，遍历失败不能伪造物理地址。

### 14. Miss 回退与自测入口

`examples/tutorial/reference/device/tu_vm.c` 第 340–369 行：

```c
    qemu_mutex_lock(&cache->lock);
    TuFastCacheEntry *entry = &cache->entries[cache->victim];
    if (!entry->valid)
        ++cache->counters.entries;
    *entry = (TuFastCacheEntry){.root = snapshot->root,
                                .physical = translated,
                                .context = snapshot->context,
                                .vm_generation = snapshot->generation,
                                .reset_generation = run->reset_generation,
                                .va = va, .bytes = bytes, .access = access,
                                .valid = true};
    cache->victim = (cache->victim + 1U) % TU_FAST_CACHE_ENTRIES;
    qemu_mutex_unlock(&cache->lock);
    *physical = translated;
    return true;
}

/* A deterministic device-side contract probe uses the same locked memory and
 * translation functions as workers, with private synthetic page tables. */
uint32_t tu_fast_cache_selftest(void)
{
    const uint64_t size = 3U * 1024U * 1024U;
    uint8_t *vram = g_malloc0(size);
    TuMemory memory;
    TuFastCache cache;
    TuVmSnapshot snapshot = {.root = 0x1000U, .context = 0U,
                              .generation = 7U, .translated = true};
    TuVmFault fault = {0};
    TuVmCounts tlb_counts = {0};
    TuVmRun run = {.vram = vram, .vram_size = size, .memory = &memory,
```

Miss 继续使用原翻译，只有成功才填入固定槽。容量有界使内存开销可预测。自测不借用客体映射。

## 三、失效、重置和 Worker

### 15. Miss 到 Hit

`examples/tutorial/reference/device/tu_vm.c` 第 370–399 行：

```c
                   .snapshot = &snapshot, .fault = &fault,
                   .counts = &tlb_counts, .fast_cache = &cache,
                   .reset_generation = 7U};
    TuFastCacheCounters before, after;
    uint64_t physical = 0;
    uint32_t passed = 0;

    tu_memory_init(&memory, vram, size);
    tu_fast_cache_init(&cache);
    stq_le_p(vram + 0x1000U, 0x2000U | TU_VM_PTE_VALID);
    stq_le_p(vram + 0x3000U, 0x4000U | TU_VM_PTE_VALID);
    for (uint32_t vpn = 1U; vpn <= 17U; ++vpn)
        stq_le_p(vram + 0x2000U + vpn * 8U,
                 ((uint64_t)(vpn + 1U) << 16) |
                 TU_VM_PTE_VALID | TU_VM_PTE_LEAF | TU_VM_PTE_R);
    stq_le_p(vram + 0x4000U + 8U,
             0x230000U | TU_VM_PTE_VALID | TU_VM_PTE_LEAF | TU_VM_PTE_R);

    if (tu_vm_fast_translate(&run, 0x10000U, 16U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x20000U &&
        tu_vm_fast_translate(&run, 0x10004U, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x20004U) {
        tu_fast_cache_read(&cache, &after);
        if (after.misses == 1U && after.hits == 1U && after.entries == 1U)
            passed |= 1U;
    }
    tu_fast_cache_read(&cache, &before);
    if (tu_vm_fast_translate(&run, 0x1000cU, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x2000cU &&
        tu_vm_fast_translate(&run, 0x1000dU, 4U, TU_VM_ACCESS_R,
```

合成内存与页表给出固定物理答案。先 Miss 后 Hit 的计数变化由代码直接检查。单凭任务能完成不能证明缓存工作。

### 16. 身份与权限负例

`examples/tutorial/reference/device/tu_vm.c` 第 400–429 行：

```c
                             &physical) && physical == 0x2000dU) {
        tu_fast_cache_read(&cache, &after);
        if (after.hits == before.hits + 1U &&
            after.misses == before.misses + 1U)
            passed |= 4U;
    }
    tu_fast_cache_read(&cache, &before);
    if (!tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_W,
                              &physical) && fault.valid &&
        fault.reason == TU_VM_REASON_PERMISSION) {
        tu_fast_cache_read(&cache, &after);
        if (after.hits == before.hits && after.entries == before.entries)
            passed |= 8U;
    }
    fault = (TuVmFault){0};
    snapshot.context = 1U;
    tu_fast_cache_read(&cache, &before);
    if (tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x20000U) {
        snapshot.root = 0x3000U;
        if (tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                                 &physical) && physical == 0x230000U) {
            tu_fast_cache_read(&cache, &after);
            if (after.misses == before.misses + 2U)
                passed |= 2U;
        }
    }
    snapshot.root = 0x1000U;
    snapshot.context = 0U;
    if (tu_vm_fast_translate(&run, 0x20000U, 4U, TU_VM_ACCESS_R,
```

同一 VA 在不同身份下不能共享条目。只读命中不授予写权限。末端越界也必须返回原翻译结果。

### 17. 范围与重绑负例

`examples/tutorial/reference/device/tu_vm.c` 第 430–459 行：

```c
                             &physical) && physical == 0x30000U) {
        tu_fast_cache_read(&cache, &before);
        tu_fast_cache_invalidate(&cache, 0U, 1U, 1U, false);
        tu_fast_cache_read(&cache, &after);
        snapshot.context = 1U;
        if (after.invalidations > before.invalidations &&
            tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                                 &physical) && physical == 0x20000U) {
            snapshot.context = 0U;
            tu_fast_cache_read(&cache, &before);
            if (tu_vm_fast_translate(&run, 0x20000U, 4U,
                                     TU_VM_ACCESS_R, &physical)) {
                tu_fast_cache_read(&cache, &after);
                if (after.hits == before.hits + 1U)
                    passed |= 16U;
            }
        }
    }
    snapshot.context = 1U;
    tu_fast_cache_invalidate(&cache, 1U, 1U, 1U, false);
    stq_le_p(vram + 0x2000U + 8U,
             0x220000U | TU_VM_PTE_VALID | TU_VM_PTE_LEAF | TU_VM_PTE_R);
    if (tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x220000U)
        passed |= 32U;
    tu_fast_cache_read(&cache, &before);
    run.reset_generation = 8U;
    if (tu_vm_fast_translate(&run, 0x10000U, 4U, TU_VM_ACCESS_R,
                             &physical) && physical == 0x220000U) {
        tu_fast_cache_read(&cache, &after);
```

失效只影响重叠区域。重新绑定同一 VA 时要求拿到新偏移。测试直接防止缓存把旧 BO 的位置借给新 BO。

### 18. 重置与淘汰负例

`examples/tutorial/reference/device/tu_vm.c` 第 460–483 行：

```c
        if (after.misses == before.misses + 1U)
            passed |= 64U;
    }
    tu_fast_cache_clear(&cache);
    snapshot.context = 0U;
    for (uint32_t vpn = 1U; vpn <= 17U; ++vpn)
        if (!tu_vm_fast_translate(&run, vpn << 16, 4U,
                                  TU_VM_ACCESS_R, &physical))
            break;
    tu_fast_cache_read(&cache, &before);
    if (before.entries == TU_FAST_CACHE_ENTRIES &&
        before.misses == 17U &&
        tu_vm_fast_translate(&run, 0x10000U, 4U,
                             TU_VM_ACCESS_R, &physical)) {
        tu_fast_cache_read(&cache, &after);
        if (after.misses == 18U && after.hits == 0U)
            passed |= 128U;
    }
    tu_fast_cache_destroy(&cache);
    tu_memory_destroy(&memory);
    g_free(vram);
    return passed;
}
#endif
```

重置 generation 变化令旧条目不可命中。超过十六槽触发可观察的淘汰。自测最终销毁私有锁和内存。

### 19. Worker上下文

`examples/tutorial/reference/device/tu_worker.c` 第 255–283 行：

```c
        snapshot = pool->vm_snapshot;
        vm = (TuVmRun) {
            .vram = pool->vram,
            .vram_size = pool->vram_size,
#if TU_HAS_LOCKED_VRAM
            .memory = pool->memory,
#endif
            .snapshot = &snapshot,
            .tlb = TU_STAGE >= 15 ? &pool->tlb[id] : NULL,
            .fault = &vm_fault,
            .counts = &vm_counts,
#if TU_STAGE >= 26
            .fast_cache = &pool->fast_cache[id],
            .reset_generation = pool->reset_generation,
#endif
#if TU_HAS_UNIT_22
            .wait_opaque = &wait_context,
            .wait_fault = tu_worker_wait_fault,
#endif
        };
#endif
        generation = pool->dispatch_generation;
#if TU_STAGE >= 22
        if (pool->cycle && pool->cycle->armed && cta == 0) {
            tu_cycle_emit(pool->cycle, TU_CYCLE_WORKER_BEGIN,
                          id, 0, 0, 0, 0, 0, 0);
            tu_cycle_emit(pool->cycle, TU_CYCLE_RESIDENT,
                          id, 0, 0, 0, 0, 0, 0);
        }
```

执行时传入自己的 TLB 和 Fast cache。每个 Worker 独立，六卡也不会共享槽。真正的数据访问仍在 TuMemory 锁中。

### 20. Worker 创建

`examples/tutorial/reference/device/tu_worker.c` 第 385–413 行：

```c
#endif
    qemu_mutex_init(&pool->lock);
    qemu_cond_init(&pool->wake);
    qemu_cond_init(&pool->quiet);
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id) {
        TuWorkerThread *worker = &pool->workers[id];
#if TU_STAGE >= 26
        tu_fast_cache_init(&pool->fast_cache[id]);
#endif

        worker->pool = pool;
        worker->index = id;
        qemu_thread_create(&worker->thread, id ? "tu-cta1" : "tu-cta0",
                           tu_worker_thread, worker, QEMU_THREAD_JOINABLE);
    }
}

bool tu_worker_submit(TuWorkerPool *pool, const GPGPUCommand *command
#if TU_STAGE >= 14
                      , const TuVmSnapshot *snapshot
#endif
#if TU_STAGE >= 17 || TU_HAS_UNIT_22
                      , uint32_t reset_generation
#endif
#if TU_STAGE >= 17
                      , uint64_t engine_seq
#endif
                      )
{
    bool accepted = false;

    qemu_mutex_lock(&pool->lock);
```

创建阶段逐个初始化缓存实例。少初始化一个 Worker 会在并发负载下暴露。固定槽位数不依赖任务提交数量。

### 21. 重置清理

`examples/tutorial/reference/device/tu_worker.c` 第 515–543 行：

```c
#if TU_STAGE >= 14
    memset(&pool->vm_fault, 0, sizeof(pool->vm_fault));
    memset(&pool->vm_counts, 0, sizeof(pool->vm_counts));
#if TU_HAS_UNIT_22
    pool->wait_fault = (TuWorkerWaitFault){0};
    pool->wait_resumed = false;
    pool->wait_invalidated = false;
#endif
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_vm_tlb_clear(&pool->tlb[id]);
#if TU_STAGE >= 26
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_fast_cache_clear(&pool->fast_cache[id]);
#endif
#endif
    qemu_mutex_unlock(&pool->lock);
}

#if TU_STAGE >= 14
bool tu_worker_quiet(TuWorkerPool *pool)
{
    bool quiet;

    qemu_mutex_lock(&pool->lock);
    quiet = !pool->active && !pool->running;
    qemu_mutex_unlock(&pool->lock);
    return quiet;
}

```

重置先让旧执行安静，再清空缓存。旧代完成不得在清空后重填。这里沿用已有 Worker 重置状态机。

## 四、固定负例与真实证据

### 22. 事务失效

`examples/tutorial/reference/device/tu_worker.c` 第 545–573 行：

```c
                              uint32_t first_vpn, uint32_t pages, bool all)
{
    qemu_mutex_lock(&pool->lock);
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_vm_tlb_invalidate(&pool->tlb[id], context, first_vpn, pages, all);
#if TU_STAGE >= 26
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_fast_cache_invalidate(&pool->fast_cache[id], context,
                                 first_vpn, pages, all);
#endif
    qemu_mutex_unlock(&pool->lock);
}

void tu_worker_tlb_clear(TuWorkerPool *pool)
{
    qemu_mutex_lock(&pool->lock);
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_vm_tlb_clear(&pool->tlb[id]);
#if TU_STAGE >= 26
    for (uint32_t id = 0; id < TU_WORKER_COUNT; ++id)
        tu_fast_cache_clear(&pool->fast_cache[id]);
#endif
    qemu_mutex_unlock(&pool->lock);
}
#endif

#if TU_STAGE >= 26
void tu_worker_fast_counters(TuWorkerPool *pool, TuFastCacheCounters *out)
{
```

VM quiet 事务同时传播给 TLB 与 Fast cache。范围、Context 和全清语义由同一调用点决定。它不是独立的无序后台清理。

### 23. 设备侧 quiet 门

`examples/tutorial/reference/device/tu_device.c` 第 225–253 行：

```c
    case TU_REG_VM_ROOT_LO:
    case TU_REG_VM_ROOT_HI:
    case TU_REG_VM_GENERATION:
        if (config->enabled)
            break;
        if (address == TU_REG_VM_ROOT_LO)
            config->root = (config->root & 0xffffffff00000000ULL) | word;
        else if (address == TU_REG_VM_ROOT_HI)
            config->root = (config->root & 0xffffffffULL) |
                           ((uint64_t)word << 32);
        else
            config->generation = word;
        tu_worker_tlb_invalidate(&card->workers, card->vm_selected,
                                  0, 0, true);
        return true;
    case TU_REG_VM_CONTROL:
        if (word & ~TU_VM_CONTROL_ENABLE)
            break;
        if (!word) {
            /* Disable blocks new VM dispatches but retains unrelated TLB
             * entries, allowing the next range invalidation to be tested. */
            config->enabled = false;
            return true;
        }
        root = config->root;
        if (!config->generation ||
            (root & (TU_VM_TABLE_ALIGN - 1U)) ||
            root > TU_BAR2_SIZE ||
            TU_VM_TABLE_ALIGN > TU_BAR2_SIZE - root)
```

设备收到映射变更先等待 Worker 安静。PTE 发布和缓存失效在同一事务边界。这样读者不会同时看到新页表和旧缓存。

### 24. 只读 MMIO 证据

`examples/tutorial/reference/device/tu_device.c` 第 1300–1328 行：

```c
    case TU_REG_VM_ROOT_HI:
        return (uint32_t)(card->vm_config[card->vm_selected].root >> 32);
    case TU_REG_VM_GENERATION:
        return card->vm_config[card->vm_selected].generation;
    case TU_REG_VM_CONTROL:
        return card->vm_config[card->vm_selected].enabled ?
               TU_VM_CONTROL_ENABLE : 0;
    case TU_REG_VM_INVALIDATE:
        return card->vm_invalidate_serial;
    case TU_REG_VM_RANGE_START_VA:
        return card->vm_range_start;
    case TU_REG_VM_RANGE_PAGES:
        return card->vm_range_pages;
    case TU_REG_VM_FAULT_VA:
        return card->vm_fault.valid ? card->vm_fault.va : 0;
    case TU_REG_VM_FAULT_CONTEXT:
        return card->vm_fault.valid ? card->vm_fault.context : 0;
    case TU_REG_VM_FAULT_ACCESS:
        return card->vm_fault.valid ? card->vm_fault.access : 0;
    case TU_REG_VM_FAULT_REASON:
        return card->vm_fault.valid ? card->vm_fault.reason : 0;
#if TU_STAGE >= 15
    case TU_REG_VM_TLB_HITS:
        return card->vm_counts.hits;
    case TU_REG_VM_TLB_MISSES:
        return card->vm_counts.misses;
#endif
#if TU_STAGE >= 26
    case TU_REG_FAST_CACHE_SELFTEST:
```

MMIO 把 Hit、Miss、失效、Entry 和自测位图公开。固定程序读取真实设备状态。日志里的口头声明不能替代这些数值。

### 25. 真实路径计数

`examples/tutorial/tests/units/u57.c` 第 1–28 行：

```c
#include "tu_test_support.h"
#include "tu_device_abi.h"
#include "bo.h"

static u32 counter(u32 card, u32 offset)
{
    volatile u32 *base = (volatile u32 *)tu_devices[card].bar[0].addr;
    return base[offset / 4U];
}

int tu_test_unit57(void)
{
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (counter(card, TU_REG_FAST_CACHE_SELFTEST) !=
            TU_FAST_CACHE_SELFTEST_ALL)
            return -1;
        u32 hits = counter(card, TU_REG_FAST_CACHE_HITS);
        u32 misses = counter(card, TU_REG_FAST_CACHE_MISSES);
        u32 invalidations = counter(card, TU_REG_FAST_CACHE_INVALIDATIONS);
        u32 entries = counter(card, TU_REG_FAST_CACHE_ENTRIES);

        /* U56's two identical queued GEMVs use one held VM map.  Its
         * teardown then invalidates only this context's cached spans. */
        if (!hits || !misses || !invalidations || entries) {
            tu_puts("TU U57 CACHE FAIL card="); tu_print_dec(card);
            tu_puts(" hit/miss/invalidate/entry="); tu_print_dec(hits);
            tu_puts("/"); tu_print_dec(misses);
            tu_puts("/"); tu_print_dec(invalidations);
```

固定程序同时要求自测全位与实际 Hit/Miss。U56 的重复 GEMV 产生真实命中。卸载后的 Entry 必须为零。

### 26. 重置后复用

`examples/tutorial/tests/units/u57.c` 第 29–49 行：

```c
            tu_puts("/"); tu_print_dec(entries); tu_puts("\n");
            return -1;
        }
        if (tu_ring_init(tu_bo_device_ring(card), &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0 ||
            counter(card, TU_REG_FAST_CACHE_HITS) ||
            counter(card, TU_REG_FAST_CACHE_MISSES) ||
            counter(card, TU_REG_FAST_CACHE_INVALIDATIONS) ||
            counter(card, TU_REG_FAST_CACHE_ENTRIES))
            return -1;
    }
    if (tu_run_user_unit(56U))
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (!counter(card, TU_REG_FAST_CACHE_HITS) ||
            !counter(card, TU_REG_FAST_CACHE_MISSES) ||
            counter(card, TU_REG_FAST_CACHE_ENTRIES))
            return -1;
    tu_puts("TU U57 CHECK cache=per-worker hit-miss=observed invalidation=observed reset=clear replay=pass\n");
    return 0;
}
```

先检查重置将计数清零，再跑新 Task。若缓存只是一次性状态，复用检查会失败。最后才输出累计 U57 marker。

## 五、验收与参照边界

参考运行须同时看到 `TU U57 CHECK`、`TU UNIT PASS unit=57` 与外层 `TU RUN PASS unit=57 ... markers=58`。单卡和六卡的自测覆盖 Miss→Hit、身份隔离、子 span、降权、范围失效、重绑、代数和淘汰；真实路径还要求计数与重置归零。development 完成实现后须独立运行；正式吞吐在 [U60](61-integrated-system-workload.md#正式-qwen-性能运行) 记录。

[Linux kref](https://docs.kernel.org/core-api/kref.html) 提供异步引用寿命的参照；本章的 execution hold 维持映射到完成点。[Linux DMA API](https://docs.kernel.org/core-api/dma-api-howto.html) 帮助区分设备地址与 CPU 指针；缓存只保留物理偏移。[CUDA VMM](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/virtual-memory-management.html) 提供保留、映射和权限边界参照；[U58](59-reset-and-recovery.md) 将用 reset 检查缓存代际失效后旧 hold 与新任务的隔离。

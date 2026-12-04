# 第05章：IOMMU 实现：故障与安全回收

> 本章沿用 [U04](04-iommu-page-tables.md) 的设备目录与 Sv39 根；
> 验证故障与回收边界后进入 [U06](../part-02-simt-execution/07-rv32-simt.md) 的 RV32 执行路径。

## 映射状态

U04 已让每张 PCI GPGPU 卡通过自己的 RID 找到设备上下文和
Sv39 页表，累计 U03 的 DMA 可以用非恒等 IOVA 正向传输，
并在成功完成后撤销租约。本章不另造一套正向 map/unmap，
而是检验拒绝、故障和 reset 时何时仍须保留翻译与 backing。
映射不是永久别名，而是带卡号、方向、页数与存活状态的临时租约。
故障队列报告拒绝原因，却不能单独证明设备已停在可回收边界。

真实 GPU 驱动同样要区分 CPU backing 与给设备使用的 DMA 地址，
并在设备完成后撤销映射；这里选用 RISC-V IOMMU 的 CQ/FQ
和项目已有的 ring fence/reset 落实这条生命周期。
本章实现位于 `development/kernel/iommu.c` 及 `kernel/ring.c` 的映射持有与回收，固定测试位于 `tests/kernel/stage05.c`。

映射函数入口接受 CPU 物理地址、字节数和设备是否写 backing。
它输出 `TuIommuMap *` 句柄及 IOVA；句柄属于驱动，IOVA 才能
写进 GPU 命令。上传 H2D 时设备读 guest RAM，叶 PTE 给 `R`；
下载 D2H 时设备写 guest RAM，叶 PTE 额外给 `W`。
这个方向位约束的是设备在 guest RAM 上的权限，不是 CPU
能否读取 staging 页，也不是 BAR2 VRAM 的读写权限。

| 一次 DMA 的对象 | 保存的位置 | 何时有效 |
|---|---|---|
| CPU backing 的 PA | `TuIommuMap.physical` | 分配到释放之间 |
| 设备使用的 IOVA | 映射句柄、wire 描述符 | 成功发布到撤销完成之间 |
| GPU 命令 seqno | 本卡 ring 与 `TuIommuOp` 台账 | 这一代 reset 内 |
| IOMMU 叶 PTE | 每卡 L0 表 | 翻译租约存活期间 |
| GPU 完成 fence | BAR0 完成寄存器 | 成功退休后单调推进 |

这五种状态不能合并成一个布尔值。映射成功不代表命令已经提交，
ring HEAD 消费槽也不代表 DMA 已完成；成功 fence 到达后，
还须撤销翻译并完成 IOMMU 失效，IOVA 才能复用。若设备故障，成功
fence 不会替它证明静止，必须确认 reset 或其它可靠的停止边界。
如果发布后的 CQ 失效失败，当前实现进入不返回的 fail-stop，
使调用栈无法继续把 backing 回收到其他用途；恢复需要重启系统。

## 容量检查

U04 已用真实 H2D/D2H 跑通 map、提交、成功退休与 unmap；
这里复查负向输入会触碰的资源。每卡窗口从 `0x100000000`
到 `0x13fffffff`，长度 1 GiB，
按 4 KiB 切成 262144 个页位。每卡有独立 `occupied` 位图，
允许卡 A 和卡 B 拿到相同数值 IOVA，却映射到不同 PA。
当前最多 128 个映射句柄槽；页位和句柄槽是不同资源，
可能一个先耗尽。页表的根、L1 和 L0 本身不占这个 IOVA
窗口，也不会通过一次 unmap 跟随 backing 回收。

```c
typedef struct TuIommuMap {
    u64 physical;
    u64 iova;
    u32 card;
    u32 first_page;
    u32 pages;
    bool device_writes;
    bool live;
} TuIommuMap;

typedef struct TuIommuFault {
    u64 iova;
    u32 rid;
    u32 access;
    u32 cause;
} TuIommuFault;
```

`TuIommuMap` 是驱动管理的一条租约，不是直接放进 DDT 的硬件 DC。
`physical/iova` 记下这次绑定的两端，`first_page/pages`
指出位图和 L0 叶项范围，`card` 使撤销落回原 domain。
`device_writes` 留下最初权限方向，`live` 防止重复释放。
故障结构则是 FQ 记录的解码视图，`rid` 和 `iova`
帮测试确认哪张卡对哪个地址进行了被拒绝的访问。

```c
static bool used(const TuIommuDomain *domain, u32 page)
{
    return (domain->occupied[page / 64U] >> (page % 64U)) & 1ULL;
}

static void set_used(TuIommuDomain *domain, u32 page, bool present)
{
    u64 mask = 1ULL << (page % 64U);
    if (present)
        domain->occupied[page / 64U] |= mask;
    else
        domain->occupied[page / 64U] &= ~mask;
}
```

两个小函数是每卡 IOVA 分配器的位图基础，`page/64`
选字，`page%64` 选该字中的位。它们不会访问硬件寄存器，
因此设置位不等于翻译已对 IOMMU 生效；真正发布还要填叶 PTE、
执行 release 和 CQ 失效栅栏。位清除也必须放在撤销同步后，
否则下一次 map 可能抢到设备缓存仍指向旧 backing 的 IOVA。

### 容量边界

U04 的正向映射已经用过这个入口；U05 要确认不合法请求在
发布前被拒绝。入口先把物理起点向下取整到 4 KiB，把页内偏移保留下来，
再用 `offset+bytes` 向上取整算所需页数。检查请求非零、
CPU 物理范围处于 `KERNBASE..PHYSTOP`，且加上字节数不越界。
虽然当前 ring DMA 命令只允许一次传输留在单页内，映射器本身
按页数处理，因此“映射器可建多页”不能被误写成“本阶段
命令支持任意跨页复制”。测试仍以固定单页 DMA 约束为准。

```c
u64 base = physical & ~(u64)(RV_IOMMU_PAGE_SIZE - 1U);
u64 offset = physical - base;
u64 page_count = (offset + bytes + RV_IOMMU_PAGE_SIZE - 1U) /
                 RV_IOMMU_PAGE_SIZE;
u32 first = TU_IOVA_PAGES;

if (!ready || card >= tu_device_count || !handle || !iova || !bytes ||
    physical < KERNBASE || physical >= PHYSTOP ||
    bytes > PHYSTOP - physical || !page_count ||
    page_count > TU_IOVA_PAGES)
    return -1;
domain = &domains[card];
if (!domain->attached || domain->quarantined)
    return -1;
```

这段是 `tu_iommu_map` 的输入门槛，`ready` 表示 setup 完成，
`attached` 表示本卡 DC 已发布。页数用更宽的 `u64`
临时量保存，防止把 `offset+bytes` 过早截断到 32 位。
若 `physical=PHYSTOP-32` 却请求 64 字节，范围检查必须拒绝，
U05 固定测试用这个边界输入验证不会留下 live 映射。
`quarantined` 入口检查阻止使用异常 domain，但发布后失效失败
会立即 fail-stop，因此它不是“标记后继续运行”的恢复机制。

```c
for (u32 slot = 0; slot < TU_MAP_SLOTS; slot++) {
    if (!domain->maps[slot].live) {
        record = &domain->maps[slot];
        break;
    }
}
for (u32 start = 0; record && start <= TU_IOVA_PAGES - page_count;) {
    u32 at = 0;
    while (at < page_count && !used(domain, start + at))
        at++;
    if (at == page_count) {
        first = start;
        break;
    }
    start += at + 1U;
}
if (first == TU_IOVA_PAGES)
    return -1;
```

先找空句柄，再在本卡位图中找足够长的连续页段；
任意资源不足都会保持输出不可用并返回错误。
`start += at+1` 跳过遇到的第一个已占用页，避免对相同
前缀反复逐页比较。分配策略偏向最低可用 IOVA，
所以释放后很可能再次得到同一数值；正因为会复用，
撤销路径的 IOATC 失效必须确实完成。

## 发布与失败

U04 已说明成功发布叶项后如何把 IOVA 交给 ring；此处重点
看发布与失败交界。找到空洞后，驱动确保每个涉及的 2 MiB 段有一张 L0 表，
再依次填叶项。每个叶项写入对应 backing 的 PA 页号，
权限以 DMA 方向选择；IOVA 的页内偏移与原 `physical`
地址相同。中间表页可以保留供下一次映射复用，
但叶 PTE 和占用位只属于当前租约，撤销时都必须清理。

> **示意片段**：发布失败时保留什么 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
for (u32 page = first; page < first + page_count; page++) {
    u32 table = page / 512U;
    u32 entry = page % 512U;
    u64 pa = base + ((u64)(page - first) << 12);
    u64 perm = RV_IOMMU_PTE_V | RV_IOMMU_PTE_R | RV_IOMMU_PTE_U |
               RV_IOMMU_PTE_A | RV_IOMMU_PTE_D;
    if (device_writes)
        perm |= RV_IOMMU_PTE_W;
    ((u64 *)domain->l0_pa[table])[entry] = (pa >> 2) | perm;
    set_used(domain, page, true);
}
mmio_release();
if (invalidate(card, false)) {
    domain->quarantined = true;
    tu_iommu_failstop("map publication fence");
}
```

叶 PTE 必须满足 `V/R/U/A/D`，设备写方向再含 `W`；
`X` 不开放，非叶表指针只含 `V`。`mmio_release`
先让页表写入可见，`invalidate` 发送带本卡 PSCID 的
`IOTINVAL.VMA`，再以 `IOFENCE.C` 确认先前命令完成。
发布后失效失败时不能把 IOVA 再分给别的物理页，
所以当前实现记录异常并进入不返回的 fail-stop。
这防止调用者沿错误路径释放尚可能被 DMA 访问的 backing。
容量或地址拒绝发生在发布前，仍可作为普通错误返回。

```c
*record = (TuIommuMap){.physical = physical,
                       .iova = RV_IOMMU_IOVA_BASE +
                               ((u64)first << 12) + offset,
                       .card = card, .first_page = first,
                       .pages = (u32)page_count,
                       .device_writes = device_writes,
                       .live = true};
*handle = record;
*iova = record->iova;
return 0;
```

这是映射函数成功出口；只有 CQ 同步完成后才把句柄和
IOVA 交给调用者。`first<<12` 选 IOVA 页，`offset`
保留原物理地址的页内偏移，因此设备看到的有效起点
对应请求的第一个字节。`physical` 不被替换，便于回收
时核对 backing 所有者；真正发到 PCI 总线的是 `iova`。
如果调用者只拿到非零整数却忽略 `handle`，将无法安全撤销租约。

## 操作记录

U04 已展示直接 Ring 如何把 CPU 物理地址转写成 IOVA，
并在成功完成后撤销。KMD 的普通 DMA API 仍接收 CPU 物理地址，方便 [U03](03-ring-dma-irq.md)
和后续上传调用者复用接口；设备命令中的 `kernel_addr` 才改为 IOVA。
但 ring 槽会回绕，调用者也可能只短暂持有一个 `TuRing` 句柄，
所以不能把映射所有权放在槽或这个句柄里。当前 `reference/kernel/ring.c`
使用按卡索引的 `tu_iommu_ops` 台账保存已接受操作，记录 reset 代、
全局 seq、引擎完成序号，以及此操作借用的一个或多个映射。

```c
typedef struct {
    TuIommuMap *maps[TU_IOMMU_OP_MAPS];
    DmaBuffer clone;
    u64 seqno;
#if TU_HAS_UNIT_36
    u64 engine_seq;
    u32 engine;
#endif
    u32 count;
    u32 generation;
    bool active;
} TuIommuOp;

/* Card-owned: a temporary TuRing handle must not own accepted DMA pages. */
static TuIommuOp tu_iommu_ops[TU_CARD_COUNT][TU_IOMMU_OP_CAPACITY];
```

`TuIommuOp` 是软件生命周期记录，不会送入 IOMMU CQ 或 GPU 命令环。
直接 DMA 通常只用一项 `maps`；后续 resident IB 可把多个内部 DMA
地址与克隆的 IB 页放在同一项操作里，故不能再按单映射 ring 槽解释。
`active` 表示台账项被占用；发布前已给本次操作分配 `seqno`，只有命令真正发布后，这个序号才标识在途工作。预备失败可清理未发布项，已发布项必须按同代 generation 等待完成或静止边界。

U04 已给出直接 DMA 的 `tu_iommu_prepare` 和 doorbell 代码，
并在本代完成后退休正向租约。这里保留台账结构，是为了分析
故障时哪些映射仍属于已发布操作：尚未发布的预备项可直接清理；已发布且代号匹配的项必须等可证明的停止边界。
## 故障静止与撤销

正常路径以设备成功完成为退休界线，ring HEAD 消费槽不够。
后期 Copy 引擎可能在全局 Compute 前缀尚未完成时先退休，
因此台账同时观察全局 completed 和该操作的引擎完成序号。
只有代号仍匹配、其中一个对应水位已到，才处理这项操作。
reset 路径只可在新 generation 的确认同时证明设备停止后使用。

普通故障也可能在不 reset 的情况下变成可报告的终态，但需要更强的
静止观察：同代 reset generation、粘性的 `ERROR`、`BUSY=0`，
以及双引擎的 `ENGINE_BUSY=0`。驱动先读一遍这些状态，执行 acquire，
再读一遍，以避免在状态变化边缘用一次旧读数释放租约。
这些条件成立后仅退休本代已发布操作的映射与克隆页；KMD 的
外部 backing 租约、错误状态、引擎窗口和 ticket 仍保持原状态。

```c
static bool tu_ring_fault_quiet_iommu(TuRing *ring, u32 generation)
{
    u32 status;

    if (ring->generation != generation ||
        *tu_reg(ring, GPGPU_REG_RESET_GENERATION) != generation)
        return false;
    status = *tu_reg(ring, GPGPU_REG_GLOBAL_STATUS);
    if ((status & (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY)) !=
        GPGPU_STATUS_ERROR ||
        !*tu_reg(ring, GPGPU_REG_ERROR_STATUS)
#if TU_HAS_UNIT_36
        || *tu_reg(ring, TU_REG_ENGINE_BUSY)
#endif
        )
        return false;
    mmio_acquire();
    if (ring->generation !=
            *tu_reg(ring, GPGPU_REG_RESET_GENERATION) ||
        (*tu_reg(ring, GPGPU_REG_GLOBAL_STATUS) &
         (GPGPU_STATUS_ERROR | GPGPU_STATUS_BUSY)) !=
            GPGPU_STATUS_ERROR ||
        !*tu_reg(ring, GPGPU_REG_ERROR_STATUS)
#if TU_HAS_UNIT_36
        || *tu_reg(ring, TU_REG_ENGINE_BUSY)
#endif
        )
        return false;
    u32 card = tu_card_index(ring);
    for (u32 i = 0; i < TU_IOMMU_OP_CAPACITY; i++) {
        TuIommuOp *op = &tu_iommu_ops[card][i];
        if (op->active && op->seqno && op->generation == generation)
            tu_iommu_op_drop(op);
    }
    return true;
}
```

这段位于 `reference/kernel/ring.c`，只用于当前实现可观察的
故障静止边界；缺一个条件就返回“尚未就绪”并保留台账。
第二次读数依旧为静止状态时，`tu_iommu_op_drop` 才撤销已发布映射。
它没有暗中写 reset 控制寄存器，也没有清错误、重建引擎窗口或修改
调用者 ticket；这些动作需要单独的恢复协议，不能由一次 FQ 记录推断。

```c
static void tu_iommu_op_drop(TuIommuOp *op)
{
    for (u32 i = op->count; i; i--)
        if (tu_iommu_unmap(op->maps[i - 1U]))
            tu_iommu_failstop("operation unmap");
    if (op->clone.cpu_addr)
        dma_free_pages(&op->clone);
    memset(op, 0, sizeof(*op));
}
```

`tu_iommu_op_drop` 先逐项撤销 IOVA，再释放可能存在的克隆 IB 页，
最后清掉软件台账。倒序撤销覆盖普通 DMA 的一项映射，也覆盖
后期 IB 的多项映射；这里的 `dma_free_pages` 只释放台账自己持有的
克隆页，不接管调用者的普通 staging backing。若已发布翻译的
IOMMU 失效失败，`tu_iommu_unmap` 不返回，清台账和释放页都不会执行。

> **示意片段**：故障后何时可撤销 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
if ((after_reset && op->generation != current_generation) ||
    (!after_reset && op->generation == current_generation &&
    (completed >= op->seqno
#if TU_UNIT >= 29
     || (op->engine_seq && done[op->engine] >= op->engine_seq)
#endif
    ))) {
    mmio_acquire();
    tu_iommu_op_drop(op);
}
```

这段来自 `tu_ring_reap_iommu` 的退休条件，外层只遍历本卡
`active` 且已经发布 seqno 的台账项。正常模式用本代全局或引擎
完成水位；`after_reset` 只退休与读回的新代不同的旧记录。
acquire 连接设备状态观察和后续 CPU 使用，撤销函数再清 PTE
并等 `IOTINVAL.VMA` 与 `IOFENCE.C`，然后 IOVA 才能重用。

U04 已给出 `tu_iommu_unmap` 的完整正向代码：清叶项、完成
`IOTINVAL.VMA` 和 `IOFENCE.C`，最后清占用位与 `live`。
U05 的关键差别是调用它之前如何证明失败的设备已静止，
而不是重新定义 unmap。若已清叶项却同步失败，函数
fail-stop 并保留占用、句柄与 backing，不能沿普通返回路径
释放页；若 reset 失败，也不能借一次 FQ 记录提前回收。

这里 `IOFENCE.C` 的 `PR/PW` 均未设置，代码的 backing 回收判断
依赖当前 QEMU GPGPU 的同步 PCI DMA 调用与已观察的设备静止边界。
规范对物理互连上的已处理读写请求还有 `PR/PW` 和互连专用完成
要求，因此不能把这一固定仿真路径外推成通用硬件 DMA 排序证明。
故障用例同样只在 reset 确认或上述普通故障静止条件满足后退休
已发布的 KMD 映射，FQ 的单条记录本身不提供回收许可。

成功完成、故障和 reset 的清理路径并不等价。
成功 fence 可以说明特定 DMA 命令已经退役；FQ 记录
只说明某次访问被拒绝，设备还可能继续其他阶段或已有前缀写。
reset 若已读回新 generation 并确认设备静止，可作为失败后的
回收边界，但仍需 unmap 的 IOMMU 失效确认。
若 reset 失败，调用者必须保留 backing；若失效失败，
IOMMU 驱动直接 fail-stop。不能为了让 live 计数好看
而提前把物理页送回普通分配器。

## 故障队列

FQ 的生产者是 IOMMU，驱动是消费者；与 CQ 正好相反。
IOMMU 把记录写入内存后推进 `FQT`，驱动轮询 tail，
逐项解码 RID、访问类型、cause 与 IOVA，再推进 `FQH`。
一次记录能说明哪次翻译失败，却不是 ring 的完成 fence。
队列若溢出或写入失败，记录可能缺失，不能把“没有新 FQ”
当成设备安全地没有访问。

> **示意片段**：故障队列中的证据 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
    RV_IOMMU_FQ_ERROR)
    tu_iommu_failstop("fault queue overflow");
tail = mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQT);
mmio_acquire();
while (fq_head != tail) {
    const RvIommuFault *fault = &fq[fq_head];
    last_fault = (TuIommuFault){.rid = (fault->header >> 40) & 0xffffffU,
                                .access = (fault->header >> 34) & 0x3fU,
                                .cause = fault->header & 0xfffU,
                                .iova = fault->iova};
    fault_total++;
    fq_head = (fq_head + 1U) & (TU_FQ_ENTRIES - 1U);
}
mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_FQH, fq_head);
if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
    RV_IOMMU_FQ_ERROR)
    tu_iommu_failstop("fault queue overflow after drain");
return fault_total;
```

这段保留 `tu_iommu_faults` 的核心消费循环，完整函数还会
打印每条记录供串口日志定位。`mmio_acquire` 放在读 tail 后、
读第一个槽前，让 CPU 观察设备写完的记录；`FQH` 告诉设备槽可复用。
`fault_total` 是累计已消费记录数，`last_fault` 只保存
最后一条，故多条相邻故障不能只靠 last 统计总量。
函数在读队列前后都检查 FQ 错误位；溢出或队列内存故障
会触发 fail-stop，不能算作正常的页权限拒绝。

按标准 first-stage Sv39 的页故障 cause，设备读的
IOMMU page fault 是 13，设备写的是 15。
测试还应逐项核对记录 RID 与实际请求卡、IOVA 与
刚提交的地址，而不是只要求 `cause != 0`。
读写方向在 GPU 描述符中由 `DMA_FROM_VRAM` 区分，
对应的 cause 必须与命令方向匹配。若 cause 13/15
以外的目录或配置故障出现，应先查 DC/DDTP，而不是
把它误算为预期的权限拒绝。

QEMU walker 报 FQ 时还要把请求方向编码进 `TTYPE`，这与
`CAUSE` 是两个字段。当前 `tgpgpuos/hw/riscv/riscv-iommu.c`
先判断写专用权限 `IOMMU_WO`，再判断读专用权限 `IOMMU_RO`；
这样普通 H2D 读被拒时记录类型 2，D2H 写被拒时类型 3。
若把带读权限的请求误判为写，测试即使读到 cause 13 也会
因 access 字段错误而失败。

```c
if (iotlb->perm & IOMMU_WO) {
    ttype = RISCV_IOMMU_FQ_TTYPE_UADDR_WR;
} else if (iotlb->perm & IOMMU_RO) {
    ttype = RISCV_IOMMU_FQ_TTYPE_UADDR_RD;
}
```

这段只影响故障记录的类型选择，不改变已经建立的 DC、页表
或 DMA 的允许/拒绝决策。`raw_fault_len` 同时断言 TTYPE、cause、
RID 与 IOVA，故可抓到“拒绝方向正确、报告方向错误”的模型问题。
标准 qtest 的写故障断言覆盖 TTYPE 3，U05 的读负向输入
覆盖 TTYPE 2；仍须以各自实际运行日志确认是否通过。

固定测试要求 `fault.iova == iova`，这是对本仓库当前 QEMU
实现和这些固定输入的精确断言。标准允许某些 I/O bridge
在 fault 记录中把页内偏移报告为零，故不能把这一条测试
扩写成所有 RISC-V IOMMU 实现都必须回报逐字节精确地址。
RID 与 cause 的核对仍是定位请求来源和访问方向的核心，
在别的实现上应按其标准允许的 IOVA 报告粒度设计断言。

## 负向请求

正常 `tu_ring_submit` 会替合法 DMA 建立映射，
因此它无法直接制造“用未映射 IOVA”这个硬件负向输入。
U05 固定测试有意直接往本卡 VRAM ring 槽写描述符，
以原始 IOVA 触发设备真实 PCI DMA，再从 FQ 读故障。
这只是测试注入手段，不是推荐给常规调用者的另一个提交 API。
测试仍用 seqno、doorbell、reset 与 backing 清理规则保护自身。

```c
static u64 publish_raw(TuRing *ring, u64 iova, bool write, u32 bytes)
{
    volatile u32 *bar = (volatile u32 *)ring->card->bar[0].addr;
    GPGPUCommand command = {0};

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = iova;
    command.kernel_args = 0x2c000U;
    /* Fault fixtures use one denied 4-byte word for one attributable FQ
     * record; larger denied DMA can emit one FQ entry per word. */
    command.grid_dim[0] = bytes;
    command.flags = write ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0;
    command.seqno = ring->next_seq++;
    *((volatile GPGPUCommand *)(ring->card->bar[2].addr + ring->offset +
        (ring->tail & (ring->entries - 1U)) * GPGPU_CMD_SIZE)) = command;
    mmio_release();
    bar[GPGPU_REG_RING_TAIL / 4U] = ++ring->tail;
    bar[GPGPU_REG_RING_CTRL / 4U] = GPGPU_RING_ENABLE;
    mmio_mb();
    *(volatile u32 *)ring->card->bar[4].addr = 1U;
    return command.seqno;
}
```

这是真实 fixed test 的原始提交函数，传入的 `iova`
不经 `tu_iommu_map` 转写，因为调用者已经指定目标地址。
故障输入用 4 字节且对齐的一个数据字，固定 BAR2 偏移是 `0x2c000`。
较长的被拒绝 DMA 可能按多个访问字产生多条 FQ 记录，不能拿
“故障数恰好加一”去测试任意长度。函数先发布 VRAM 命令，
再更新 tail 和 doorbell；返回的 seqno 用于检查故障命令没有
产生成功完成水位。调用后仍需要 FQ 证据与 reset 静止确认。

```c
static int raw_fault_len(TuRing *ring, u64 iova, u32 bytes, bool write,
                         u64 fault_iova, u32 expected_rid, u32 prior_faults)
{
    TuIommuFault fault;
    u64 seqno = publish_raw(ring, iova, write, bytes);
    u64 completed;
    u32 observed;
    for (u32 spin = 0; spin < 1000000U; spin++) {
        if (tu_iommu_faults() > prior_faults)
            break;
    }
    fault = tu_iommu_last_fault();
    observed = tu_iommu_faults();
    completed = read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                       GPGPU_REG_COMPLETED_SEQ_HI);
    if (observed <= prior_faults || fault.rid != expected_rid ||
        fault.iova != fault_iova || fault.access != (write ? 3U : 2U) ||
        fault.cause != (write ? 15U : 13U) ||
        completed >= seqno) {
        tu_puts("TU S05 FAULT CHECK seq="); tu_print_hex(seqno);
        tu_puts(" completed="); tu_print_hex(completed);
        tu_puts(" count="); tu_print_dec(observed);
        tu_puts(" prior="); tu_print_dec(prior_faults);
        tu_puts(" rid="); tu_print_hex(fault.rid);
        tu_puts(" access="); tu_print_hex(fault.access);
        tu_puts(" cause="); tu_print_hex(fault.cause);
        tu_puts(" iova="); tu_print_hex(fault.iova);
        tu_puts(" expected="); tu_print_hex(fault_iova);
        tu_puts("\n");
        return -1;
    }
    /* Worker quiet + reset acknowledgment before reusing any mapping. */
    if (tu_ring_init(ring, ring->card, ring->offset, ring->entries)) {
        tu_puts("TU S05 RESET CHECK FAIL\n");
        return -1;
    }
    observed = tu_iommu_faults();
    if (observed != prior_faults + 1U) {
        tu_puts("TU S05 FQ COUNT CHECK after=");
        tu_print_dec(observed);
        tu_puts(" prior=");
        tu_print_dec(prior_faults);
        tu_puts("\n");
        return -1;
    }
    return 0;
}

static int raw_fault(TuRing *ring, u64 iova, bool write,
                     u32 expected_rid, u32 prior_faults)
{
    return raw_fault_len(ring, iova, 4U, write, iova,
                         expected_rid, prior_faults);
}
```

`raw_fault` 固定一个对齐的 4 字节请求，让每个拒绝用例只涉及
一个访问字。主体核对 FQ 增长、RID、访问类型、IOVA、读 13/
写 15，并排除失败命令进入成功完成水位；诊断行只在检查失败时输出。
`tu_ring_init` 内部恰好执行一次 reset 并检查 generation ACK，随后
重新写入 ring BASE/SIZE、控制位和 IRQ 使能，供下一次原始命令使用。
再检查 FQ 总数恰好增加一条，避免把多次故障误归到单次输入；
重新初始化失败时测试不得释放 backing 或复用映射。

## 固定测试输入

第一组把卡 0 的 backing 前 64 字节填 `0xa5`，
建立只读映射，再命令设备从本卡 VRAM 向该 IOVA 写 4 字节。
应得到 RID 8、原 IOVA、cause 15，且 CPU backing
的 64 个 canary 字节全部保持 `0xa5`。对齐的单字请求
使一个被拒绝访问对应一条可归因的 FQ 记录，canary
则检查固定目标没有遭到局部写坏。

> **示意片段**：七组直接可见的输入 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
for (u32 i = 0; i < 64U; i++)
    bytes[i] = 0xa5U;
faults = tu_iommu_faults();
if (tu_iommu_map(0, page.phys_addr, 64U, false,
                 &read_only, &iova))
    goto done;
if (raw_fault(&rings[0], iova, true,
              tu_devices[0].dev << 3, faults))
    goto done;
faults = tu_iommu_faults();
for (u32 i = 0; i < 64U; i++) {
    if (bytes[i] != 0xa5U)
        goto done;
}
```

测试使用真实 backing 和真实设备 DMA，而不是直接调用
一个软件权限判断函数。`device_writes=false` 只给叶项
R 权限，`write=true` 让原始描述符选择 D2H；
二者方向冲突才有预期 cause 15。
reset 在 `raw_fault` 内确认后，测试才继续检查 canary。
若仅保持 canary 而没有 RID/IOVA/cause，无法确定
请求是否真的到达了目标 IOMMU domain。

第二组验证普通无 PASID DMA 的 Sv39 叶 `U` 位：先让
同一只读映射成功读入 BAR2，形成已使用过的翻译，再用
固定测试专用 helper 清除叶项的 `U` 并完成 CQ 失效。
CPU 将 backing 首字节改为 `0x69` 后，原始读必须报 cause 13，
BAR2 仍留着旧值 `0xa5`。恢复 `U` 并重新失效后，
同一 IOVA 应读到新值，证明失败由权限改变而不是永久坏地址造成。

```c
if (tu_iommu_map(0, page.phys_addr, 64U, false,
                 &read_only, &iova) || raw_success(&rings[0], iova) ||
    ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0xa5U ||
    tu_iommu_test_set_user_permission(read_only, false))
    goto done;
faults = tu_iommu_faults();
bytes[0] = 0x69U;
if (raw_fault(&rings[0], iova, false,
              tu_devices[0].dev << 3, faults) ||
    ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0xa5U ||
    tu_iommu_test_set_user_permission(read_only, true) ||
    raw_success(&rings[0], iova) ||
    ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0x69U ||
    tu_iommu_unmap(read_only))
    goto done;
```

`raw_success` 等成功 fence 且要求 FQ 不增长，先证明热映射可读。
helper 只供固定测试改当前活跃叶项，并在两次权限切换后各做一次
`IOTINVAL.VMA` 和 `IOFENCE.C`；常规映射器不会给用户暴露改位接口。
拒绝时 BAR2 未被新数据覆盖，恢复后又能读到 `0x69`，
所以这组同时查 QEMU walker 对该 DMA 模式的 U 位判断和失效生效。

第三组对设备写方向重复 U 位往返。先给卡 0 映射可写页，
用原始 D2H 成功写一个字；清 `U` 后再次写必须报 cause 15，
CPU canary 保持 `0xa5`。恢复 `U` 后同一 IOVA 再次写成功，
证明只改用户权限就能在同一映射中阻断并恢复写访问。
这种测试限于当前 S-stage、`PDTV=0`、无 PASID 普通 DMA walker。

```c
if (tu_iommu_map(0, page.phys_addr, 4U, true,
                 &read_only, &iova) ||
    raw_write_success(&rings[0], iova) ||
    tu_iommu_test_set_user_permission(read_only, false))
    goto done;
bytes[0] = 0xa5U;
faults = tu_iommu_faults();
if (raw_fault(&rings[0], iova, true,
              tu_devices[0].dev << 3, faults) ||
    bytes[0] != 0xa5U ||
    tu_iommu_test_set_user_permission(read_only, true) ||
    raw_write_success(&rings[0], iova) ||
    bytes[0] != ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] ||
    tu_iommu_unmap(read_only))
    goto done;
```

这里的映射起初已有 `R/W/U/A/D`，因此第一笔写确认设备能到达
同一 backing。清 U 后保留其它权限和 PA 不变，拒绝原因才可归到
当前 walker 的用户权限检查；`raw_fault` 仍要求一条 FQ 和 reset ACK。
恢复 U 的成功写验证映射没有被测试暗中替换。

第四组先撤销热 IOVA，再尝试原始读旧地址。测试在解除映射前
已经用同一数值成功读过，故能够抓漏做翻译缓存失效的情况。
背后 CPU 字节保持 `0x69`，BAR2 也保持最后一次成功读到的 `0x69`；
旧地址被拒后没有新的 BAR2 写入，FQ 应报告 cause 13。

> **示意片段**：七组直接可见的输入 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
read_only = 0;
faults = tu_iommu_faults();
if (tu_iommu_live(0) ||
    raw_fault(&rings[0], iova, false,
              tu_devices[0].dev << 3, faults) ||
    ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0x69U)
    goto done;
```

`tu_iommu_live(0)` 在旧地址请求前必须为零，表示软件句柄已退休。
设备原始请求绕过正常 KMD 自动 map，才能真的访问过期 IOVA。
FQ 中的 RID、IOVA、读 cause 和恰好一条记录由 `raw_fault`
统一检查；BAR2 仍是上次成功的数据，补上了结果侧观察。

第五组在同一张卡内复用刚撤销的 IOVA，但把它改绑到
另一张 CPU 物理页。先向 BAR2 读新 backing 的 `0x5a`，
同时确认旧 backing 仍是 `0x69`；再把 BAR2 首字节改为
`0x3c`，将同一个 IOVA 以可写权限重新映到新 backing，
执行 D2H 后只允许新页变成 `0x3c`。这比旧 IOVA
单纯故障更进一步，检查缓存失效后地址再利用是否错写旧页。

```c
stale_iova = iova;
if (dma_alloc_pages(0, &other))
    goto done;
for (u32 i = 0; i < 64U; i++)
    ((u8 *)other.cpu_addr)[i] = 0x5aU;
/* Rebind the just-invalidated IOVA to a different CPU page on the same
 * card.  Both device directions must now touch only the new backing. */
if (tu_iommu_map(0, other.phys_addr, 64U, false,
                 &read_only, &iova) || iova != stale_iova ||
    read_only->physical == page.phys_addr ||
    raw_success(&rings[0], iova) ||
    ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0x5aU ||
    bytes[0] != 0x69U || tu_iommu_unmap(read_only))
    goto done;
```

第一段要求新映射的 IOVA 数值与刚失效的旧数值相同，
同时要求物理 backing 已改变。设备 H2D 的 BAR2 字节
必须来自新页，旧页的 canary 保持 `0x69`；两个条件
一起排除只检查 IOVA 数值却仍读旧 PA 的伪成功。
撤销本次只读租约后才进入可写重绑定。

```c
read_only = 0;
((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] = 0x3cU;
if (tu_iommu_map(0, other.phys_addr, 4U, true,
                 &read_only, &iova) || iova != stale_iova ||
    raw_write_success(&rings[0], iova) ||
    ((u8 *)other.cpu_addr)[0] != 0x3cU || bytes[0] != 0x69U ||
    tu_iommu_unmap(read_only))
    goto done;
read_only = 0;
tu_puts("TU S05 SAMEIOVA CHECK new-backing H2D D2H canary\n");
```

第二段仍要求同一个 IOVA，但改用设备可写叶项。
原始 D2H 写到新 backing，旧页首字节不得变化；
成功 marker 只在两方向数据断言和撤销完成后输出。
这个片段把新旧 backing 的数据断言、同一 IOVA 的复用和
撤销结果放在同一条成功路径上，不能只检查 marker 字样。

第六组只在六卡配置执行：卡 0 建立 IOVA，
卡 1 对同一数值、却尚未在自身 domain 映射的 IOVA
发起 read，必须报卡 1 RID 对应的 cause 13。
之后卡 1 把另一块 backing 映到这个相同数值，
两卡分别读回 `0x69` 与 `0x5a` 的不同字节模式。
这既检查“未授权别卡访问会故障”，又检查
“相同 IOVA 在不同根中可合法映到不同物理页”。

> **示意片段**：七组直接可见的输入 的阶段性片段；省略或改写了当前源码分支，以本节相邻正文说明为边界。

```c
if (tu_iommu_map(0, page.phys_addr, 64U, false,
                 &read_only, &iova))
    goto done;
if (raw_fault(&rings[1], iova, false,
              tu_devices[1].dev << 3, faults))
    goto done;
faults = tu_iommu_faults();
if (tu_iommu_map(1, other.phys_addr, 64U, false,
                 &peer, &peer_iova) || peer_iova != iova ||
    peer->physical == read_only->physical)
    goto done;
if (raw_success(&rings[0], iova) ||
    raw_success(&rings[1], peer_iova) ||
    ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0x69U ||
    ((volatile u8 *)tu_devices[1].bar[2].addr)[0x2c000U] != 0x5aU)
    goto done;
```

`peer_iova == iova` 是刻意要求相同 IOVA 数值，
不是证明两卡共享了页表。`peer->physical` 不同
且两卡 BAR2 字节不同，才能证明 RID 选择了独立根。
缺少卡 1 未映射时的 raw fault，测试只能说明两张表
有时能指向不同 backing，不能证明未授权请求被挡住。
卡 1 的预期 RID 由真实枚举设备号左移三位生成。

第七组输入 `PHYSTOP-32`、长度 64，试图越过
guest 物理内存上界。map 必须拒绝并保持卡 0 的
live 计数为零，不能留下半个有效 PTE 或一个
看似可用的句柄。测试在这之前已撤销两卡正常
映射，所以计数零是明确的错误回滚判据。
这一组主要查输入范围校验；内存分配或 CQ 故障
导致的中途回滚需要额外注入才能被直接覆盖。

```c
if (tu_iommu_map(0, PHYSTOP - 32U, 64U, false,
                 &read_only, &iova) == 0 ||
    tu_iommu_live(0))
    goto done;
tu_puts("TU S05 CHECK FQ permission stale domain rollback cards=");
tu_print_dec(tu_device_count);
tu_puts(" faults=");
tu_print_dec(tu_iommu_faults());
tu_puts("\n");
```

这段把越界拒绝与无泄漏计数绑定，不只打印“rollback”
字样就当作验证。成功 marker 还打印实际卡数和
累计 FQ 数，便于将串口日志与单卡、六卡运行对应。
但 marker 本身不能证明未注入的 CQ 失败、FQ 溢出
或大规模 IOVA 耗尽路径正确；这些需要独立的失败
注入与资源压力输入，不能由本段正向日志代替。

## 页粒度与部分写入

IOMMU 的 Sv39 叶 PTE 以 4 KiB 为单位，不能只授予一次 64 字节 DMA 所需的字节。映射器把起点向下取整到页边界，并覆盖请求末尾所在页；同页内请求范围之外的字节也受同一叶项权限控制。

起点页内偏移为 `0xff0` 时，16 字节仍在一页内，32 字节跨到第二页。普通 ring DMA 只接受单页内的请求，因此跨页输入会在提交前拒绝。若其它路径允许跨页且第二页无映射或权限不足，设备可能已写完第一页的前缀；FQ 记录失败地址与原因，并不保证整条命令没有副作用。

故障发生后，先确认 worker 已停止或 reset 已得到 ACK，再撤销 IOVA 映射、等待 IOMMU 失效完成，最后才能释放 backing。只看到 FQ 新记录或 ring HEAD 前进，都不能提前执行这一步。

### 故障记录不是静止证明

FQ 记录是地址翻译器对一次访问给出的诊断，
GPU ring fence 是设备对命令成功退休的水位，
reset generation 是设备进入新代的确认。三者
所回答的问题不同：FQ 可以在某个访问失败时
先于 worker 完全停止出现；成功 fence 不会为
失败的 seq 自动前进；reset 回读也不替代 IOMMU
缓存失效。安全释放需要按失败状态选择正确的
静止边界，再完成 unmap。

当前负向测试的 `raw_fault_len` 在核对 FQ 与没有成功 fence 后，
调用 `tu_ring_init`。它内部通过一次 reset ACK 确认旧 worker 静止，
再重配 ring 寄存器，让下一条原始命令能够提交。若先 unmap
再立即释放 backing，即使 FQ 已有 cause 15，也不能由这条
记录证明设备已经停止。因此测试还要检查重初始化结果与
停止后的 FQ 精确计数。

`tu_ring_init` 内部只执行一次 reset，generation ACK 在本 QEMU
设备中确认 worker 已停止，随后重新写 BASE/SIZE 和 IRQ 配置。
`tu_iommu_faults` 再确认故障记录恰好新增一条；若重初始化
或精确计数失败，调用者不能把本次负向输入当作已安全回收。

## 失败时保留资源

还有三类边界需要明确分开：分配器耗尽、CQ 无法确认
失效、FQ 自身溢出。它们不等同于一次正常的页权限
fault，也没有被上述 `stage05.c` 固定输入完全覆盖。
资源耗尽应让 map 返回错误且不发布句柄；若已有
半成品叶 PTE，必须按状态保持或回滚，不能马上复用
可能仍被设备缓存的 IOVA。CQ 超时或错误使同步结果
不可信；当前驱动在已发布状态下直接 fail-stop。

| 额外故障输入 | 期望状态 | 需要的证据 |
|---|---|---|
| 占满 128 个句柄槽 | 第 129 次 map 失败 | 旧 128 项不变，新输出不可用 |
| IOVA 连续段不足 | 目标 map 失败 | 旧映射仍可读，新 PA 不可达 |
| L0 分配中途失败 | 不发布新句柄 | live/位图/PTE 状态一致 |
| CQ 命令错误或超时 | fail-stop，不返回调用者 | IOVA 与 backing 不复用 |
| FQ overflow 或 memory fault | fail-stop，记录可能缺失 | FQCSR 错误状态可见 |
| GPU reset 失败 | 禁止释放 backing | generation 未被误当成功确认 |

这里列的是故障注入设计及预期，不是已完成的运行结果。
一页一页耗尽完整 1 GiB IOVA 成本很高，先用
句柄上限和临界连续段做受控压力测试更容易定位。
L0 分配失败与 CQ 错误需要可重复的注入点，
否则偶发超时日志不能说明清理行为。FQ overflow
可能导致记录缺失，当前驱动在 FQCSR 报错时
fail-stop；不能把 `fault_total` 增长不足当成
“设备未尝试访问”。

```c
__attribute__((noreturn)) void tu_iommu_failstop(const char *reason)
{
    __asm__ volatile("csrci sstatus, 2" ::: "memory");
    tu_puts("TU IOMMU FAILSTOP ");
    tu_puts(reason);
    tu_puts("\n");
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}
```

这是当前 reference 驱动的终止入口，先关闭本 hart
的 S 态中断，再输出原因并停在不返回的等待循环。
它用于无法确认目录或翻译失效、以及 FQ 记录可靠性
丧失的情况，避免错误返回后走到普通 backing 释放。
这是本实验环境的保守失败策略，不能视为通用系统
复位协议；恢复运行需要由外部重启机器。

标准的 IOFENCE.C 确保 CQ 中它之前的命令完成，
但无条件的 `IOFENCE.C` 本身不是万能的设备静止证据。
规范区分已经被 IOMMU 处理的读写与尚未到达 IOMMU
的在途请求；回收 backing 要结合设备 completion 或
reset 静止边界。并且跨页 DMA 如果前一页可写、
后一页故障，前缀字节可能已经写入，FQ 不能保证
整个命令在物理内存上“零副作用”。

### CQ 失败时的严格停止

本项目生产路径的 `rscvos/os/drivers/iommu/riscv_iommu.c` 与 U05 reference 的
`examples/tutorial/reference/kernel/iommu.c`
各有编译守卫的失效失败探针；正常构建的 mode 为 0，
不会提交探针命令。mode 1 在 map 写好叶项和占用位后、
发布失效前注入；mode 2 在 unmap 清叶项后、撤销失效前注入。
探针向真正的 IOMMU CQ 放入保留 opcode `0xff`，期望设备置
`CQCSR.CMD_ILL`，随后让原本的 `invalidate` 失败并走
`quarantined` 加不返回的 fail-stop；这不是模拟函数返回 `-1`。

```c
if (iommu_queue(0xffU, 0) == 0)
    iommu_failstop("strict illegal command returned success");
printk("IOMMU STRICT INJECT mode=%d cqcsr=%x cmd_ill=%d\n",
       RVOS_IOMMU_STRICT_MODE,
       mmio_read32(iommu_regs_base + RV_IOMMU_REG_CQCSR),
       !!(mmio_read32(iommu_regs_base + RV_IOMMU_REG_CQCSR) & (1U << 10)));
```

这段来自生产 `strict_inject` 的实际 CQ 故障触发点，
U05 reference 版本也提交同一非法命令。mode 1 停止时叶 PTE 已写且
occupied 保留，但公开 map 句柄尚未发布；mode 2 叶项已清，
旧句柄和 occupied 仍保留，防止调用者释放 backing 或重用 IOVA。
两个状态都应记录 `PRE/INJECT/RETAIN`，再出现准确的 map 或
unmap fail-stop 原因，且不能回到普通运行路径。

服务器专用 `scripts/run-iommu-strict-fixtures.py` 分别构建
生产与 U05 reference 的 map/unmap 四个隔离 guest，检查
真正的 `CMD_ILL`、隔离状态前后计数、PTE 与 backing，
以及 fail-stop 后 QEMU 进程仍存活。脚本随后主动终止该
隔离 QEMU；这属于预期的停止证明，不是普通
`RVOSGPGPU_RUN_PASS` 或 `TU RUN PASS`。各 case 只有
出现 `IOMMU STRICT EXPECTED_FAILSTOP_PASS` 才算验证完成。

```sh
python3 scripts/run-iommu-strict-fixtures.py
```

这条命令只能在指定服务器工作区执行，会构建四个固件并
产生独立串口日志与源码、固件、QEMU 指纹。脚本检查日志
没有 `UNEXPECTED_RETURN` 或普通 PASS，并要求 `PRE`、
`INJECT`、`RETAIN` 和正确 fail-stop 原因各出现一次。
mode 1 还要求停止前后 PTE 仍有效；mode 2 要求 PTE
保持零、旧 active 句柄未丢。四个隔离输入只有出现 `IOMMU STRICT EXPECTED_FAILSTOP_PASS` 才算通过；这只验证指定 CQ 失败点，不推广到其它故障类别。

## 编译与测试

完成 `development/kernel/iommu.c` 和 `kernel/ring.c` 中的映射持有与回收后，用固定 `tests/kernel/stage05.c` 检查单卡和六卡。构建与运行入口如下：

```sh
python3 examples/tutorial/build.py --unit 05 --profile development
python3 examples/tutorial/run.py --unit 05 --profile development --devices 1
python3 examples/tutorial/run.py --unit 05 --profile development --devices 6
```
正常结果应包含累计 U03/U04 marker、`TU S05 CHECK ... cards=N`、`TU STAGE PASS stage=05`，以及与每组负向输入对应的 `TU IOMMU FAULT rid=... iova=... cause=...`。单卡和六卡的 FQ 记录数分别为四条和五条；缺少预期故障记录不能仅凭最终 marker 判定负向请求通过。

## 参考资料

RISC-V IOMMU 的 DC、first-stage 页表、IOATC、CQ 与 FQ
分别承担不同职责，不能让 GPU 命令 ring 的 fence
替代 IOMMU 栅栏，也不能让 FQ 替代 GPU 静止确认。
QEMU 系统设备负责把 PCI requester 纳入标准地址空间；
RVOS 驱动只实现固定 BDF、单层 DDT、每卡一个 PSCID
和 S-stage Sv39 的当前子集。Linux DMA API 文档提供
“DMA 完成再撤销映射”的通用生命周期对照，
这里的代码仍是 RVOS 原生 KMD，不具备 Linux DMA API 兼容接口。

- [RISC-V IOMMU 队列与 IOFENCE 语义](https://docs.riscv.org/reference/iommu/v20260222/iommu_in_memory_queues.html)
- [RISC-V IOMMU 设备上下文与缓存标识](https://docs.riscv.org/reference/iommu/v20260222/iommu_data_structures.html)
- [RISC-V IOMMU 1.0 正式规范](https://docs.riscv.org/reference/iommu/v20240911/_attachments/riscv-iommu.pdf)
- [QEMU RISC-V IOMMU 系统设备](https://www.qemu.org/docs/master/specs/riscv-iommu.html)
- [Linux 动态 DMA 映射说明](https://docs.kernel.org/core-api/dma-api-howto.html)

上面的官方材料支撑具体队列顺序、缓存标签和映射
回收原则；项目断言仍须由本仓库测试与服务器运行
记录证明。本文所述普通 DMA 的 U 位检查限于
S-stage、`PDTV=0`、无 process ID 的路径，
不扩张为其它 PASID 或 G-stage 场景的通用规则。
完成这些故障和回收边界后，下一章才把上传到 BAR2
的 RV32 程序交给软件 SIMT 执行。

## 可重放的完整源码增量

- {download}`kernel/iommu.c <../../examples/tutorial/chapter_sources/u05/kernel/iommu.c>`（替换）。
<!-- tu-source-file unit=05 path=kernel/iommu.c source=examples/tutorial/chapter_sources/u05/kernel/iommu.c mode=replace -->

- {download}`kernel/iommu.h <../../examples/tutorial/chapter_sources/u05/kernel/iommu.h>`（替换）。
<!-- tu-source-file unit=05 path=kernel/iommu.h source=examples/tutorial/chapter_sources/u05/kernel/iommu.h mode=replace -->

# 第13章　两级 GPU 页表与 TLB

GPU 程序访问 `0x01020034` 时，设备先确定是哪一个 Context，再查出对应的显存页，最后加上页内偏移。下面以 Context 1 为例，把建表、查表和修改权限串起来。

## 1. 建表时 CPU 分别向哪里写

### 1.1 通过 BAR2 写入显存里的页表

- **位置**　`tgpu_program` 按 Context 编号计算根表在显存里的位置。编号 1 从 `0x200000` 开始，编号 2 从 `0x310000` 开始，每个 Context 间隔 `0x110000`。
- **作用**　根表指出下一张表的位置，叶表记录 64 KiB 显存页及其权限。
- **尺寸**　每张表有 256 项，每项 8 字节，合计 2 KiB。驱动为每张表安排一个 4 KiB 的槽，所以清零长度和相邻表的间隔不同。

[`tgpu_gpuvm.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) · 第 29–47 行

```c
void tgpu_program(struct tgpu_ctx *c)
{
    struct tgpu_card *d = c->card;
    unsigned int i;

    c->root = SZ_2M + (c->id - 1) * 0x110000;
    memset_io(d->vram + c->root, 0, 256 * 8);
    for (i = 0; i < GPU_KERNEL_COUNT; i++) {
        u32 addr = CODE_VA + i * PAGE64;

        tgpu_pte(c, addr, addr | GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF |
                 GPGPU_VM_PTE_READ | GPGPU_VM_PTE_EXEC);
    }
    wr(d, REG(VM_CONTEXT_SELECT), c->id);
    wr_pair(d, REG(VM_ROOT_LO), c->root);
    wr(d, REG(VM_GENERATION), c->generation);
    wr(d, REG(VM_CONTROL), GPGPU_VM_CONTROL_ENABLE);
    tgpu_flush(c);
}
```

建立时先清根表，再为每个 RV32 程序建立允许读取和执行的映射。程序已经由设备初始化代码写入显存，创建 Context 只需让这张新页表能找到它。

### 1.2 通过 BAR0 告诉设备根表在哪

`VM_CONTEXT_SELECT` 选择接下来配置哪一个 Context。驱动依次写根地址、代次和使能位。QEMU 的控制寄存器写回调根据选择值更新对应的状态。

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 1306–1323 行

```c
case GPGPU_REG_VM_CONTEXT_SELECT:
    if (val < GPGPU_VM_MAX_CONTEXTS) {
        s->vm_context_select = val;
    } else {
        gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI);
    }
    break;
case GPGPU_REG_VM_ROOT_LO:
    gpgpu_fast_mapping_invalidate_context(
        s, s->vm_context_select);
    gpgpu_reg64_write_lo(&s->vm_contexts[s->vm_context_select].root,
                          val);
    break;
case GPGPU_REG_VM_ROOT_HI:
    gpgpu_fast_mapping_invalidate_context(
        s, s->vm_context_select);
    gpgpu_reg64_write_hi(&s->vm_contexts[s->vm_context_select].root,
                          val);
```

只有一组配置寄存器也可以管理多个 Context。先选择 1 写完，再选择 2，设备会保留第 1 份配置。实际执行时，设备按命令里的 Context 编号访问 `vm_contexts` 中的对应项。

## 2. 用 0x01020034 查一次表

### 2.1 驱动把映射写到哪个位置

32 位地址分成三段。最高 8 位 `0x01` 选根表第 1 项，中间 8 位 `0x02` 选叶表第 2 项，低 16 位 `0x0034` 表示距页首 52 字节。编号都从 0 开始。

[`tgpu_gpuvm.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) · 第 6–17 行

```c
void tgpu_pte(struct tgpu_ctx *c, u32 va, u64 entry)
{
    void __iomem *mem = c->card->vram;
    u32 slot = va >> 24;
    u32 table = c->root + (slot + 1) * SZ_4K;

    if (!test_and_set_bit(slot, c->tables)) {
        memset_io(mem + table, 0, 256 * 8);
        writeq(table | GPGPU_VM_PTE_VALID, mem + c->root + slot * 8);
    }
    writeq(entry, mem + table + ((va >> 16) & 255) * 8);
}
```

1. 根表起点为 `0x00200000`，第 1 项在 `0x00200008`。
2. 叶表按根项编号预留位置。第 1 项对应的叶表从 `0x00202000` 开始。第一次使用时清零这张表，再把它的位置和有效位写回根项。
3. 第 2 个叶项写到 `0x00202010`。假设它指向显存页 `0x01200000` 并且允许读，最终数据就在 `0x01200034`。

### 2.2 设备每次都读两张表吗

设备先检查 Context 和地址，尝试使用 TLB 中缓存的翻译。只有当前 Context、代次、虚拟页和访问要求都满足时，才能使用缓存结果。未命中才从显存读页表。

[`gpgpu_vm.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_vm.c) · 第 231–254 行

```c
context = &s->vm_contexts[context_id];
if (!(context->control & GPGPU_VM_CONTROL_ENABLE) ||
    !context->generation || (context->root & (GPGPU_VM_TABLE_ALIGN - 1))) {
    vm_fault(s, context_id, address, access);
    return false;
}
for (unsigned i = 0; i < GPGPU_TLB_ENTRIES; i++) {
    GPGPUTLBEntry *entry = &tlb[i];

    if (entry->valid && entry->context_id == context_id &&
        entry->generation == context->generation && entry->vpn == vpn) {
        if ((entry->permissions & access) != access) {
            vm_fault(s, context_id, address, access);
            return false;
        }
        entry->age = ++*tlb_clock;
        if (worker) {
            worker->vm.tlb_hits++;
        } else {
            s->perf.tlb_hits++;
        }
        *physical_page = entry->physical_page;
        return true;
    }
```

把访问起点改为 `0x0102fffc`，读一个 32 位整数仍在原页内。再向后移动 4 字节就进入下一页，必须按下一页的权限判断。

## 3. 修改 PTE 后如何让设备使用新权限

假设刚才那页原来可写，现在要改为只读。驱动改了显存中的叶项，设备仍可能缓存旧的可写翻译。因此写完页表后还要执行 `tgpu_flush`。

[`tgpu_gpuvm.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) · 第 19–27 行

```c
void tgpu_flush(struct tgpu_ctx *c)
{
    struct tgpu_card *d = c->card;

    wmb();
    wr(d, REG(VM_CONTEXT_SELECT), c->id);
    wr(d, REG(VM_INVALIDATE), GPGPU_VM_INVALIDATE_CONTEXT);
    rd(d, REG(VM_CONTROL)); /* drain PCI writes before reusing VRAM */
}
```

先用写屏障约束顺序，再向 BAR0 的 `0x700` 写 Context 编号，向 `0x714` 写 Context 失效命令，最后读回 `VM_CONTROL`。当前 Linux 路径一次失效整个 Context。

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 1334–1351 行

```c
case GPGPU_REG_VM_INVALIDATE:
    if (val & GPGPU_VM_INVALIDATE_CONTEXT) {
        gpgpu_vm_invalidate(s, s->vm_context_select);
    } else if (val & GPGPU_VM_INVALIDATE_RANGE) {
        uint64_t end = (uint64_t)s->vm_invalidate_start +
            (uint64_t)s->vm_invalidate_pages * GPGPU_VM_PAGE_SIZE;

        if (!s->vm_invalidate_pages ||
            (s->vm_invalidate_start & GPGPU_VM_PAGE_MASK) ||
            end > (1ULL << 32)) {
            gpgpu_raise_error(s, GPGPU_ERR_BAD_ABI);
        } else {
            gpgpu_vm_invalidate_range(s, s->vm_context_select,
                                      s->vm_invalidate_start,
                                      s->vm_invalidate_pages);
        }
    }
    break;
```

QEMU 在处理这次 MMIO 写时直接调用失效函数。它清掉相应的翻译缓存，保留显存数据和新 PTE。设备下一次访问时重新取翻译，才能发现这页已经只读。

[`gpgpu_vm.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_vm.c) · 第 165–180 行

```c
void gpgpu_vm_invalidate(GPGPUState *s, uint32_t context_id)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    gpgpu_vm_access_lock_all(s);
    vm_tlb_invalidate(s->tlb, context_id, 0, 0);
    if (scheduler->initialized) {
        for (unsigned worker = 0; worker < GPGPU_WARP_POOL_SIZE; worker++) {
            vm_tlb_invalidate(scheduler->workers[worker].vm.tlb,
                              context_id, 0, 0);
        }
    }
    gpgpu_vm_access_unlock_all(s);
    gpgpu_fast_mapping_invalidate_context(s, context_id);
    s->perf.tlb_context_invalidates++;
}
```

排查权限修改不生效时，先看 BAR2 中叶项是否改对，再看 BAR0 选的是哪个 Context。CPU 的页表和 DMA 使用的 IOMMU 映射各有自己的更新方法，都不能代替这次通知。

### 3.1 两个 Context 都访问同一个 GPUVA 时，为什么不会串页

以[第 12 章](12-context.md)的两份分配为例，假设两个 Context 的编号依次为 1 和 2。两个程序都读 `0x01000034`，页内偏移同为 `0x34`。跟着 [`tgpu_program` 和 `tgpu_pte`](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) 计算。

1. **先找根表。** Context 1 的根在显存偏移 `0x200000`，Context 2 在 `0x310000`。两者间距 `0x110000`。驱动依次写 `VM_CONTEXT_SELECT` 和根表地址，设备按当时选中的编号保存配置。
2. **再找叶表。** 两次访问都取根表第 1 项和叶表第 0 项。叶表相对各自的根偏移 `0x2000`，所以 PTE 分别放在 `0x202000` 和 `0x312000`。
3. **读出不同数据。** 按上一章给出的显存分配，第一份映射读 `0x01000034`，第二份读 `0x01030034`。即使第一份翻译已进入 TLB，第二个 Context 仍需要匹配自己的标签。

如果只想修改 Context 2 的权限，驱动先写第二张叶表，再选中 2 发出失效请求。`VM_CONTEXT_SELECT` 的值决定这一组控制寄存器当前操作谁。后续计算命令通过自己的 Context 字段选择地址空间。

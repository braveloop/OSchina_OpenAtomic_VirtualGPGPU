# 第15章　Managed 缺页、迁移与重试

Managed 对象在主存和显存都有预留空间。每一页当前应该读哪一份数据，由驱动的驻留位和 GPU 页表共同决定。下面跟踪同一页的两次搬运。GPU 第一次访问时把它搬进显存，应用回读结果时再把它搬回主存。

![Managed 对象在 RAM 与 VRAM 之间迁移和恢复访存的顺序](../assets/linux-managed.svg)

## 1. 申请时已经有页表项吗

`tgpuManagedAlloc` 成功后，驱动已经为对象保留显存，分配了主存副本 `backing` 和驻留位图 `resident`。初始数据在主存。在允许访问的前提下，页表项里写入目标显存偏移和 MANAGED 标记，暂时不置 VALID。

[`tgpu_gpuvm.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) · 第 84–92 行

```c
u64 pte = bo->phys + (u64)i * PAGE64;

if (!bo->permissions)
    pte = 0;
else if (bo->backing && !test_bit(i, bo->resident))
    pte |= GPGPU_VM_PTE_MANAGED;
else
    pte |= bo->permissions | GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF;
tgpu_pte(c, bo->va + i * PAGE64, pte);
```

MANAGED 告诉设备这页可以请求迁入。权限为零时直接写零，避免用户通过缺页处理重新获得已撤销的权限。

| 稳定状态，假定权限非零 | GPU 页表项 | GPU 访问与应用回读 |
| --- | --- | --- |
| `resident[i]=0` | 含 MANAGED，没有 VALID | GPU 首次访问触发迁入。回读可从 backing 复制 |
| `resident[i]=1` | 有效叶项，含授予的权限 | GPU 直接使用显存。回读前先迁回 RAM |

## 2. GPU 第一次访问第二页

### 2.1 先确定要搬哪一页

假设对象长 128 KiB，起始 GPU 地址为 `0x02000000`，预留显存从 `0x01800000` 开始，主存 DMA 地址为 `0x100000000`。GPU 读 `0x02010034`，减去起点得到 `0x10034`。因此要搬的是编号 1 的页，原指令访问页内偏移 52。

```text
GPU 第二页起点        bo->va      + 0x10000 = 0x02010000
RAM 的 DMA 地址       bo->dma     + 0x10000 = 0x100010000
目标显存偏移          bo->phys    + 0x10000 = 0x01810000
内核访问主存的指针    bo->backing + 0x10000
```

### 2.2 缺页通知如何对应到本次访问

设备记录缺页地址、Context、复位代次、访问类型和本次请求的 token，暂停相关访问并通知驱动。中断函数唤醒等待线程。`tgpu_issue` 发现缺页状态后调用 `tgpu_fault`，真正的搬运在这条等待路径上进行。

[`tgpu_fault.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) · 第 103–126 行

```c
int tgpu_fault(struct tgpu_ctx *c, u64 seq)
{
    struct tgpu_card *d = c->card;
    u64 token = rd_pair(d, REG(MANAGED_FAULT_TOKEN_LO));
    u32 va = rd(d, REG(MANAGED_FAULT_VA));
    u32 access = rd(d, REG(MANAGED_FAULT_ACCESS));
    struct tgpu_bo *bo;
    unsigned long idx;
    int ret = -EFAULT;

    if (!token || rd(d, REG(MANAGED_FAULT_CONTEXT)) != c->id ||
        rd(d, REG(MANAGED_FAULT_RESET_GENERATION)) != c->generation)
        return -ESTALE;
    xa_for_each(&c->objects, idx, bo) {
        u32 i;

        if (!bo->backing || va < bo->va || (u64)va - bo->va >= bo->size ||
            !access || (access & ~bo->permissions))
            continue;
        i = (va - bo->va) / PAGE64;
        if (!test_bit(i, bo->resident))
            ret = migrate(c, bo, i, false);
        break;
    }
```

token 是设备给这一次缺页分配的标识。同一个 GPU 地址下一次再缺页，也需要按新请求应答。token 无效、Context 或代次不符时直接返回 `-ESTALE`。身份吻合后，驱动再找包含该地址的 Managed 对象，检查权限和驻留位。

### 2.3 通过 BAR0 搬运 64 KiB

计算命令正在等这页数据。驱动直接写 DMA 寄存器，由 QEMU 在控制寄存器的写回调里完成搬运。这样缺页处理不必等当前请求退出，也不需要在普通环里再提交一条 `GPGPUCommand`。

[`tgpu_fault.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) · 第 62–88 行

```c
static int migrate(struct tgpu_ctx *c, struct tgpu_bo *bo, u32 i, bool to_cpu)
{
    struct tgpu_card *d = c->card;
    u64 io = bo->dma + (u64)i * PAGE64;
    u64 phys = bo->phys + (u64)i * PAGE64;

    if (to_cpu) {
        tgpu_pte(c, bo->va + i * PAGE64, 0);
        tgpu_flush(c);
    }
    wr_pair(d, REG(DMA_SRC_LO), to_cpu ? phys : io);
    wr_pair(d, REG(DMA_DST_LO), to_cpu ? io : phys);
    wr(d, REG(DMA_SIZE), PAGE64);
    dma_wmb();
    wr(d, REG(DMA_CTRL), GPGPU_DMA_START |
       (to_cpu ? GPGPU_DMA_DIR_FROM_VRAM : GPGPU_DMA_DIR_TO_VRAM));
    if (rd(d, REG(DMA_STATUS)) != GPGPU_DMA_COMPLETE)
        return -EIO;
    dma_rmb();
    if (to_cpu)
        clear_bit(i, bo->resident);
    else
        set_bit(i, bo->resident);
    tgpu_map_page(c, bo, i);
    tgpu_flush(c);
    return 0;
}
```

把第二页的数值填进去，寄存器访问顺序如下。偏移从 BAR0 起算。

```text
0x400    DMA_SRC_LO     0x00010000
0x404    DMA_SRC_HI     0x00000001
0x408    DMA_DST_LO     0x01810000
0x40c    DMA_DST_HI     0x00000000
0x410    DMA_SIZE       0x00010000
         dma_wmb()
0x414    DMA_CTRL       START | DIR_TO_VRAM
0x418    DMA_STATUS     读回并要求 DMA_COMPLETE
```

前五次写只配置两个地址和长度。写 START 才触发传输。直接 DMA 和普通 Copy 最终都通过 PCI DMA 接口访问主存。它们提交方式不同，这里没有额外定义通道优先级。

### 2.4 哪一步才能重试原指令

读到 `DMA_COMPLETE` 后，驱动设置驻留位，写有效叶项，清掉旧翻译。再把原 token 的低、高 32 位写到 `0x92c`、`0x930`，向 `0x934` 发送 RESUME。已经通过身份检查但无法完成迁入时发送 ABORT。

[`tgpu_fault.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) · 第 127–133 行

```c
    trace_tgpu_job("page_fault", pci_dev_id(d->pci), c->generation, c->id,
                   0, 0, GPGPU_ENGINE_COMPUTE, seq, ret);
    wr_pair(d, REG(MANAGED_ACTION_TOKEN_LO), token);
    wr(d, REG(MANAGED_FAULT_ACTION), ret ? GPGPU_MANAGED_ACTION_ABORT :
                                           GPGPU_MANAGED_ACTION_RESUME);
    return ret;
}
```

RESUME 只允许继续执行。后面还可能访问第三页、第四页。只有整条命令执行成功，设备才发布完成序号。

## 3. 应用只读 128 字节，为什么也会搬回一整页

Linux 版本的应用通过显式拷贝接口访问 Managed 对象。进入 `tgpu_copy` 后，驱动先调用 `tgpu_restore`，再在用户缓冲区和主存副本之间复制所需字节。

[`tgpu_mem.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) · 第 116–125 行

```c
if (bo->backing) {
    ret = tgpu_restore(c, bo, offset, r->size);
    if (ret)
        return ret;
    if (from)
        return copy_to_user(u64_to_user_ptr(r->ptr), bo->backing + offset,
                             r->size) ? -EFAULT : 0;
    return copy_from_user(bo->backing + offset, u64_to_user_ptr(r->ptr),
                          r->size) ? -EFAULT : 0;
}
```

`tgpu_restore` 遍历本次范围覆盖的页，只处理仍驻留显存的部分。迁回时先撤 GPU 映射并失效 TLB，再做 D2H。成功后清驻留位，恢复 MANAGED 项。失败则复位该卡并返回错误。

[`tgpu_fault.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) · 第 90–101 行

```c
int tgpu_restore(struct tgpu_ctx *c, struct tgpu_bo *bo, u64 offset, u64 size)
{
    u32 i;

    for (i = offset / PAGE64; i <= (offset + size - 1) / PAGE64; i++) {
        if (test_bit(i, bo->resident) && migrate(c, bo, i, true)) {
            tgpu_init_hw(c->card);
            return -EIO;
        }
    }
    return 0;
}
```

页是迁移的最小单位。即使应用只修改 4 字节，也要先取回 GPU 改过的那一整页，才能保留其他字节。这里的回迁由拷贝请求触发，应用没有直接解引用 GPU 地址来引发 Linux CPU 缺页。

## 4. 跟一次 Managed 向量加，三个数组各搬了几次

在开发镜像的客体串口运行 `tgpu-vec-add 0 managed`。程序分配四个对象，前三个是 A、B、C，最后一个是参数表。每个数组只用 128 字节，仍各占一个 64 KiB 页。

1. **CPU 准备输入。** [`tgpu_copy`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) 发现 A、B 有主存副本。新对象的页尚未驻留显存，`tgpu_restore` 无需搬回，驱动直接把用户数据复制到各自的主存副本。参数表是普通对象，12 字节地址信息另走 Copy 环。
2. **GPU 读 A 和 B。** 对每个数组，第一次访问遇到带 `MANAGED` 标志且无效的 PTE。等待线程核对缺页身份、地址与权限，搬入整页、建立有效映射，再用本次 token 恢复访存。同页其他元素可以使用刚建好的映射。
3. **GPU 写 C。** 当前 [`tgpu_fault`](../../linux-6.18/drivers/gpu/tgpu/tgpu_fault.c) 对缺页写也调用 `migrate(..., false)`。写入只覆盖前 128 字节，保留整页原有内容可以避免破坏其余字节。因而 C 也会产生一次 H2D。
4. **应用取结果。** 本次只读 C。驱动撤销这页的 GPU 访问，搬回 64 KiB，最后从主存副本复制 128 字节到 `sum`。这次读取不会顺带迁回 A 和 B。

仅统计上述页迁移，三次 H2D 加一次 D2H，共 `4 × 65536 = 262144` 字节。参数表上传和 CPU 复制另计。若再读一次 C 且 GPU 没有重新碰过它，`resident` 位已清零，第二次就可以直接从主存副本取数据。用[第 25 章](../part-07-trace/25-perfetto.md)的日志核对时，三次 GPU 缺页与一次主动回读要分开计数。

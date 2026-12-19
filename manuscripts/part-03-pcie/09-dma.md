# 第09章　PCIe DMA 与 IOMMU

一笔普通 H2D 拷贝涉及两端。主存一端由应用传入指针，显存一端由应用指定对象和偏移。Linux 先把这两端换成设备能用的地址，再把它们放进 Copy 命令。下面按上传数组 A 的顺序看一遍。

```text
1. 应用提交 H2D，传用户指针、目标句柄、偏移和长度。
2. 内核检查对象范围，固定覆盖这段数组的用户页。
3. 内核用页数组建立 SG 表，再为当前 pci_dev 建立 DMA 映射。
4. 每个映射后的段生成一条 GPGPU_CMD_DMA，填 IOVA、显存偏移和段长。
5. QEMU 从 Copy 环取命令，用 pci_dma_read 读取这一段。
6. 读取成功才把暂存区内容写入 VRAM。内核等到结果后释放 DMA 映射和用户页。
```

## 1. 主存地址怎样交给设备

### 1.1 先确定谁要写主存

`tgpu_copy` 先看方向。H2D 时 GPU 从主存读，D2H 时 GPU 向主存写，所以只有后者要用 `FOLL_WRITE` 固定具有写权限的用户页。

| 方向 | Linux 映射方向 | 设备动作 |
| --- | --- | --- |
| H2D | `DMA_TO_DEVICE` | `pci_dma_read` 读客体 RAM，成功后写 VRAM |
| D2H | `DMA_FROM_DEVICE` | 从 VRAM 取数据，`pci_dma_write` 写客体 RAM |

### 1.2 固定用户页，建立 DMA 映射

假设用户数组只有 128 字节，起点却在一个 4 KiB 页的最后 64 字节。缓冲区实际占两页。代码计算页数时把页内偏移也加进长度，然后用 `pin_user_pages_fast` 固定这两页，避免传输期间被回收。

[`tgpu_mem.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) · 第 126–141 行

```c
n = DIV_ROUND_UP(offset_in_page(r->ptr) + r->size, PAGE_SIZE);
pages = kvmalloc_array(n, sizeof(*pages), GFP_KERNEL);
if (!pages)
    return -ENOMEM;
pinned = pin_user_pages_fast(r->ptr, n, from ? FOLL_WRITE : 0, pages);
if (pinned != n) {
    ret = pinned < 0 ? pinned : -EFAULT;
    goto unpin;
}
ret = sg_alloc_table_from_pages(&sgt, pages, n, offset_in_page(r->ptr),
                                r->size, GFP_KERNEL);
if (ret)
    goto unpin;
ret = dma_map_sgtable(dev, &sgt, dir, 0);
if (ret)
    goto free_sgt;
```

`sg_alloc_table_from_pages` 把页、起点和有效长度整理成分散聚集表。`dma_map_sgtable` 再为当前卡建立 DMA 映射。设备用的 IOVA 取自映射结果。同一组用户页换到另一张卡上，需要按那张卡的 DMA 域重新处理。

### 1.3 每个 DMA 段发一条命令

映射后的段数可能小于页数。驱动遍历 DMA 段，把 `sg_dma_address` 写入 `kernel_addr`，显存偏移写入 `kernel_args`，段长写入 `grid_dim[0]`。每段成功后才移动显存端的起点。

[`tgpu_mem.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) · 第 142–154 行

```c
for_each_sgtable_dma_sg(&sgt, sg, i) {
    GPGPUCommand cmd = {
        .opcode = GPGPU_CMD_DMA, .kernel_addr = sg_dma_address(sg),
        .kernel_args = bo->phys + offset,
        .grid_dim = { sg_dma_len(sg) },
        .flags = from ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0,
    };

    ret = tgpu_issue(c, r, &cmd, GPGPU_ENGINE_COPY);
    if (ret)
        break;
    offset += sg_dma_len(sg);
}
```

退出循环后，先解除 DMA 映射，再释放 SG 表，最后解锁实际固定的页。设备写过主存时还要处理脏页标记。若只成功固定了部分页，也要释放已经取得的部分。

[`tgpu_mem.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) · 第 155–163 行

```c
    dma_unmap_sgtable(dev, &sgt, dir, 0);
free_sgt:
    sg_free_table(&sgt);
unpin:
    if (pinned > 0)
        unpin_user_pages_dirty_lock(pages, pinned, from);
    kvfree(pages);
    return ret;
}
```

这里讲普通显存对象。带主存副本的 Managed 对象先恢复相应的数据范围，再由内核和用户空间复制，详见[第 15 章](../part-04-gpuvm/15-managed.md)。

## 2. IOMMU 在哪一步检查访问

QEMU 的 Copy 回调先核对复位代次、大小和显存范围。`pci_dma_read` 或 `pci_dma_write` 通过当前 PCI 设备的 DMA 地址空间访问客体 RAM。此时 IOMMU 根据请求者身份选择映射，核对地址和方向。

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 138–163 行

```c
if (copy->reset_generation != s->reset_generation || !bytes ||
    copy->row >= height || guest + bytes < guest ||
    vram > s->vram_size || bytes > s->vram_size - vram) {
    return -1;
}
if (gpgpu_fast_copy_conflict(s, vram, bytes)) {
    return 2;
}
if (from_vram) {
    gpgpu_vm_access_lock_all(s);
    memcpy(s->copy_buffer, s->vram_ptr + vram, bytes);
    gpgpu_vm_access_unlock_all(s);
    tx_result = pci_dma_write(PCI_DEVICE(s), guest,
                              s->copy_buffer, bytes);
} else {
    tx_result = pci_dma_read(PCI_DEVICE(s), guest,
                             s->copy_buffer, bytes);
    if (tx_result == MEMTX_OK) {
        gpgpu_vm_access_lock_all(s);
        memcpy(s->vram_ptr + vram, s->copy_buffer, bytes);
        gpgpu_vm_access_unlock_all(s);
    }
}
if (tx_result != MEMTX_OK) {
    return -1;
}
```

H2D 先读入设备暂存区，当前块读成功才复制进显存。D2H 直接向客体内存写，一旦中途出错，前面写成功的字节可能仍然保留。因此应用收到失败后，应放弃这次输出。

### 2.1 实例　一次 128 字节的 API 调用会生成几条 Copy

假设客体页大小为 4 KiB，数组从某页的 `0xfc0` 开始，占 128 字节。这个例子用普通显存对象，写入位置为对象开头之后的 `0x200`。先把主存用户地址与显存偏移分开记。

1. [`tgpu_copy`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) 计算出第一页只剩 64 字节，后 64 字节落在第二页。`pin_user_pages_fast` 需要取得两页。H2D 只读这两页，D2H 会改写用户内存，因此需要 `FOLL_WRITE`。
2. `sg_alloc_table_from_pages` 保留起始偏移和总长度。`dma_map_sgtable` 针对当前卡生成设备可用的段。若设备看到的是一个连续的 128 字节段，驱动只发一条命令。
3. 假设 DMA API 给出两个各 64 字节的段，起点分别记为 IOVA₀ 和 IOVA₁。第一条命令从 IOVA₀ 读 64 字节，写到 `bo->phys + 0x200`。等它成功，显存目标才前移 64 字节。第二条从 IOVA₁ 读剩下的部分，写到 `bo->phys + 0x240`。
4. 若第二段失败，整次请求向调用者报错。第一段写到显存的内容仍可能保留。重试或消费结果之前，先检查整笔请求的返回值。

**两条容易走错的路径。** 这里的分段发生在驱动提交之前。下节则让设备在一条传输内部遇到未映射页。对于 Managed 对象，`bo->backing` 分支会先恢复相应主存页，再在用户缓冲与 RAM 副本之间复制，详见[第 15 章](../part-04-gpuvm/15-managed.md)。

## 3. 用跨页的 8 字节验证上面的区别

在宿主仓库根目录先执行 `make qemu`，再运行下面的独立设备测试。

```bash
cd build/linux-stack/qemu
ninja tests/qtest/iommu-riscv-test
QTEST_QEMU_BINARY="$PWD/qemu-system-riscv64" ./tests/qtest/iommu-riscv-test
```

这个[测试](../../qemu-10.2.50/tests/qtest/iommu-riscv-test.c) 只挂 IOMMU 和一张位于 `00:02.0` 的卡，RID 为 16。正常六卡环境把这个位置留给 NVMe。测试通过 BAR0 的直接 DMA 寄存器发起访问，从 `0x100000ffc` 开始传 8 字节，只映射前 4 字节所在的页。

[`iommu-riscv-test.c`](../../qemu-10.2.50/tests/qtest/iommu-riscv-test.c) · 第 411–428 行

```c
qtest_memset(qts, bar2 + 0x2000, 0x69, sizeof(bytes));
qtest_writel(qts, bar0 + GPGPU_REG_DMA_SRC_LO, 0x2000);
qtest_writel(qts, bar0 + GPGPU_REG_DMA_DST_LO, (uint32_t)iova);
qtest_writel(qts, bar0 + GPGPU_REG_DMA_DST_HI, iova >> 32);
qtest_writel(qts, bar0 + GPGPU_REG_DMA_SIZE, sizeof(bytes));
qtest_writel(qts, bar0 + GPGPU_REG_DMA_CTRL,
             GPGPU_DMA_START | GPGPU_DMA_DIR_FROM_VRAM);
g_assert_cmphex(qtest_readl(qts, bar0 + GPGPU_REG_DMA_STATUS), ==,
                GPGPU_DMA_ERROR);
g_assert_cmphex(qtest_readl(qts, bar0 + GPGPU_REG_IRQ_STATUS) &
                GPGPU_IRQ_DMA_DONE, ==, 0);
qtest_memread(qts, backing + 0xffc, bytes, sizeof(bytes));
for (size_t i = 0; i < 4; i++) {
    g_assert_cmphex(bytes[i], ==, 0x69);
}
for (size_t i = 4; i < sizeof(bytes); i++) {
    g_assert_cmphex(bytes[i], ==, 0xa5);
}
```

检查时看三处。显存初值为 `0x69`，主存初值为 `0xa5`。D2H 前四字节应改变，后四字节保留原值。反向做 H2D 时目标应保持原值。最后还要核对 DMA 错误状态和 IOMMU 故障队列中的 RID、地址、方向与原因，才能确认请求确实到达了缺少映射的那一页。

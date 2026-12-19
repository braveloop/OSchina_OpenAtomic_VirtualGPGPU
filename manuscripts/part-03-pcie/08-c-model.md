# 第08章　GPGPU C-model 与三个 BAR

应用调用 `tgpuLaunchKernel` 后，Linux 通过 PCIe 告诉虚拟卡执行哪条命令。QEMU 用 C 代码模拟设备取命令、读写显存和上报完成的过程，这部分代码称为 C-model。图里只画了一张卡。沿蓝线看命令，沿数据线看数组，字母 M 标出可能需要等缺页恢复的位置。

![Linux 驱动经 BAR 提交，QEMU 设备执行 Copy 或 Compute，并经 MSI-X 通知等待者](../assets/linux-c-model.svg)

## 1. 一张卡为什么需要三个 BAR

### 1.1 QEMU 创建设备窗口

- **位置**　`gpgpu_realize` 注册窗口，[共享头文件](../../userspace/include/abi/gpgpu_abi.h) 规定驱动和设备共同使用的偏移。
- **作用**　BAR0 管控制和状态，BAR2 提供显存访问，BAR4 通知设备取新命令。
- **关键点**　BAR0 和 BAR2 的基址是 64 位，各占两个配置槽，所以第二个窗口编号是 2，第三个是 4。BAR4 本身用 32 位基址。

| 窗口 | 每卡大小 | 用途 |
| --- | --- | --- |
| BAR0 | 1 MiB | 设备寄存器，0xfe000 和 0xff000 分别为 MSI-X Table 与 PBA |
| BAR2 | 4 GiB | 独立 VRAM。起始偏移 0 与 4096 分别放 Compute 和 Copy 环，每环 64 槽 |
| BAR4 | 64 KiB | 两条环的门铃，偏移 0 和 4 |

`memory_region_init_io` 把一组访问回调和当前卡的 `s` 关联起来。`pci_register_bar` 再把这个区域登记到 PCI 配置空间。Linux 完成 BAR 分配并打开内存解码后，QEMU 就能把落在该范围内的访问送给对应回调。

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 1785–1815 行

```c
/* BAR 0: control registers */
memory_region_init_io(&s->ctrl_mmio, OBJECT(s), &gpgpu_ctrl_ops, s,
                      "gpgpu-ctrl", GPGPU_CTRL_BAR_SIZE);
pci_register_bar(pdev, 0,
                 PCI_BASE_ADDRESS_SPACE_MEMORY |
                 PCI_BASE_ADDRESS_MEM_TYPE_64,
                 &s->ctrl_mmio);

/* BAR 2: VRAM */
memory_region_init_io(&s->vram, OBJECT(s), &gpgpu_vram_ops, s,
                      "gpgpu-vram", s->vram_size);
pci_register_bar(pdev, 2,
                 PCI_BASE_ADDRESS_SPACE_MEMORY |
                 PCI_BASE_ADDRESS_MEM_TYPE_64 |
                 PCI_BASE_ADDRESS_MEM_PREFETCH,
                 &s->vram);

/* BAR 4: doorbell registers */
memory_region_init_io(&s->doorbell_mmio, OBJECT(s), &gpgpu_doorbell_ops, s,
                      "gpgpu-doorbell", GPGPU_DOORBELL_BAR_SIZE);
pci_register_bar(pdev, 4,
                 PCI_BASE_ADDRESS_SPACE_MEMORY,
                 &s->doorbell_mmio);

if (msix_init(pdev, GPGPU_MSIX_VECTORS,
              &s->ctrl_mmio, 0, 0xFE000,
              &s->ctrl_mmio, 0, 0xFF000,
              0, errp)) {
    gpgpu_vram_free(s);
    return;
}
```

### 1.2 六张卡共用回调，写入时怎样区分

以一次启动中 `01:00.0` 的地址为例。QEMU 先找覆盖这个地址的区域，减去基址得到偏移，再把创建区域时保存的卡对象作为 `opaque` 交给回调。

| Linux 访问的客体物理地址 | 所在窗口与偏移 | 设备侧动作 |
| --- | --- | --- |
| `0x40000204` | BAR0 加 `0x204` | 读 `IRQ_STATUS`，取得待处理位 |
| `0x800001000` | BAR2 加 `0x1000` | 访问 Copy 环的第 0 个槽 |
| `0x40100004` | BAR4 加 `4` | 进入 Copy 门铃分支 |

看 BAR2 的写操作。`addr` 已经是卡内偏移。即使卡 0 和卡 5 同时写偏移 `0x1000`，拿到的 `s` 也不同，数据会落到各自的显存里。

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 1533–1545 行

```c
static void gpgpu_vram_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    GPGPUState *s = opaque;
    if (addr > s->vram_size || size > s->vram_size - addr) {
        gpgpu_raise_error(s, GPGPU_ERR_VRAM_FAULT);
        return;
    }
    gpgpu_vm_access_lock_all(s);
    memcpy(s->vram_ptr + addr, &val, size);
    gpgpu_vm_access_unlock_all(s);

}
```

## 2. 从一条向量加看到三个窗口如何配合

1. **准备程序**　初始化时，`tgpu_init_hw` 已把验证过的程序包通过 BAR2 写进显存。这次应用传入 `GPU_KERNEL_VEC_ADD`，驱动据此选择入口。
2. **上传数据**　上传流依次准备 A、B 和参数表。Copy 命令给出主存的 DMA 地址和显存偏移，设备按方向搬运。
3. **提交计算**　等上传依赖满足，`tgpu_dispatch` 填写入口和参数表地址。驱动把描述符写到 BAR2，更新 BAR0 里的队尾，再写 BAR4。`gpgpu_doorbell_write` 据偏移安排后续回调。
4. **执行计算**　这条命令选择 [RV32 解释器](../part-06-simt/20-warp.md)。第 31 个线程从 `a0` 所指的参数表取三个基址，各加 124 字节，读到 31 和 63，最后将 94 写入 C。若访问 Managed 页时暂停，转到[缺页恢复过程](../part-04-gpuvm/15-managed.md)。
5. **取回结果**　Compute 完成后，下载流才可以提交 D2H。等 Copy 也完成，应用才能从普通主存数组读出 `C[31]`。换用 [Host Fast](../part-08-inference/28-host-fast.md) 时，变化的是计算命令的执行方法。

## 3. 驱动能写显存，为什么 GPU 取指还要查表

驱动用 CPU 的映射经 BAR2 写程序。程序运行时，设备用当前 Context 的 GPU 虚拟地址取指，由 GPUVM 检查执行权限。两次访问可以落在同一段显存，地址的解释方法不同。

| 要访问的对象 | 谁给出地址 | 谁解释它 |
| --- | --- | --- |
| 控制、显存或门铃窗口 | Linux 通过 PCI 资源取得 BAR | 客体 CPU 页表和 QEMU 地址空间 |
| 应用数组所在的 RAM | Linux DMA API 为当前设备返回 DMA 地址 | PCI DMA 地址空间和 IOMMU |
| 当前 Context 的程序、参数或数据 | KMD 在 GPU 页表建立 GPUVA | GPUVM 检查 Context 和 R/W/X |

在宿主用下面的命令查看这次启动实际分配的窗口。客体中对应的文件是 `/sys/bus/pci/devices/0000:01:00.0/resource`。每行结束地址减去起点再加一，就是窗口长度。

```bash
grep 'pci 0000:01:00.0: BAR .*assigned' build/linux-stack/test-logs/linux.log
```

### 3.1 实例　驱动写了三次，QEMU 分别进入哪段代码

按这次启动的 BAR 分配结果，跟踪 Copy 环的第 66 条命令。以下是客体物理地址的换算，实际内核通过 `pcim_iomap_region` 返回的映射访问。设备回调只收到窗口内的偏移、访问宽度和数据。

| 访问目的 | 本轮窗口起点 | 窗口内偏移 | 对应的客体物理地址 |
| --- | --- | --- | --- |
| 写 Copy 槽 1 的首字节 | BAR2 `0x800000000` | `0x1040` | `0x800001040` |
| 发布 Copy 队尾 | BAR0 `0x40000000` | `0x0550` | `0x40000550` |
| 通知 Copy 引擎 | BAR4 `0x40100000` | `0x0004` | `0x40100004` |

1. [`tgpu_issue`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) 用 `memcpy_toio` 写入 64 字节。这次拷贝会拆成多次窗口访问。[`gpgpu_vram_write`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) 把字节写到这张卡的显存，设备随后可以从这个槽取回命令。
2. `wmb()` 之后写队尾 66。`gpgpu_ctrl_write` 根据 `COPY_RING_TAIL` 更新这条环的生产进度。这里的 66 代表队尾位置，既不包含主存地址，也不包含要搬运的数据。
3. 最后向门铃写 66。`gpgpu_doorbell_write` 从偏移 4 识别 Copy，引擎回调读取刚才的槽。真正访问主存用的是槽里的 DMA 地址，详见[第 09 章](09-dma.md)。

因此，若在回调里只看见 `addr=4`，先看命中的是哪个 `MemoryRegion`。同一张卡的三个窗口都可以有偏移 4，它们各自对应的动作完全不同。

# 第12章　Context、BO 与显存分配

同一个程序把 `accel0` 打开两次，第一次和第二次都可能拿到句柄 1、GPU 地址 `0x01000000`。两份数据如何分开？要从每次打开设备时新建的 Context 看起。

## 1. 打开设备时，驱动给谁分配了什么

### 1.1 三个对象各管哪一部分

- **卡对象 tgpu_card**　对应一个 PCI 功能。它记录整张卡还剩哪些显存页、哪些 Context 编号可用。
- **上下文 tgpu_ctx**　对应一次独立打开的 DRM 文件。它有自己的 GPU 页表、虚拟地址使用记录和对象表。
- **缓冲对象 tgpu_bo**　对应一次成功的显存申请。驱动通过它找到这段数据的长度、地址、访问权限和驻留情况。

[`tgpu.h`](../../linux-6.18/drivers/gpu/tgpu/tgpu.h) · 第 43–56 行

```c
struct tgpu_bo {
    u32 va, phys, pages, permissions;
    u64 size;
    void *backing;
    dma_addr_t dma;
    unsigned long *resident;
};
struct tgpu_ctx {
    struct tgpu_card *card;
    struct xarray objects;
    u32 id, root, generation, model_va;
    DECLARE_BITMAP(tables, 256);
    DECLARE_BITMAP(used, SZ_4G / PAGE64);
};
```

| 字段 | 去哪里查 | 用途 |
| --- | --- | --- |
| `objects` | 当前 Context 的 XArray | 按句柄找到 BO，即分配的一段内存对象 |
| `va` | 当前 Context 的虚拟地址位图 | 放入算子参数表，供设备取数 |
| `phys` | 整张卡的显存分配位图 | 给页表和拷贝命令提供本卡显存偏移 |
| `size / pages` | BO 本身 | 分别记录请求字节数和实际占用页数 |

### 1.2 tgpu_open 怎样建立 Context

驱动从 `drm_device` 找到卡对象，拿到这张卡的锁后，从编号 1 开始找空位。当前 `GPGPU_VM_MAX_CONTEXTS` 为 9，编号 0 保留，每卡可使用 1～8。编号用完返回 `-EBUSY`，卡离线则返回 `-ENODEV`。

[`tgpu_ctx.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_ctx.c) · 第 5–35 行

```c
int tgpu_open(struct drm_device *drm, struct drm_file *file)
{
    struct tgpu_card *d = container_of(drm, struct tgpu_card, drm);
    struct tgpu_ctx *c;
    int idx, ret = 0;

    c = kzalloc(sizeof(*c), GFP_KERNEL);
    if (!c)
        return -ENOMEM;
    if (!drm_dev_enter(drm, &idx)) {
        kfree(c);
        return -ENODEV;
    }
    mutex_lock(&d->lock);
    c->id = find_next_zero_bit(&d->contexts, GPGPU_VM_MAX_CONTEXTS, 1);
    if (d->offline || c->id >= GPGPU_VM_MAX_CONTEXTS) {
        ret = d->offline ? -ENODEV : -EBUSY;
        kfree(c);
    } else {
        set_bit(c->id, &d->contexts);
        c->card = d;
        c->generation = d->generation;
        xa_init_flags(&c->objects, XA_FLAGS_ALLOC1);
        bitmap_set(c->used, 0, USER_VA / PAGE64);
        tgpu_program(c);
        file->driver_priv = c;
    }
    mutex_unlock(&d->lock);
    drm_dev_exit(idx);
    return ret;
}
```

拿到编号后，驱动保存当前复位代次，初始化从 1 开始分配句柄的 XArray，预留低 16 MiB 的 GPU 虚拟地址，调用 `tgpu_program` 配置页表。最后把 Context 放进 `file->driver_priv`。以后每次 ioctl 都先从这个文件找 Context，再到它自己的对象表里查句柄。

## 2. 申请 131080 字节显存

### 2.1 为什么要找两次空闲区间

一页 65536 字节，两页还差 8 字节，所以要预留三页。`tgpu_alloc` 在卡的位图里找连续三个显存页，又在当前 Context 的位图里找连续三个虚拟页。两次查找有一次找不到，都会返回 `-ENOSPC`。

[`tgpu_mem.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) · 第 18–31 行

```c
static int tgpu_alloc(struct tgpu_ctx *c, struct tgpu_request *r)
{
    struct tgpu_card *d = c->card;
    struct tgpu_bo *bo;
    u32 pages, phys, va;
    int ret;

    if (!r->size || r->size > (u64)d->npages * PAGE64 - VRAM_RESERVED)
        return -EINVAL;
    pages = DIV_ROUND_UP_ULL(r->size, PAGE64);
    phys = bitmap_find_next_zero_area(d->used, d->npages, 0, pages, 0);
    va = bitmap_find_next_zero_area(c->used, SZ_4G / PAGE64, 0, pages, 0);
    if (phys >= d->npages || va >= SZ_4G / PAGE64)
        return -ENOSPC;
```

两个 Context 可以各自从第一个空闲虚拟页起分配。显存位图由整张卡共用，第二次分配会跳过第一份数据实际占用的页。驱动把两端位置记为 `bo->va` 和 `bo->phys`。拷贝接口仍按请求的 131080 字节检查范围，不能把第三页剩余空间当作额外容量。

### 2.2 普通对象和 Managed 对象何时分开

[`tgpu_mem.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) · 第 32–62 行

```c
    bo = kzalloc(sizeof(*bo), GFP_KERNEL);
    if (!bo)
        return -ENOMEM;
    bo->pages = pages;
    bo->size = r->size;
    bo->phys = phys * PAGE64;
    bo->va = va * PAGE64;
    bitmap_set(d->used, phys, pages);
    bitmap_set(c->used, va, pages);
    if (r->op == TGPU_OP_MANAGED) {
        bo->resident = bitmap_zalloc(pages, GFP_KERNEL);
        bo->backing = dma_alloc_coherent(&d->pci->dev, (size_t)pages * PAGE64,
                                         &bo->dma, GFP_KERNEL);
        if (!bo->resident || !bo->backing) {
            ret = -ENOMEM;
            goto fail;
        }
    } else {
        memset_io(d->vram + bo->phys, 0, (size_t)pages * PAGE64);
    }
    ret = xa_alloc(&c->objects, &r->handle, bo, xa_limit_32b, GFP_KERNEL);
    if (ret)
        goto fail;
    tgpu_rebind(c, bo, TGPU_READ | TGPU_WRITE);
    tgpu_flush(c);
    r->gpu_va = bo->va;
    return 0;
fail:
    tgpu_release_bo(c, bo);
    return ret;
}
```

普通对象通过 BAR2 清零分配到的显存。Managed 对象也预留显存，同时申请一块可供设备 DMA 的主存和逐页驻留位图。随后分配句柄，设置读写权限并更新页表，最后把 GPU 地址返回应用。中途失败走下面的释放函数。

[`tgpu_mem.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) · 第 7–16 行

```c
void tgpu_release_bo(struct tgpu_ctx *c, struct tgpu_bo *bo)
{
    bitmap_clear(c->used, bo->va / PAGE64, bo->pages);
    bitmap_clear(c->card->used, bo->phys / PAGE64, bo->pages);
    if (bo->backing)
        dma_free_coherent(&c->card->pci->dev, (size_t)bo->pages * PAGE64,
                          bo->backing, bo->dma);
    bitmap_free(bo->resident);
    kfree(bo);
}
```

## 3. 怎么验证地址相同但数据独立

[内存测试](../../tests/linux/memory.c) 打开两个 Context，用相同的长度申请各自第一个对象。

[`memory.c`](../../tests/linux/memory.c) · 第 18–29 行

```c
static unsigned char data[131081], result[sizeof(data)];
size_t count = sizeof(data) - 1;
int failed = 1;

CHECK(tgpuContextCreate(&a));
CHECK(tgpuContextCreate(&b));
CHECK(tgpuMalloc(a, &src, &va, count));
CHECK(tgpuMalloc(b, &other, &vb, count));
CHECK(va != vb);
CHECK(tgpuMalloc(a, &dst, &unused, count));
for (size_t i = 1; i <= count; i++)
    data[i] = (i * 17) ^ (i >> 8);
```

这里的 `CHECK` 在表达式非零时报告失败。所以 `CHECK(va != vb)` 要求两者地址相等。接下来只给 A 上传带规律的数据，从 B 下载应仍为全零。只对比地址还不能证明隔离，必须再比较内容。

### 3.1 用两个 Context 把虚拟地址和显存位置对上

在一张刚启动、没有其他应用分配数据区的卡上，按 [memory.c](../../tests/linux/memory.c) 的顺序申请三次。以下按最低空闲位置分配，地址从每块缓冲区的首字节算起。

| 顺序 | 所属对象 | 虚拟地址 | 本卡显存偏移 | 为什么从这里开始 |
| --- | --- | --- | --- | --- |
| 1 | A 的 src | `0x01000000` | `0x01000000` | 两个位图的前 16 MiB 都已预留 |
| 2 | B 的 other | `0x01000000` | `0x01030000` | B 的虚拟区刚开始使用，卡上前三个数据页已分给 A |
| 3 | A 的 dst | `0x01030000` | `0x01060000` | A 已使用三个虚拟页，卡上已经使用六个数据页 |

**为什么每次移动 `0x30000`？** 131080 字节刚好超过 128 KiB 八个字节。最后八字节也需要第三个 64 KiB 页。`bo->pages` 为 3，而 `bo->size` 保留 131080。假设从对象的 `0x20000` 处发起普通拷贝，长度为 8 能通过范围检查，长度为 9 就会被拒绝。GPU PTE 只能给整页设置权限，字节范围还要由提交入口检查。

现在只释放 A 的 src。A 的虚拟地址和整张卡上的前三个数据页都可以重新分配。B 持有的同名虚拟地址仍然查 B 的页表，它的 `other` 继续指向 `0x01030000`。排查数据覆盖时，至少要把卡号、Context、虚拟地址和最后查出的显存位置放在一起。

## 4. 关闭文件时如何回收

最后一个文件引用释放时进入 `tgpu_close`。若卡在线且仍属原代，先关闭该 Context 的设备映射，清掉缓存的翻译。再逐一释放 BO，销毁对象表，归还编号。这样下一次打开设备复用这个编号时，会建立自己的地址空间。

[`tgpu_ctx.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_ctx.c) · 第 37–56 行

```c
void tgpu_close(struct drm_device *drm, struct drm_file *file)
{
    struct tgpu_ctx *c = file->driver_priv;
    struct tgpu_card *d = c->card;
    struct tgpu_bo *bo;
    unsigned long index;

    mutex_lock(&d->lock);
    if (!d->offline && c->generation == d->generation) {
        wr(d, REG(VM_CONTEXT_SELECT), c->id);
        wr(d, REG(VM_CONTROL), 0);
        tgpu_flush(c);
    }
    xa_for_each(&c->objects, index, bo)
        tgpu_release_bo(c, bo);
    xa_destroy(&c->objects);
    clear_bit(c->id, &d->contexts);
    mutex_unlock(&d->lock);
    kfree(c);
}
```

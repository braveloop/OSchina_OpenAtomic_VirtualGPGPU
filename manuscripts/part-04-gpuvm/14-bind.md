# 第14章　VM_BIND 与访问权限

应用已经把数据上传到显存，现在想让 GPU 只能读这份输入。可以保留原来的地址和内容，调用 `tgpuVmBind` 修改访问权限。这个接口支持一次修改多个缓冲对象。要保证第二项参数写错时，第一项仍保持原来的权限。

## 1. 修改前，谁保证旧任务已经用完这段地址

### 1.1 Runtime 等待已经提交的工作

- **入口**　`tgpuVmBind` 和 `tgpuFree` 都调用 `barrier`。
- **顺序**　取得 Context 的锁，进入 `draining` 状态，记录各流的提交位置，等待这批工作完成，再发起内核请求。
- **原因**　有些任务已经被应用提交，仍在 Stream 的软件队列里。只看设备是否空闲，可能漏掉这些还没写入命令环的任务。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 413–429 行

```c
static int barrier(TgpuContext c, struct tgpu_request r)
{
    if (!c)
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    c->draining++;
    int ret = snapshot(c);
    if (!ret)
        ret = submit(c, &r);
    c->draining--;
    pthread_mutex_unlock(&c->lock);
    return ret;
}
int tgpuFree(TgpuContext c, TgpuMemory h)
{ return barrier(c, (struct tgpu_request){ .op = TGPU_OP_FREE, .handle = h }); }
int tgpuVmBind(TgpuContext c, const struct tgpu_binding *ops, size_t n)
{ return barrier(c, (struct tgpu_request){ .op = TGPU_OP_BIND, .ptr = (uintptr_t)ops, .size = n }); }
```

### 1.2 内核在同一张卡上串行处理请求

[内核入口](../../linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) 持卡锁调用内存管理函数。处理绑定期间，同卡的另一条 ioctl 无法插进来提交一条看到半套权限的命令。这个实现会让同卡其他 Context 等待，锁的范围需要计入并发分析。

## 2. 批量修改怎样保证第二项出错时第一项不动

`tgpu_bind` 分两轮处理。第一轮只查对象和权限。数量必须是 1 到 64，句柄必须在当前 Context 里存在，允许的权限位只有 READ 和 WRITE。用户不能通过这个接口把数据页改成可执行页。

[`tgpu_gpuvm.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) · 第 106–122 行

```c
int tgpu_bind(struct tgpu_ctx *c, struct tgpu_binding *ops, u32 count)
{
    struct tgpu_bo *objects[TGPU_BIND_MAX];
    u32 i;

    if (!count || count > ARRAY_SIZE(objects))
        return -EINVAL;
    for (i = 0; i < count; i++) {
        objects[i] = xa_load(&c->objects, ops[i].handle);
        if (!objects[i] || (ops[i].permissions & ~(TGPU_READ | TGPU_WRITE)))
            return -EINVAL;
    }
    for (i = 0; i < count; i++)
        tgpu_rebind(c, objects[i], ops[i].permissions);
    tgpu_flush(c);
    return 0;
}
```

全部通过才进入第二轮。`tgpu_rebind` 更新每个对象的权限，逐页改写 PTE，整批结束统一清一次该 Context 的 TLB。

[`tgpu_gpuvm.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) · 第 95–102 行

```c
void tgpu_rebind(struct tgpu_ctx *c, struct tgpu_bo *bo, u32 perms)
{
    u32 i;

    bo->permissions = perms;
    for (i = 0; i < bo->pages; i++)
        tgpu_map_page(c, bo, i);
}
```

把权限清零会撤掉访问权。句柄、虚拟地址和显存仍然保留，以后还可以重新授权。真正归还这段空间要调用 `tgpuFree`。这里的整批保证覆盖参数检查失败，设备在写表中途意外复位时没有硬件事务回滚。

## 3. 权限在哪一步生效

H2D 要写目标，D2H 要读源。D2D 同时要检查两个对象，源可读、目的可写，两端的偏移和长度都要合法。驱动在提交前就能拒绝不合规的拷贝。程序执行时的访存还要经过 GPU 页表检查。

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 269–285 行

```c
    }
    if (!r->size || !(bo->permissions & (r->op == TGPU_OP_D2H ? TGPU_READ : TGPU_WRITE)))
        return -EACCES;
    if (r->op != TGPU_OP_D2D)
        return tgpu_copy(c, r, bo);

    src = xa_load(&c->objects, r->other);
    if (!src || src == bo || src->backing || bo->backing ||
        !(src->permissions & TGPU_READ) || r->ptr >= src->size ||
        r->size > src->size - r->ptr || r->size > GPGPU_DMA_MAX_BYTES)
        return -EINVAL;
    cmd.opcode = GPGPU_CMD_D2D;
    cmd.kernel_addr = src->va + r->ptr;
    cmd.kernel_args = bo->va + r->offset;
    cmd.grid_dim[0] = r->size;
    return tgpu_issue(c, r, &cmd, GPGPU_ENGINE_COPY);
}
```

## 4. 用一份输入连续验证三种权限

先在 A 中创建源对象和目标对象，在 B 中创建对照对象。测试故意把第二项句柄写成 `0xffffffff`，第一项要求把源改成只读。

[`memory.c`](../../tests/linux/memory.c) · 第 30–34 行

```c
struct tgpu_binding ops[] = {{src, TGPU_READ}, {0xffffffffU, 0}};
CHECK(tgpuVmBind(a, ops, 2) != -EINVAL);
/* A failed second entry must not have made src read-only. */
CHECK(tgpuMemcpy(a, src, 0, data + 1, count, TGPU_MEMCPY_HOST_TO_DEVICE));
CHECK(tgpuMemcpy(b, other, 0, result, count, TGPU_MEMCPY_DEVICE_TO_HOST));
```

关键是紧接着向源对象写数据。只有这次上传还能成功，才证明失败的那批操作没有提前修改第一项。接下来只提交正确的第一项，再把源的权限清零。

| 操作 | 应观察到的结果 | 能排除的问题 |
| --- | --- | --- |
| 第二项传无效句柄，随后上传到源 BO | 整批返回 `-EINVAL`，上传成功 | 第一项提前改成只读 |
| 只提交第一项，用源 BO 做 D2D 读取 | 目标对象下载后与源数据一致 | 读权限被错误撤销 |
| 将权限清零，再下载 4 字节 | 返回 `-EACCES`，另一 Context 的下载仍成功 | 仅修改标志却仍允许访问，或误伤其他对象 |

[`memory.c`](../../tests/linux/memory.c) · 第 37–51 行

```c
CHECK(tgpuVmBind(a, ops, 1));
CHECK(tgpuStreamCreate(a, &copy));
CHECK(tgpuEventCreate(a, &ready));
CHECK(tgpuCopyDeviceAsync(a, dst, 0, src, 0, count, copy));
CHECK(tgpuEventRecord(a, ready, copy));
CHECK(tgpuStreamWaitEvent(a, NULL, ready, 0));
CHECK(tgpuEventDestroy(a, ready));
CHECK(tgpuStreamDestroy(a, copy));
CHECK(tgpuMemcpy(a, dst, 0, result + 1, count, TGPU_MEMCPY_DEVICE_TO_HOST));
CHECK(memcmp(data + 1, result + 1, count));
ops[0].permissions = 0;
CHECK(tgpuVmBind(a, ops, 1));
CHECK(tgpuMemcpy(a, src, 0, result, 4, TGPU_MEMCPY_DEVICE_TO_HOST) != -EACCES);
CHECK(tgpuMemcpy(b, other, 0, result, 4, TGPU_MEMCPY_DEVICE_TO_HOST));
puts("TGPU memory PASS");
```

在客体运行 `tgpu-memory-test` 时，最终应看到 `TGPU memory PASS`。若报错，按测试返回的行号区分批量检查、设备内拷贝和撤权后的访问。

### 4.1 对照返回值，分清句柄、权限与释放

测试中先绑定只读权限，随后把权限设为 0。这一步保留了对象。要分清对象是否还在，可以逐次看 [`tgpu_bind`](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) 和 [`tgpu_memory`](../../linux-6.18/drivers/gpu/tgpu/tgpu_mem.c) 操作了什么。

| 操作 | 句柄还能找到对象吗 | 叶项内容 | 对下一步的影响 |
| --- | --- | --- | --- |
| 第二项句柄不存在 | 第一项仍能找到 | 第一项维持原值 | 返回 `-EINVAL`，第一项仍允许原先的上传 |
| 只把 src 改成可读 | 能 | 普通页有效，只读 | 可以作为设备内拷贝的源 |
| 将 src 权限置零 | 能 | 全零 | 后续读取被拒，仍可再次绑定权限 |
| `TGPU_OP_FREE` | 旧句柄从对象表移除 | 清零并失效 | 归还虚拟页和显存页，编号以后可以复用 |

**为什么整批修改失败时不需要逐页撤销？** 第一个循环只保存查到的对象并检查权限位。全部检查通过后，第二个循环才逐一修改页表，最后对这个 Context 做一次失效。提交与修改受同一张卡的互斥锁保护。这里能保证的是参数检查失败时原映射保留。设备异常中断写表时，代码没有保存一份旧页表供通用回滚。

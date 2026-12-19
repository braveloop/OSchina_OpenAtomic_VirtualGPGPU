# 第16章　从 tgpu 接口到 ioctl

应用调用 `tgpuLaunchKernel` 时提供程序编号、参数表和线程布局。真正写进 BAR2 的命令还要带程序入口、Context 和设备序号。中间有两次转换，先由用户态库把调用参数整理成请求，再由内核驱动根据本卡资源生成设备命令。

## 1. 先找到和这张卡通信的入口

### 1.1 打开设备

- **位置**　公共接口在 [tgpu.h](../../userspace/include/tgpu.h)，实现位于 [libtgpu](../../userspace/libtgpu/tgpu.c)。
- **作用**　`tgpuInit` 检查进程能否读写 `accel0`。要选卡 5，调用 `tgpuContextCreateOnDevice` 并传入 5，实际打开的是 `/dev/accel/accel5`。
- **创建过程**　`open` 触发内核的 `tgpu_open`。设备文件打开后，库立即提交 INFO 请求，保存内核给出的 Context 编号，初始化锁和条件变量，创建默认流。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 246–282 行

```c
int tgpuContextCreateOnDevice(TgpuContext *out, int device)
{
    char path[64];
    TgpuStream default_stream;
    struct tgpu_request r = { .op = TGPU_OP_INFO };
    if (!out || device < 0)
        return -EINVAL;
    TgpuContext c = calloc(1, sizeof(*c));
    if (!c)
        return -ENOMEM;
    c->marker = -1;
    snprintf(path, sizeof(path), "/dev/accel/accel%d", device);
    c->fd = open(path, O_RDWR | O_CLOEXEC);
    int ret = c->fd < 0 ? -errno : submit(c, &r);
    if (!ret) {
        c->ctx_id = r.context;
        c->device = device;
        const char *trace = getenv("TGPU_TRACE_RUNTIME");
        if (trace && !strcmp(trace, "1"))
            c->marker = open("/sys/kernel/tracing/trace_marker", O_WRONLY | O_CLOEXEC);
        pthread_mutex_init(&c->lock, NULL);
        pthread_cond_init(&c->changed, NULL);
        ret = tgpuStreamCreate(c, &default_stream);
        if (!ret) {
            current = *out = c;
            return 0;
        }
        pthread_cond_destroy(&c->changed);
        pthread_mutex_destroy(&c->lock);
    }
    if (c->fd >= 0)
        close(c->fd);
    if (c->marker >= 0)
        close(c->marker);
    free(c);
    return ret;
}
```

创建成功会更新当前线程的 `current`。若程序使用多个线程，要区分函数显式传入的 Context 和调用线程当前选中的 Context。后面的 `tgpuDeviceSynchronize` 就使用后者。

### 1.2 为什么很多 API 都能走同一个 ioctl

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 56–60 行

```c
static int submit(TgpuContext c, struct tgpu_request *r)
{
    r->abi = TGPU_LINUX_ABI;
    return ioctl(c->fd, DRM_IOCTL_TGPU_EXEC, r) < 0 ? -errno : 0;
}
```

`submit` 填写 ABI 版本，使用当前 Context 的文件描述符调用 `DRM_IOCTL_TGPU_EXEC`。具体执行哪个操作由请求中的 `op` 决定。失败时库把 `errno` 转成负值传回上层。

## 2. 一次 Kernel 提交经过哪些结构

| 结构 | 所在位置 | 描述什么 |
| --- | --- | --- |
| `struct job` | [libtgpu](../../userspace/libtgpu/tgpu.c) | 流队列里一项工作和它需要等待的点 |
| `struct tgpu_request` | [用户与内核 ABI](../../userspace/include/abi/tgpu_uapi.h) | 操作码、对象句柄、偏移、长度和返回字段 |
| `GPGPUCommand` | [设备 ABI](../../userspace/include/abi/gpgpu_abi.h) | 设备理解的 64 字节命令，含引擎所需的地址和序号 |

### 2.1 应用交给 Runtime 的参数

以向量加为例，`kernel_id` 选 `GPU_KERNEL_VEC_ADD`，`handle` 指向参数表对象，`offset` 指定从对象的哪一处开始读参数。`grid` 和 `block` 的三个维度会复制进请求。入队时，Runtime 再填上流编号和 ticket。

[`tgpu_uapi.h`](../../userspace/include/abi/tgpu_uapi.h) · 第 49–58 行

```c
struct tgpu_request {
    __u32 abi, op;
    __u32 handle, other;
    __aligned_u64 gpu_va, ptr, offset, size;
    __u32 grid[3], block[3];
    __u32 shared_bytes, kernel_id;
    __aligned_u64 ticket, seqno;
    __u32 stream, generation, context, flags;
};
#define DRM_IOCTL_TGPU_EXEC _IOWR('d', 0x40, struct tgpu_request)
```

同一个字段会随操作改变含义。H2D 请求的 `ptr` 是用户数组地址，D2D 请求的 `ptr` 是源显存对象内的偏移。排查参数错误时应先看 `op`，再解释字段。

### 2.2 驱动接手后检查什么

[`tgpu_drv.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) · 第 14–55 行

```c
static int tgpu_exec(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct tgpu_ctx *c = file->driver_priv;
    struct tgpu_card *d = c->card;
    struct tgpu_request *r = data;
    int ret, idx;

    if (r->abi != TGPU_LINUX_ABI || r->flags)
        return -EINVAL;
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;

    mutex_lock(&d->lock);
    r->context = c->id;
    r->generation = c->generation;
    r->seqno = 0;
    if (d->offline || c->generation != d->generation) {
        ret = -EIO;
    } else if (r->op == TGPU_OP_MODEL) {
        ret = capable(CAP_SYS_RAWIO) ? tgpu_map_model(c, r) : -EPERM;
    } else if (r->op == TGPU_OP_PERF) {
        ret = -EPERM;
        if (capable(CAP_SYS_RAWIO)) {
            r->size = rd_pair(d, REG(PERF_FAST_LO));
            r->offset = rd_pair(d, REG(PERF_DOORBELLS_LO));
            r->ticket = rd_pair(d, REG(PERF_EXEC_NS_LO));
            ret = 0;
        }
    } else if (r->op == TGPU_OP_INFO) {
        r->size = (u64)d->npages * PAGE64;
        ret = 0;
    } else if (r->op == TGPU_OP_FAST_BATCH ||
               r->op == TGPU_OP_H2D || r->op == TGPU_OP_D2H ||
               r->op == TGPU_OP_D2D || r->op == TGPU_OP_LAUNCH) {
        ret = tgpu_submit(c, r);
    } else {
        ret = tgpu_memory(c, r);
    }
    mutex_unlock(&d->lock);
    drm_dev_exit(idx);
    return ret;
}
```

1. 检查版本和保留标志。`drm_dev_enter` 失败说明设备已经不可用。
2. 用 `file->driver_priv` 找到实际 Context。取得卡锁后写回 Context、代次，清除旧序号，检查卡是否离线或已复位。
3. INFO 可以直接返回容量。模型映射和性能计数要求 `CAP_SYS_RAWIO`。计算和拷贝进入 `tgpu_submit`，分配和修改权限进入 `tgpu_memory`。
4. 只有需要设备执行的路径才继续构造 `GPGPUCommand`。内核从对象表解析地址，分配本引擎的序号，写入命令环并等待处理结果。

### 2.3 参数表句柄怎样变成两条可以访问的地址

跟着 [vec_add.c](../../tests/linux/vec_add.c) 里的 `tgpuLaunchKernel` 走一遍。假设刚创建的 Context 没有分配其他数据对象，A、B、C 和参数表连续占用四个 GPU 虚拟页。

1. **应用传入。** `buffers[3]` 是参数表句柄。程序提前把 `0x01000000`、`0x01010000`、`0x01020000` 三个 GPU 地址写入这张表。本次调用只传表的句柄和偏移 0。
2. **Runtime 入队。** 请求携带 `GPU_KERNEL_VEC_ADD`、句柄、偏移、一个线程块和每块 32 个线程的配置。流线程从软件队列取到请求后，用本 Context 打开的文件描述符调用 `DRM_IOCTL_TGPU_EXEC`。
3. **KMD 生成入口。** [编号表](../../userspace/include/abi/tgpu_uapi.h) 中向量加的编号为 17。程序区从 `0x10000` 开始，每个程序占用 64 KiB。因此 `kernel_addr = 0x10000 + 17 × 0x10000 = 0x120000`。
4. **KMD 生成参数地址。** 对象表把 `buffers[3]` 解析成 BO。[`tgpu_dispatch`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) 把 `bo->va + offset` 填入 `kernel_args`，本例为 `0x01030000`。设备要先从程序入口取指，再按这个地址读参数表，才能找到 A、B、C。

如果程序能取指，却读不到 A，按顺序查参数表本身的映射、表内第一个 32 位地址以及 A 页的读权限。只核对 `kernel_addr` 无法覆盖这三处。

## 3. 查接口时从哪里开始

| 操作 | [tgpu.h](../../userspace/include/tgpu.h) 入口 |
| --- | --- |
| 选卡与上下文 | tgpuInit、tgpuContextCreateOnDevice、tgpuContextSetCurrent、tgpuContextDestroy |
| 内存 | tgpuMalloc、tgpuManagedAlloc、tgpuVmBind、tgpuFree |
| 移动和计算 | tgpuMemcpy、tgpuMemcpyAsync、tgpuCopyDeviceAsync、tgpuLaunchKernel |
| 模型与性能计数 | tgpuMapModel、tgpuLaunchFastBatchAsync、tgpuGetPerf |
| 流 | tgpuStreamCreate、tgpuStreamWaitEvent、tgpuStreamQuery、tgpuStreamSynchronize、tgpuStreamDestroy |
| 事件 | tgpuEventCreate、tgpuEventRecord、tgpuEventQuery、tgpuEventSynchronize、tgpuEventDestroy |
| 多流快照 | tgpuContextSynchronize、tgpuDeviceSynchronize |

碰到提交失败，先看异步 API 本身有没有成功入队，再看 [Stream 工作线程](17-streams.md) 调用 ioctl 的返回值。若 ioctl 已返回 `-EIO`，同时检查[复位代次与错误寄存器](../part-03-pcie/11-completion.md)。这三个位置分别对应应用、驱动和设备。

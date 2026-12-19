# 第18章　Event 依赖与同步范围

给向量加准备两条流。upload 上传 A、B 和参数表，compute 负责计算和回读。计算需要前三次上传的结果，但应用随后可能还要上传别的数据。Event 用来记住“等到第三项为止”这个条件。

## 1. 应用怎样表达这条依赖

下面是向量加程序里的实际顺序。`tgpuEventRecord` 放在第三次上传之后，`tgpuStreamWaitEvent` 放在发射计算之前。

[`vec_add.c`](../../tests/linux/vec_add.c) · 第 39–46 行

```c
TRY(tgpuMemcpyAsync(c, buffers[0], 0, a, sizeof(a), TGPU_MEMCPY_HOST_TO_DEVICE, upload));
TRY(tgpuMemcpyAsync(c, buffers[1], 0, b, sizeof(b), TGPU_MEMCPY_HOST_TO_DEVICE, upload));
TRY(tgpuMemcpyAsync(c, buffers[3], 0, args, sizeof(args), TGPU_MEMCPY_HOST_TO_DEVICE, upload));
TRY(tgpuEventRecord(c, ready, upload));
TRY(tgpuStreamWaitEvent(c, compute, ready, 0));
TRY(tgpuLaunchKernel(c, compute, GPU_KERNEL_VEC_ADD, buffers[3], 0, grid, block, 0));
TRY(tgpuMemcpyAsync(c, buffers[2], 0, sum, sizeof(sum), TGPU_MEMCPY_DEVICE_TO_HOST, compute));
TRY(tgpuDeviceSynchronize());
```

为了看清它的作用，假设应用在记录之后又往 upload 加了第四项。两条流各自从 ticket 1 开始。

```text
upload   t1   上传 A
         t2   上传 B
         t3   上传 args       此时记录 ready = {upload, 3}
         t4   后续无关工作    假设记录完成后又提交了一项

compute  t1   等待 {upload, 3}
         t2   发射 vec_add
         t3   下载 C
```

### 1.1 Record 保存的是哪个时刻

`tgpuEventRecord` 持锁读取源流的 `next`。此时即使设备还没完成第一笔上传，记录的目标也已经是 3。Event 内的 `point` 保存源流指针和 ticket 两个值。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 348–359 行

```c
int tgpuEventRecord(TgpuContext c, TgpuEvent e, TgpuStream s)
{
    if (!c || !e || e->ctx != c || (s && s->ctx != c))
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    if (!s)
        s = c->streams[0];
    drop(e->point);
    e->point = retain((struct point){s, s->next});
    pthread_mutex_unlock(&c->lock);
    return 0;
}
```

### 1.2 Wait 如何挡住后面的 Kernel

`tgpuStreamWaitEvent` 把一项空操作插到 compute 的软件队列，`after` 保存刚才的完成点。这个调用只负责登记依赖，应用线程可以继续提交 Kernel。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 375–383 行

```c
int tgpuStreamWaitEvent(TgpuContext c, TgpuStream s, TgpuEvent e, uint32_t flags)
{
    if (!c || !e || e->ctx != c || flags)
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    int ret = enqueue(c, s, (struct tgpu_request){0}, e->point);
    pthread_mutex_unlock(&c->lock);
    return ret;
}
```

compute 线程处理到这项时，等待 upload 的 `done` 至少为 3。等待项本身不发 ioctl，也不占设备环槽。它处理结束后，排在后面的 Kernel 自然才能运行。第四项即使仍在队列里，也不会改变刚才记录的目标。

## 2. 查询和阻塞等待用同一套判断

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 77–88 行

```c
static int observe(TgpuContext c, struct point p, int wait)
{
    TgpuStream s = p.stream;
    if (!s)
        return 0;
    while (s->done < p.ticket) {
        if (!wait)
            return -EAGAIN;
        pthread_cond_wait(&c->changed, &c->lock);
    }
    return s->failed && s->failed <= p.ticket ? s->error : 0;
}
```

- **还没到目标**　Query 返回 `-EAGAIN`。Synchronize 通过条件变量等待，醒来再比较。
- **已经到目标**　如果首次失败发生在目标之前或正好在目标上，返回该错误。如果失败发生在第四项，记录第三项的 Event 仍可成功。
- **没有记录过**　空的完成点没有源流，本实现直接返回成功。

| 调用 | 检查的范围 |
| --- | --- |
| `tgpuEventQuery / Synchronize` | Event 所记录的源流完成点 |
| `tgpuStreamQuery / Synchronize` | 调用时这条流已经接收的工作 |
| `tgpuContextSynchronize` | 传入的 Context 中所有流的快照 |
| `tgpuDeviceSynchronize` | 调用线程当前 Context 的所有流，其他进程不在其中 |

## 3. 同步多条流时为什么要先拍快照

假设开始同步时，upload 已提交 3 项，compute 已提交 2 项。如果先等 upload，再去读 compute 的最新位置，等待期间新增的第 3 项也会被算进来。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 212–230 行

```c
static int snapshot(TgpuContext c)
{
    struct point points[MAX_STREAMS];
    unsigned n = 0;
    int err = 0;

    for (unsigned i = 0; i < MAX_STREAMS; i++) {
        TgpuStream s = c->streams[i];
        if (s)
            points[n++] = retain((struct point){s, s->next});
    }
    for (unsigned i = 0; i < n; i++) {
        int ret = observe(c, points[i], 1);
        if (!err)
            err = ret;
        drop(points[i]);
    }
    return err;
}
```

`snapshot` 先把所有流的目标都保存下来，然后逐个等待并释放引用。因此这一次只等 upload 的 3 和 compute 的 2。`tgpuDeviceSynchronize` 取的是调用线程的当前 Context，在另一进程打开的同一张卡上提交工作不会被这份快照收进来。

## 4. Event 被销毁后原来的等待还有效吗

`retain` 给源流增加引用，`drop` 在用完后归还。队列项保存的是记录时的那一份完成点。重新记录或销毁 Event 只改变 Event 自己持有的引用。

[`memory.c`](../../tests/linux/memory.c) · 第 37–46 行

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
```

这段测试先让默认流依赖设备内拷贝，再销毁 Event 和源流。源流销毁会等工作线程退出。默认流仍能用持有的完成点核对结果，最终下载并逐字节比较。

## 5. 错误发生在 Event 前后，查询结果有什么区别

沿用上传流的例子。`ready` 记录在 ticket 3，随后又提交一项 ticket 4。假定第 4 项执行失败，流线程把首个失败位置写成 `failed=4`，错误码保存在 `error`。此时应如何判断前三项？

| 查询时的流状态 | 查询目标 | [`observe`](../../userspace/libtgpu/tgpu.c) 的判断 |
| --- | --- | --- |
| `done=2` | `ready` 指向 3 | 还差一项。查询立即返回 `-EAGAIN`，同步等待则继续睡眠 |
| `done=3` | `ready` 指向 3 | 已到目标，返回成功 |
| `done=4, failed=4` | 原来的 `ready` 仍指向 3 | 最早的错误在目标之后，仍返回成功 |
| `done=4, failed=4` | 同步到 4 | 目标包含这次失败，返回保存的错误 |

把失败改到 ticket 2，情况就变了。上传流的第 3 项即使因前序失败而跳过，流线程也会处理完它的队列记录。计算流等到 `done >= 3` 后发现 `failed <= 3`，等待项收到错误。排在等待项后面的 Kernel 会继承流错误，后台线程不再为它发起计算 ioctl。

这解释了为什么 Trace 里可能看见 Kernel 的 `enqueue`，却没有相应的 `doorbell`。先检查它前面的等待项和源流最早的错误位置，再查硬件环。

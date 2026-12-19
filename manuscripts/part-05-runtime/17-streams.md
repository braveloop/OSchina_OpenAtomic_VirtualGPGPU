# 第17章　Stream 队列与异步提交

调用 `tgpuMemcpyAsync` 后，应用可以继续准备下一份数据。此时任务可能还在用户空间排队。真正进入内核、等待 GPU 完成的是这条流自己的后台线程。下面用两次连续上传说明任务存在哪里、谁推进进度、队列满了怎么办。

## 1. 创建流时建立的对象

### 1.1 软件队列

`tgpu_stream` 里有一个 128 项的循环队列。每个 `job` 保存请求和一个可选的前序完成点。流内按接收顺序处理，因此只需记录三个位置。

- `next` 表示已经接收了多少项。下一项的 ticket 是 `next + 1`。
- `done` 表示已经处理完多少项，包含处理失败的项。
- `failed` 记录首次失败的位置，`error` 记录失败原因。因此 `done` 追上 `next` 后还要查错误。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 12–35 行

```c
#define DEPTH 128
#define MAX_STREAMS 32
struct point {
    TgpuStream stream;
    uint64_t ticket;
};
struct job {
    struct tgpu_request request;
    struct point after;
};
struct tgpu_stream {
    TgpuContext ctx;
    unsigned id;
    pthread_t worker;
    uint64_t next, done, failed;
    int error, closed;
    unsigned refs;
    struct job queue[DEPTH];
};
struct tgpu_event {
    TgpuContext ctx;
    struct point point;
    TgpuEvent next;
};
```

### 1.2 谁来消费队列

每个 Context 最多有 32 条流，包含编号 0 的默认流。`tgpuStreamCreate` 找到空编号后调用 `pthread_create`，让新线程运行 `progress`。没有空位时返回 `-EBUSY`。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 153–173 行

```c
int tgpuStreamCreate(TgpuContext c, TgpuStream *out)
{
    if (!c || !out)
        return -EINVAL;
    TgpuStream s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->ctx = c;
    s->refs = 1;
    pthread_mutex_lock(&c->lock);
    while (s->id < MAX_STREAMS && c->streams[s->id])
        s->id++;
    int ret = c->closing || s->id == MAX_STREAMS ? EBUSY :
              pthread_create(&s->worker, NULL, progress, s);
    if (ret)
        free(s);
    else
        *out = c->streams[s->id] = s;
    pthread_mutex_unlock(&c->lock);
    return -ret;
}
```

这个线程运行在客体 Linux 用户空间。QEMU 里执行 RV32 指令的 Worker 运行在宿主机。创建一条流只会增加前一种线程。

## 2. 两个提交线程会不会占用同一个槽

`push` 在调用 `enqueue` 之前取得 Context 的互斥锁。即使两个应用线程同时向同一条流提交，读计数、写槽、推进计数也会按获得锁的先后依次发生。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 143–151 行

```c
static int push(TgpuContext c, TgpuStream s, struct tgpu_request r)
{
    if (!c)
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    int ret = enqueue(c, s, r, (struct point){0});
    pthread_mutex_unlock(&c->lock);
    return ret;
}
```

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 124–141 行

```c
static int enqueue(TgpuContext c, TgpuStream s, struct tgpu_request r, struct point after)
{
    if (!s)
        s = c->streams[0];
    if (!s || s->ctx != c || s->closed || c->closing)
        return -EINVAL;
    if (c->draining || s->next - s->done == DEPTH)
        return -EAGAIN;
    if (s->error)
        return s->error;
    r.ticket = s->next + 1;
    r.stream = s->id;
    s->queue[s->next % DEPTH] = (struct job){r, retain(after)};
    s->next++;
    marker(c, "enqueue", &r, 0);
    pthread_cond_broadcast(&c->changed);
    return 0;
}
```

假设队列刚创建。第一次上传 A 写槽 0，获得 ticket 1。第二次上传 B 写槽 1，获得 ticket 2。等 A 处理完，`done` 变为 1。下一次回绕到槽 0 时，必须确认原来的 A 已处理完。

当 `next - done == 128`，或 Context 正为修改映射等操作等待旧任务结束，入队返回 `-EAGAIN`。本次请求没有占槽，也没有获得 ticket。调用方要检查返回值，稍后再尝试。

### 2.1 逐次看两个线程怎样复用槽 0

假设某条流已经接受 127 项，`next=127`、`done=0`，后台线程还在处理第 1 项。应用线程甲和乙此时都要再追加一次上传。

1. 甲先拿到 Context 互斥锁，读到队列还有一个空位。它把请求放在 `queue[127]`，分配 `ticket=128`，再把 `next` 更新到 128。
2. 乙随后拿锁。它读到 `next - done = 128`，`enqueue` 返回 `-EAGAIN`，没有消耗新的 ticket。应用需要保留这次请求，等流有空位后再提交。
3. 后台线程完成第 1 项并重新持锁，将 `done` 改为 1。现在 `next - done = 127`，允许再追加一项。假设没有其他提交者，乙重试时取得 `ticket=129`，写入 `queue[128 % 128]`，即槽 0。

这里最容易看错的是第 1 项的释放时机。后台线程拿到队头副本时，`done` 仍然是 0。等执行结果已经确定，才会推进 `done`。因此在途的那一项也计入 128 项上限。若甲和乙同时到达，谁先入队取决于谁先取得锁。

## 3. 后台线程在什么时候释放锁

### 3.1 等待任务和前序依赖

队列空时，线程睡在条件变量上。收到通知后从 `done % DEPTH` 复制队头工作，先检查流错误，再等待 `after` 指定的前序任务。条件变量等待期间会暂时释放互斥锁，其他线程才有机会推进对应的完成计数。

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 90–110 行

```c
static void *progress(void *opaque)
{
    TgpuStream s = opaque;
    TgpuContext c = s->ctx;

    pthread_mutex_lock(&c->lock);
    for (;;) {
        while (s->done == s->next && !s->closed)
            pthread_cond_wait(&c->changed, &c->lock);
        if (s->done == s->next)
            break;
        struct job job = s->queue[s->done % DEPTH];
        int ret = s->error ? s->error : observe(c, job.after, 1);
        drop(job.after);
        if (!ret && job.request.op) {
            pthread_mutex_unlock(&c->lock);
            marker(c, "ioctl_begin", &job.request, 0);
            ret = submit(c, &job.request);
            marker(c, "ioctl_return", &job.request, ret);
            pthread_mutex_lock(&c->lock);
        }
```

工作需要进入内核时，线程先释放 Context 锁，再调用 `submit`。这样即使 ioctl 还在等 GPU，应用仍可以往有空位的流中追加请求。内核另有每卡互斥锁，所以应用可以提前返回，同卡的两个 ioctl 仍可能依次执行。

### 3.2 任务完成和失败怎样上报

[`tgpu.c`](../../userspace/libtgpu/tgpu.c) · 第 111–122 行

```c
        if (job.request.op == TGPU_OP_FAST_BATCH)
            free((void *)(uintptr_t)job.request.ptr);
        s->done++;
        if (ret && !s->failed) {
            s->failed = s->done;
            s->error = ret;
        }
        pthread_cond_broadcast(&c->changed);
    }
    pthread_mutex_unlock(&c->lock);
    return NULL;
}
```

线程重新持锁后推进 `done`，保存首个错误，广播进度变化。若前一项已经失败，后面的工作会继承错误并跳过提交。销毁流时先关闭入口，唤醒线程处理剩余队列，最后 `pthread_join` 等它退出。

## 4. 上传函数返回后能不能立刻释放数组

普通 `tgpuMemcpyAsync` 只复制请求，里面仍然存着用户指针。后台线程可能尚未开始读 A。要等相应的 Stream 或 Event 成功完成，才能改写或释放上传缓冲区。下载同理，完成后才能使用结果。同步函数 `tgpuMemcpy` 内部先向默认流入队，再等待默认流。

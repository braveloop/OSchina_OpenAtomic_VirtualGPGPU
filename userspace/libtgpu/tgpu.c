// SPDX-License-Identifier: GPL-2.0
#include "tgpu.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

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
struct tgpu_context {
    int fd, marker;
    unsigned device, ctx_id;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    TgpuStream streams[MAX_STREAMS];
    TgpuEvent events;
    int closing, draining;
};
static _Thread_local TgpuContext current;

static void marker(TgpuContext c, const char *stage, const struct tgpu_request *r,
                   int status)
{
    if (c->marker >= 0)
        dprintf(c->marker, "tgpu %s card=%u ctx=%u stream=%u ticket=%llu op=%u status=%d\n",
                stage, c->device, c->ctx_id, r->stream,
                (unsigned long long)r->ticket, r->op, status);
}

static int submit(TgpuContext c, struct tgpu_request *r)
{
    r->abi = TGPU_LINUX_ABI;
    return ioctl(c->fd, DRM_IOCTL_TGPU_EXEC, r) < 0 ? -errno : 0;
}

/* Points retain the source timeline even if the event is re-recorded or
 * its source stream has been destroyed. All refs are under the context lock. */
static struct point retain(struct point p)
{
    if (p.stream)
        p.stream->refs++;
    return p;
}

static void drop(struct point p)
{
    if (p.stream && --p.stream->refs == 0)
        free(p.stream);
}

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

static int push(TgpuContext c, TgpuStream s, struct tgpu_request r)
{
    if (!c)
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    int ret = enqueue(c, s, r, (struct point){0});
    pthread_mutex_unlock(&c->lock);
    return ret;
}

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

static int destroy_stream(TgpuContext c, TgpuStream s)
{
    pthread_mutex_lock(&c->lock);
    s->closed = 1;
    pthread_cond_broadcast(&c->changed);
    pthread_mutex_unlock(&c->lock);
    pthread_join(s->worker, NULL);
    pthread_mutex_lock(&c->lock);
    int ret = s->error;
    c->streams[s->id] = NULL;
    drop((struct point){s, 0});
    pthread_mutex_unlock(&c->lock);
    return ret;
}

int tgpuStreamDestroy(TgpuContext c, TgpuStream s)
{
    return !c || !s || s->ctx != c || !s->id ? -EINVAL : destroy_stream(c, s);
}

static int stream_status(TgpuContext c, TgpuStream s, int wait)
{
    if (!c || (s && s->ctx != c))
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    if (!s)
        s = c->streams[0];
    struct point p = retain((struct point){s, s->next});
    int ret = observe(c, p, wait);
    drop(p);
    pthread_mutex_unlock(&c->lock);
    return ret;
}

int tgpuStreamQuery(TgpuContext c, TgpuStream s) { return stream_status(c, s, 0); }
int tgpuStreamSynchronize(TgpuContext c, TgpuStream s) { return stream_status(c, s, 1); }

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

int tgpuContextSynchronize(TgpuContext c)
{
    if (!c)
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    int ret = snapshot(c);
    pthread_mutex_unlock(&c->lock);
    return ret;
}

int tgpuDeviceSynchronize(void) { return tgpuContextSynchronize(current); }

int tgpuInit(void) { return access("/dev/accel/accel0", R_OK | W_OK) ? -errno : 0; }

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

int tgpuContextCreate(TgpuContext *c) { return tgpuContextCreateOnDevice(c, 0); }
int tgpuContextSetCurrent(TgpuContext c) { current = c; return 0; }
int tgpuContextGetCurrent(TgpuContext *out)
{
    if (!out)
        return -EINVAL;
    *out = current;
    return 0;
}

int tgpuContextDestroy(TgpuContext c)
{
    if (!c)
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    c->closing = 1;
    int ret = snapshot(c);
    pthread_mutex_unlock(&c->lock);
    while (c->events)
        tgpuEventDestroy(c, c->events);
    for (unsigned i = 0; i < MAX_STREAMS; i++)
        if (c->streams[i])
            destroy_stream(c, c->streams[i]);
    if (current == c)
        current = NULL;
    close(c->fd);
    if (c->marker >= 0)
        close(c->marker);
    pthread_cond_destroy(&c->changed);
    pthread_mutex_destroy(&c->lock);
    free(c);
    return ret;
}

int tgpuEventCreate(TgpuContext c, TgpuEvent *out)
{
    if (!c || !out)
        return -EINVAL;
    TgpuEvent e = calloc(1, sizeof(*e));
    if (!e)
        return -ENOMEM;
    e->ctx = c;
    pthread_mutex_lock(&c->lock);
    e->next = c->events;
    *out = c->events = e;
    pthread_mutex_unlock(&c->lock);
    return 0;
}

int tgpuEventDestroy(TgpuContext c, TgpuEvent e)
{
    if (!c || !e || e->ctx != c)
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    TgpuEvent *link = &c->events;
    while (*link != e)
        link = &(*link)->next;
    *link = e->next;
    drop(e->point);
    free(e);
    pthread_mutex_unlock(&c->lock);
    return 0;
}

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

static int event_status(TgpuContext c, TgpuEvent e, int wait)
{
    if (!c || !e || e->ctx != c)
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    struct point p = retain(e->point);
    int ret = observe(c, p, wait);
    drop(p);
    pthread_mutex_unlock(&c->lock);
    return ret;
}
int tgpuEventQuery(TgpuContext c, TgpuEvent e) { return event_status(c, e, 0); }
int tgpuEventSynchronize(TgpuContext c, TgpuEvent e) { return event_status(c, e, 1); }

int tgpuStreamWaitEvent(TgpuContext c, TgpuStream s, TgpuEvent e, uint32_t flags)
{
    if (!c || !e || e->ctx != c || flags)
        return -EINVAL;
    pthread_mutex_lock(&c->lock);
    int ret = enqueue(c, s, (struct tgpu_request){0}, e->point);
    pthread_mutex_unlock(&c->lock);
    return ret;
}

int tgpuMapModel(TgpuContext c, struct tgpu_model *model)
{
    struct tgpu_request r = { .op = TGPU_OP_MODEL };
    if (!c || !model)
        return -EINVAL;
    int ret = submit(c, &r);
    if (!ret)
        *model = (struct tgpu_model){r.gpu_va, r.size, r.offset, r.other};
    return ret;
}

static int allocate(TgpuContext c, TgpuMemory *handle, uint64_t *va, size_t size, int op)
{
    if (!c || !handle || !va)
        return -EINVAL;
    struct tgpu_request r = { .op = op, .size = size };
    int ret = submit(c, &r);
    if (!ret) {
        *handle = r.handle;
        *va = r.gpu_va;
    }
    return ret;
}
int tgpuMalloc(TgpuContext c, TgpuMemory *h, uint64_t *v, size_t n)
{ return allocate(c, h, v, n, TGPU_OP_ALLOC); }
int tgpuManagedAlloc(TgpuContext c, TgpuMemory *h, uint64_t *v, size_t n)
{ return allocate(c, h, v, n, TGPU_OP_MANAGED); }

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

int tgpuMemcpyAsync(TgpuContext c, TgpuMemory h, size_t offset, void *host,
                    size_t n, TgpuMemcpyKind kind, TgpuStream stream)
{
    if (kind != TGPU_MEMCPY_HOST_TO_DEVICE && kind != TGPU_MEMCPY_DEVICE_TO_HOST)
        return -EINVAL;
    return push(c, stream, (struct tgpu_request){
        .op = kind == TGPU_MEMCPY_HOST_TO_DEVICE ? TGPU_OP_H2D : TGPU_OP_D2H,
        .handle = h, .offset = offset, .ptr = (uintptr_t)host, .size = n });
}
int tgpuMemcpy(TgpuContext c, TgpuMemory h, size_t offset, void *p,
               size_t n, TgpuMemcpyKind kind)
{
    int ret = tgpuMemcpyAsync(c, h, offset, p, n, kind, NULL);
    return ret ? ret : tgpuStreamSynchronize(c, NULL);
}
int tgpuCopyDeviceAsync(TgpuContext c, TgpuMemory dst, size_t off, TgpuMemory src,
                        size_t from, size_t n, TgpuStream s)
{
    return push(c, s, (struct tgpu_request){ .op = TGPU_OP_D2D,
         .handle = dst, .other = src, .offset = off, .ptr = from, .size = n });
}
int tgpuGetPerf(TgpuContext c, struct tgpu_perf *perf)
{
    struct tgpu_request r = { .op = TGPU_OP_PERF };
    if (!c || !perf)
        return -EINVAL;
    int ret = submit(c, &r);
    if (!ret)
        *perf = (struct tgpu_perf){r.size, r.offset, r.ticket};
    return ret;
}

int tgpuLaunchFastBatchAsync(TgpuContext c, TgpuStream s, TgpuMemory args,
                             const struct tgpu_fast_op *ops, size_t n)
{
    if (!c || !ops || !n || n > TGPU_BATCH_MAX)
        return -EINVAL;
    size_t bytes = n * sizeof(*ops);
    void *copy = malloc(bytes);
    if (!copy)
        return -ENOMEM;
    memcpy(copy, ops, bytes);
    int ret = push(c, s, (struct tgpu_request){ .op = TGPU_OP_FAST_BATCH,
                   .handle = args, .ptr = (uintptr_t)copy, .size = n });
    if (ret)
        free(copy);
    return ret;
}

int tgpuLaunchKernel(TgpuContext c, TgpuStream s, uint32_t id, TgpuMemory args,
                     size_t off, const uint32_t grid[3], const uint32_t block[3],
                     uint32_t shared)
{
    if (!grid || !block)
        return -EINVAL;
    struct tgpu_request r = { .op = TGPU_OP_LAUNCH, .kernel_id = id,
        .handle = args, .offset = off, .shared_bytes = shared };
    memcpy(r.grid, grid, sizeof(r.grid));
    memcpy(r.block, block, sizeof(r.block));
    return push(c, s, r);
}

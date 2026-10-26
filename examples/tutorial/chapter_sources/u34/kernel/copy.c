#include "copy.h"
#include "gpu_vm.h"
#include "pin.h"
#include "pool.h"

typedef enum TuCopyJobState {
    TU_COPY_PREPARED,
    TU_COPY_RUNNING,
    TU_COPY_TERMINAL,
} TuCopyJobState;

typedef struct TuCopyJob {
    TuTask *owner;
    TuContext *context;
    TuHostPin *pin;
    TuBoCopyLease lease;
    TuBoTransfer segment;
    u64 context_handle;
    u64 pin_offset;
    u64 width_bytes;
    u64 height;
    u64 host_pitch;
    u64 bo_pitch;
    u64 row;
    u64 column;
    u64 resource_epoch;
    u32 device;
    u32 generation;
    u32 segment_bytes;
    u32 direction;
    int result;
    TuCopyJobState state;
    bool active;
} TuCopyJob;

static TuCopyJob tu_copy_jobs[TU_COPY_JOB_CAPACITY];

static TuCopyJob *tu_copy_job_get(u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuCopyJob *job;

    if (!slot || slot > TU_COPY_JOB_CAPACITY || !generation)
        return NULL;
    job = &tu_copy_jobs[slot - 1U];
    return job->active && job->generation == generation ? job : NULL;
}

static void tu_copy_job_release(TuCopyJob *job)
{
    if (job->segment.submitted && !job->segment.quiet)
        panic("tutorial Copy DMA still owns pinned pages");
    tu_gpu_vm_hold_end(job->context);
    tu_bo_copy_release(&job->lease);
    tu_pin_put(job->pin);
    tu_context_put(job->context);
    job->active = false;
    job->context = NULL;
    job->pin = NULL;
}

static int tu_copy_job_prepare_shape(TuTask *owner,
                                     const TuCopy2DAsync *request,
                                     u64 *handle, u32 *device)
{
    TuCopyJob *job = NULL;
    TuContext *context;
    TuHostPin *pin;
    TuBoCopyLease lease;
    u64 host_span;
    u64 bo_span;
    u64 rows;
    u32 access;
    int status;

    if (!owner || !request || !handle || !device || !request->width_bytes ||
        !request->height || request->host_pitch < request->width_bytes ||
        request->bo_pitch < request->width_bytes || request->reserved ||
        request->direction > TU_BO_COPY_D2H)
        return TU_UAPI_INVALID;
    rows = request->height - 1U;
    if (rows > (~0ULL - request->width_bytes) / request->host_pitch ||
        rows > (~0ULL - request->width_bytes) / request->bo_pitch)
        return TU_UAPI_INVALID;
    host_span = rows * request->host_pitch + request->width_bytes;
    bo_span = rows * request->bo_pitch + request->width_bytes;
    if (request->host_offset > ~0ULL - host_span ||
        request->bo_offset > ~0ULL - bo_span)
        return TU_UAPI_INVALID;
    *handle = 0;
    status = tu_context_acquire(owner, request->context, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (tu_pool_context_closing(context)) {
        status = TU_UAPI_BUSY;
        goto put_context;
    }
    access = request->direction == TU_BO_COPY_H2D ?
             TU_HOST_ACCESS_READ : TU_HOST_ACCESS_WRITE;
    status = tu_pin_acquire(owner, request->pin, request->host_offset,
                             host_span, access, &pin);
    if (status != TU_UAPI_OK)
        goto put_context;
    status = tu_bo_copy_acquire(owner, context, request->bo,
                                request->bo_offset, bo_span, &lease);
    if (status != TU_UAPI_OK)
        goto put_pin;
    for (u32 i = 0; i < TU_COPY_JOB_CAPACITY; ++i)
        if (!tu_copy_jobs[i].active &&
            tu_copy_jobs[i].generation != ~0U) {
            job = &tu_copy_jobs[i];
            break;
        }
    if (!job) {
        status = TU_UAPI_NO_MEMORY;
        goto put_lease;
    }
    status = tu_gpu_vm_copy_hold_begin(context);
    if (status != TU_UAPI_OK)
        goto put_lease;
    u32 generation = job->generation + 1U;

    *job = (TuCopyJob){0};
    job->generation = generation;
    job->owner = owner;
    job->context = context;
    job->pin = pin;
    job->lease = lease;
    job->context_handle = request->context;
    job->pin_offset = request->host_offset;
    job->width_bytes = request->width_bytes;
    job->height = request->height;
    job->host_pitch = request->host_pitch;
    job->bo_pitch = request->bo_pitch;
    job->resource_epoch = tu_context_resource_epoch(context);
    job->device = tu_context_device(context);
    job->direction = request->direction;
    job->state = TU_COPY_PREPARED;
    job->active = true;
    *device = job->device;
    *handle = ((u64)generation << 32) |
              (u32)(job - tu_copy_jobs + 1U);
    return TU_UAPI_OK;
put_lease:
    tu_bo_copy_release(&lease);
put_pin:
    tu_pin_put(pin);
put_context:
    tu_context_put(context);
    return status;
}

int tu_copy_job_prepare(TuTask *owner, const TuCopyAsync *request,
                        u64 *handle, u32 *device)
{
    TuCopy2DAsync shape;

    if (!request)
        return TU_UAPI_INVALID;
    shape = (TuCopy2DAsync){.context = request->context,
                            .pin = request->pin,
                            .host_offset = request->host_offset,
                            .bo = request->bo,
                            .bo_offset = request->bo_offset,
                            .width_bytes = request->bytes,
                            .height = 1,
                            .host_pitch = request->bytes,
                            .bo_pitch = request->bytes,
                            .direction = request->direction,
                            .reserved = request->reserved};
    return tu_copy_job_prepare_shape(owner, &shape, handle, device);
}

int tu_copy_job_prepare_2d(TuTask *owner, const TuCopy2DAsync *request,
                           u64 *handle, u32 *device)
{
    return tu_copy_job_prepare_shape(owner, request, handle, device);
}



static int tu_copy_job_submit_next(TuCopyJob *job)
{
    TuContext *current;
    u64 gpa;
    u32 chunk;
    int status;

    status = tu_context_acquire(job->owner, job->context_handle, &current);
    if (status != TU_UAPI_OK)
        return status == TU_UAPI_NOT_READY ? TU_UAPI_EXECUTION : status;
    if (current != job->context ||
        tu_context_resource_epoch(current) != job->resource_epoch)
        status = TU_UAPI_STALE;
    tu_context_put(current);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_pin_segment(job->pin,
                             job->pin_offset + job->row * job->host_pitch +
                             job->column,
                             job->width_bytes - job->column, &gpa, &chunk);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_bo_copy_submit(&job->lease,
                               job->row * job->bo_pitch + job->column,
                               gpa, chunk,
                               job->direction == TU_BO_COPY_D2H,
                               &job->segment);
    if (status == TU_UAPI_OK)
        job->segment_bytes = chunk;
    return status;
}

int tu_copy_job_start(u64 handle)
{
    TuCopyJob *job = tu_copy_job_get(handle);
    int status;

    if (!job || job->state != TU_COPY_PREPARED)
        return TU_UAPI_STALE;
    status = tu_copy_job_submit_next(job);
    if (status == TU_UAPI_OK)
        job->state = TU_COPY_RUNNING;
    else {
        job->result = status;
        job->state = TU_COPY_TERMINAL; /* No descriptor was accepted. */
    }
    return TU_UAPI_OK;
}

int tu_copy_job_poll(u64 handle)
{
    TuCopyJob *job = tu_copy_job_get(handle);
    int status;

    if (!job)
        return TU_UAPI_STALE;
    if (job->state == TU_COPY_TERMINAL)
        return job->result;
    if (job->state != TU_COPY_RUNNING)
        return TU_UAPI_INVALID;
    if (!job->segment.submitted)
        return TU_UAPI_INVALID;
    status = tu_ring_poll(job->segment.ring, job->segment.seqno);
    if (status == TU_UAPI_NOT_READY)
        return status;
    if (status != TU_UAPI_OK && status != TU_UAPI_EXECUTION &&
        status != TU_UAPI_STALE)
        return TU_UAPI_NOT_READY; /* Unknown quiet retains every owner. */
    job->segment.quiet = true; /* Poll terminal implies device quiet. */
    job->segment.submitted = false; /* Whole Job still owns the BO lease. */
    if (status == TU_UAPI_OK) {
        job->column += job->segment_bytes;
        if (job->column == job->width_bytes) {
            job->column = 0;
            ++job->row;
        }
        if (job->row < job->height) {
            status = tu_copy_job_submit_next(job);
            if (status == TU_UAPI_OK)
                return TU_UAPI_NOT_READY;
        }
    }
    job->result = status;
    job->state = TU_COPY_TERMINAL;
    return status;
}

int tu_copy_job_reap(u64 handle, int *result)
{
    TuCopyJob *job = tu_copy_job_get(handle);

    if (!job || !result || job->state != TU_COPY_TERMINAL)
        return TU_UAPI_INVALID;
    *result = job->result;
    tu_copy_job_release(job);
    return TU_UAPI_OK;
}

int tu_copy_job_cancel(u64 handle)
{
    TuCopyJob *job = tu_copy_job_get(handle);

    if (!job)
        return TU_UAPI_STALE;
    if (job->state != TU_COPY_PREPARED)
        return TU_UAPI_BUSY;
    tu_copy_job_release(job);
    return TU_UAPI_OK;
}

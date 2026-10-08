#include "tu_userlib.h"
#include "tu_device_abi.h"

#define U23_PAGE 65536ULL
#define U23_WORDS 32U
#define U23_OUTPUTS 4U
#define U23_BUFFERS (2U + U23_OUTPUTS)
#define U23_ATTEMPTS 16U

extern const unsigned char tu_user_gpu_stream_add_start[];
extern const unsigned char tu_user_gpu_stream_add_end[];

static TuU32 input_a[U23_WORDS], input_b[U23_WORDS];
static TuU32 output[U23_WORDS], params[U23_OUTPUTS][3];
static const TuStreamHandle readonly_stale_cancel = {
    .header = {.version = TU_UAPI_VERSION, .size = sizeof(TuStreamHandle)},
    .stream = 0
};

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

/* A peer Task can temporarily occupy the card's physical ring. */
static TuS64 external_request(TuU32 operation, void *request, TuU32 bytes)
{
    for (TuU32 attempt = 0; attempt < 8192U; ++attempt) {
        TuS64 status = tu_gpu_request(operation, request, bytes);

        if (status != TU_UAPI_BUSY)
            return status;
        if (tu_user_yield() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_TIMEOUT;
}

static TuS64 copy(TuU64 context, TuU64 bo, void *data, TuU32 direction)
{
    TuBoCopy request = {0};

    header(&request.header, sizeof(request));
    request.context = context;
    request.handle = bo;
    request.user_va = (TuU64)data;
    request.bytes = U23_WORDS * sizeof(TuU32);
    request.direction = direction;
    return external_request(TU_UAPI_BO_COPY, &request, sizeof(request));
}

static int mapped_buffer(TuU64 context, TuU32 index, TuU64 *bo, TuU64 *va)
{
    TuBoCreate create = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};

    header(&create.header, sizeof(create));
    create.context = context;
    create.bytes = U23_PAGE;
    if (external_request(TU_UAPI_BO_CREATE, &create,
                         sizeof(create)) != TU_UAPI_OK)
        return -1;
    *bo = create.handle;
    header(&reserve.header, sizeof(reserve));
    reserve.context = context;
    reserve.address = 0x40000ULL + (TuU64)index * U23_PAGE;
    reserve.bytes = U23_PAGE;
    if (tu_gpu_request(TU_UAPI_VA_RESERVE, &reserve,
                       sizeof(reserve)) != TU_UAPI_OK)
        return -1;
    *va = reserve.address;
    header(&map.header, sizeof(map));
    map.context = context;
    map.address = *va;
    map.bo_handle = *bo;
    map.bytes = U23_PAGE;
    map.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    return external_request(TU_UAPI_VM_MAP, &map, sizeof(map)) == TU_UAPI_OK ?
           0 : -1;
}

static TuS64 load(TuU64 context, TuU64 *module, TuU64 *function)
{
    TuModuleLoad request = {0};
    TuFunctionGet get = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.context = context;
    request.image_uva = (TuU64)tu_user_gpu_stream_add_start;
    request.image_bytes = (TuU32)((TuU64)tu_user_gpu_stream_add_end -
                                   (TuU64)tu_user_gpu_stream_add_start);
    request.param_bytes = sizeof(params[0]);
    status = external_request(TU_UAPI_MODULE_LOAD, &request, sizeof(request));
    if (status != TU_UAPI_OK)
        return status;
    *module = request.module;
    header(&get.header, sizeof(get));
    get.module = *module;
    get.name[0] = 'm';
    get.name[1] = 'a';
    get.name[2] = 'i';
    get.name[3] = 'n';
    status = tu_gpu_request(TU_UAPI_FUNCTION_GET, &get, sizeof(get));
    if (status == TU_UAPI_OK)
        *function = get.function;
    return status;
}

static TuS64 stream_create(TuU64 context, TuU64 *stream)
{
    TuStreamCreate request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.context = context;
    status = tu_gpu_request(TU_UAPI_STREAM_CREATE, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *stream = request.stream;
    return status;
}

static TuS64 stream_op(TuU32 operation, TuU64 stream)
{
    TuStreamHandle request = {0};

    header(&request.header, sizeof(request));
    request.stream = stream;
    return tu_gpu_request(operation, &request, sizeof(request));
}

static TuS64 enqueue(TuU64 context, TuU64 stream, TuU64 function,
                     TuU32 values[3])
{
    TuLaunchAsync request = {0};

    header(&request.header, sizeof(request));
    request.context = context;
    request.stream = stream;
    request.function = function;
    request.params_uva = (TuU64)values;
    request.param_bytes = sizeof(params[0]);
    request.grid = 1U;
    request.block = U23_WORDS;
    return tu_gpu_request(TU_UAPI_LAUNCH_ASYNC, &request, sizeof(request));
}

static TuU32 sentinel(TuU32 card, TuU32 slot, TuU32 round,
                      TuU32 output_index, TuU32 lane)
{
    return 0x23000000U + 0x100000U * card + 0x10000U * slot +
           0x1000U * round + 0x100U * output_index + lane;
}

static int fill_inputs(TuU64 context, const TuU64 bo[U23_BUFFERS],
                       TuU32 card, TuU32 slot, TuU32 round)
{
    for (TuU32 lane = 0; lane < U23_WORDS; ++lane) {
        input_a[lane] = 2300U * card + 251U * slot +
                        43U * round + 3U * lane;
        input_b[lane] = 29U * card + 17U * slot +
                        11U * round + 5U * lane;
    }
    return copy(context, bo[0], input_a, TU_BO_COPY_H2D) == TU_UAPI_OK &&
           copy(context, bo[1], input_b, TU_BO_COPY_H2D) == TU_UAPI_OK ?
           0 : -1;
}

static int fill_sentinels(TuU64 context, const TuU64 bo[U23_BUFFERS],
                          TuU32 card, TuU32 slot, TuU32 round)
{
    for (TuU32 image = 0; image < U23_OUTPUTS; ++image) {
        for (TuU32 lane = 0; lane < U23_WORDS; ++lane)
            output[lane] = sentinel(card, slot, round, image, lane);
        if (copy(context, bo[2U + image], output,
                 TU_BO_COPY_H2D) != TU_UAPI_OK)
            return -1;
    }
    return 0;
}

static int check_prefix(TuU64 context, const TuU64 bo[U23_BUFFERS],
                        TuU32 card, TuU32 slot, TuU32 round,
                        TuS64 terminal)
{
    int saw_sentinel = 0;

    for (TuU32 image = 0; image < U23_OUTPUTS; ++image) {
        int completed = 1, untouched = 1;

        if (copy(context, bo[2U + image], output,
                 TU_BO_COPY_D2H) != TU_UAPI_OK)
            return -1;
        for (TuU32 lane = 0; lane < U23_WORDS; ++lane) {
            if (output[lane] != input_a[lane] + input_b[lane])
                completed = 0;
            if (output[lane] != sentinel(card, slot, round, image, lane))
                untouched = 0;
        }
        if (!completed && !untouched)
            return -1;
        if (saw_sentinel && completed)
            return -1; /* No hole after the first cancelled Job. */
        if (untouched)
            saw_sentinel = 1;
    }
    return (terminal == TU_UAPI_CANCELLED && saw_sentinel) ||
           (terminal == TU_UAPI_OK && !saw_sentinel) ? 0 : -1;
}

static int cancel_round(TuU64 context, TuU64 function,
                        const TuU64 bo[U23_BUFFERS],
                        const TuU64 va[U23_BUFFERS],
                        TuU32 card, TuU32 slot, TuU32 round)
{
    if (fill_inputs(context, bo, card, slot, round))
        return -1;
    for (TuU32 attempt = 0; attempt < U23_ATTEMPTS; ++attempt) {
        TuU64 stream = 0;
        TuS64 terminal;

        if (fill_sentinels(context, bo, card, slot, round) ||
            stream_create(context, &stream) != TU_UAPI_OK || !stream)
            return -1;
        for (TuU32 image = 0; image < U23_OUTPUTS; ++image) {
            params[image][0] = (TuU32)va[0];
            params[image][1] = (TuU32)va[1];
            params[image][2] = (TuU32)va[2U + image];
            if (enqueue(context, stream, function, params[image]) !=
                TU_UAPI_OK)
                return -1;
        }
        if (stream_op(TU_UAPI_STREAM_CANCEL_QUEUED, stream) != TU_UAPI_OK ||
            stream_op(TU_UAPI_STREAM_CANCEL_QUEUED, stream) != TU_UAPI_OK ||
            enqueue(context, stream, function, params[0]) != TU_UAPI_BUSY)
            return -1; /* Closing is sticky, never silently reopened. */
        terminal = stream_op(TU_UAPI_STREAM_SYNC, stream);
        if (terminal != TU_UAPI_OK && terminal != TU_UAPI_CANCELLED)
            return -1;
        if (stream_op(TU_UAPI_STREAM_QUERY, stream) != terminal ||
            check_prefix(context, bo, card, slot, round, terminal) ||
            stream_op(TU_UAPI_STREAM_DESTROY, stream) != TU_UAPI_OK)
            return -1;
        if (terminal == TU_UAPI_CANCELLED)
            return 0; /* A real cancelled suffix, not merely a close call. */
    }
    return -1; /* No observed cancellation in sixteen real attempts. */
}

static int leave_exit_pending(TuU64 context, TuU64 function,
                              const TuU64 va[U23_BUFFERS])
{
    TuEventCreate event = {0};
    TuEventStreamOp edge = {0};
    TuU64 producer = 0, consumer = 0;

    if (stream_create(context, &producer) != TU_UAPI_OK ||
        stream_create(context, &consumer) != TU_UAPI_OK ||
        !producer || !consumer)
        return -1;
    for (TuU32 image = 0; image < U23_OUTPUTS; ++image) {
        params[image][0] = (TuU32)va[0];
        params[image][1] = (TuU32)va[1];
        params[image][2] = (TuU32)va[2U + image];
        if (enqueue(context, producer, function, params[image]) != TU_UAPI_OK)
            return -1;
    }
    header(&event.header, sizeof(event));
    event.context = context;
    if (tu_gpu_request(TU_UAPI_EVENT_CREATE, &event,
                       sizeof(event)) != TU_UAPI_OK || !event.event)
        return -1;
    header(&edge.header, sizeof(edge));
    edge.event = event.event;
    edge.stream = producer;
    if (tu_gpu_request(TU_UAPI_EVENT_RECORD, &edge,
                       sizeof(edge)) != TU_UAPI_OK)
        return -1;
    edge.stream = consumer;
    if (tu_gpu_request(TU_UAPI_STREAM_WAIT_EVENT, &edge,
                       sizeof(edge)) != TU_UAPI_OK ||
        enqueue(context, consumer, function, params[0]) != TU_UAPI_OK)
        return -1;
    /* The real Task EXIT path cancels queued Jobs and a nonempty WAIT. */
    return 0;
}

static int one_card(TuU32 card, TuU32 slot, int last)
{
    TuContextCreate create = {0};
    TuContextDestroy destroy = {0};
    TuU64 bo[U23_BUFFERS] = {0}, va[U23_BUFFERS] = {0};
    TuU64 module = 0, function = 0;
    TuModuleUnload unload = {0};

    header(&create.header, sizeof(create));
    create.device = card;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &create,
                       sizeof(create)) != TU_UAPI_OK)
        return 1;
    for (TuU32 index = 0; index < U23_BUFFERS; ++index)
        if (mapped_buffer(create.handle, index, &bo[index], &va[index]))
            return 2;
    if (load(create.handle, &module, &function) != TU_UAPI_OK ||
        !module || !function ||
        tu_gpu_request(TU_UAPI_STREAM_CANCEL_QUEUED,
                       (void *)&readonly_stale_cancel,
                       sizeof(readonly_stale_cancel)) != TU_UAPI_STALE ||
        stream_op(TU_UAPI_STREAM_CANCEL_QUEUED, ~0ULL) != TU_UAPI_STALE ||
        tu_user_yield() != TU_UAPI_OK)
        return 3;
    for (TuU32 round = 0; round < 2U; ++round)
        if (cancel_round(create.handle, function, bo, va,
                         card, slot, round))
            return 4;
    if (last)
        return leave_exit_pending(create.handle, function, va) ? 8 : 0;
    header(&unload.header, sizeof(unload));
    unload.module = module;
    if (external_request(TU_UAPI_MODULE_UNLOAD, &unload,
                         sizeof(unload)) != TU_UAPI_OK)
        return 5;
    for (TuU32 index = 0; index < U23_BUFFERS; ++index) {
        TuVmUnmap unmap = {0};
        TuVaRelease release = {0};
        TuBoDestroy bo_destroy = {0};

        header(&unmap.header, sizeof(unmap));
        unmap.context = create.handle;
        unmap.address = va[index];
        unmap.bytes = U23_PAGE;
        header(&release.header, sizeof(release));
        release.context = create.handle;
        release.address = va[index];
        release.bytes = U23_PAGE;
        header(&bo_destroy.header, sizeof(bo_destroy));
        bo_destroy.context = create.handle;
        bo_destroy.handle = bo[index];
        if (external_request(TU_UAPI_VM_UNMAP, &unmap,
                             sizeof(unmap)) != TU_UAPI_OK ||
            tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                           sizeof(release)) != TU_UAPI_OK ||
            tu_gpu_request(TU_UAPI_BO_DESTROY, &bo_destroy,
                           sizeof(bo_destroy)) != TU_UAPI_OK)
            return 6;
    }
    header(&destroy.header, sizeof(destroy));
    destroy.handle = create.handle;
    return external_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                            sizeof(destroy)) == TU_UAPI_OK ? 0 : 7;
}

int main(int slot)
{
    TuDeviceQuery query = {0};

    header(&query.header, sizeof(query));
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U))
        return 1;
    for (TuU32 card = 0; card < query.count; ++card) {
        int status = one_card(card, (TuU32)slot, card + 1U == query.count);

        if (status)
            return 10 + status;
    }
    return 0;
}

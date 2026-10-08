#include "tu_userlib.h"
#include "tu_device_abi.h"

#define PAGE64K 65536ULL
#define WORDS 32U
#define BUFFERS 5U

extern const unsigned char tu_user_gpu_stream_add_start[];
extern const unsigned char tu_user_gpu_stream_add_end[];

static TuU32 input_a[WORDS], input_b[WORDS], output[WORDS];
static TuU32 parameters[3][3];
static const TuEventCreate readonly_event_create = {
    .header = {.version = TU_UAPI_VERSION, .size = sizeof(TuEventCreate)}
};

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

/* Another Task may own this card's one physical ring until its Job retires. */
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
    request.bytes = WORDS * sizeof(TuU32);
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
    create.bytes = PAGE64K;
    if (external_request(TU_UAPI_BO_CREATE, &create,
                         sizeof(create)) != TU_UAPI_OK)
        return -1;
    *bo = create.handle;
    header(&reserve.header, sizeof(reserve));
    reserve.context = context;
    reserve.address = 0x40000ULL + (TuU64)index * PAGE64K;
    reserve.bytes = PAGE64K;
    if (tu_gpu_request(TU_UAPI_VA_RESERVE, &reserve,
                       sizeof(reserve)) != TU_UAPI_OK)
        return -1;
    *va = reserve.address;
    header(&map.header, sizeof(map));
    map.context = context;
    map.address = *va;
    map.bo_handle = *bo;
    map.bytes = PAGE64K;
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
    request.param_bytes = sizeof(parameters[0]);
    status = external_request(TU_UAPI_MODULE_LOAD, &request,
                              sizeof(request));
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
                     TuU32 params[3])
{
    TuLaunchAsync request = {0};

    header(&request.header, sizeof(request));
    request.context = context;
    request.stream = stream;
    request.function = function;
    request.params_uva = (TuU64)params;
    request.param_bytes = sizeof(parameters[0]);
    request.grid = 1U;
    request.block = WORDS;
    return tu_gpu_request(TU_UAPI_LAUNCH_ASYNC, &request, sizeof(request));
}

static TuS64 event_create(TuU64 context, TuU64 *event)
{
    TuEventCreate request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.context = context;
    status = tu_gpu_request(TU_UAPI_EVENT_CREATE, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *event = request.event;
    return status;
}

static TuS64 event_op(TuU32 operation, TuU64 event)
{
    TuEventHandle request = {0};

    header(&request.header, sizeof(request));
    request.event = event;
    return tu_gpu_request(operation, &request, sizeof(request));
}

static TuS64 event_stream_op(TuU32 operation, TuU64 event, TuU64 stream)
{
    TuEventStreamOp request = {0};

    header(&request.header, sizeof(request));
    request.event = event;
    request.stream = stream;
    return tu_gpu_request(operation, &request, sizeof(request));
}

static int event_negatives(TuU64 context)
{
    TuEventCreate bad = {0};
    TuEventHandle stale = {0};

    if (tu_gpu_request(TU_UAPI_EVENT_CREATE,
                       (void *)&readonly_event_create,
                       sizeof(readonly_event_create)) != TU_UAPI_FAULT)
        return -1; /* A real ELF read-only page must fail W preflight. */
    header(&bad.header, sizeof(bad));
    bad.context = context;
    bad.flags = 1U;
    if (tu_gpu_request(TU_UAPI_EVENT_CREATE, &bad,
                       sizeof(bad)) != TU_UAPI_INVALID ||
        bad.event != 0)
        return -1;
    header(&stale.header, sizeof(stale));
    stale.event = ~0ULL;
    return tu_gpu_request(TU_UAPI_EVENT_QUERY, &stale,
                          sizeof(stale)) == TU_UAPI_STALE ? 0 : -1;
}

static int event_context_negative(TuU64 context, TuU32 card)
{
    TuContextCreate other = {0};
    TuContextDestroy destroy = {0};
    TuU64 stream = 0, event = 0;

    header(&other.header, sizeof(other));
    other.device = card;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &other,
                       sizeof(other)) != TU_UAPI_OK ||
        !other.handle ||
        stream_create(other.handle, &stream) != TU_UAPI_OK ||
        !stream || event_create(context, &event) != TU_UAPI_OK ||
        !event ||
        event_stream_op(TU_UAPI_EVENT_RECORD, event,
                        stream) != TU_UAPI_STALE ||
        event_stream_op(TU_UAPI_STREAM_WAIT_EVENT, event,
                        stream) != TU_UAPI_STALE ||
        event_op(TU_UAPI_EVENT_DESTROY, event) != TU_UAPI_OK ||
        stream_op(TU_UAPI_STREAM_DESTROY, stream) != TU_UAPI_OK)
        return -1;
    header(&destroy.header, sizeof(destroy));
    destroy.handle = other.handle;
    return external_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                            sizeof(destroy)) == TU_UAPI_OK ? 0 : -1;
}

static int one_card(TuU32 card, TuU32 slot)
{
    TuContextCreate create = {0};
    TuContextDestroy destroy = {0};
    TuU64 bo[BUFFERS] = {0}, va[BUFFERS] = {0};
    TuU64 module = 0, function = 0, streams[2] = {0};

    header(&create.header, sizeof(create));
    create.device = card;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &create,
                       sizeof(create)) != TU_UAPI_OK)
        return 1;
    for (TuU32 index = 0; index < BUFFERS; ++index)
        if (mapped_buffer(create.handle, index, &bo[index], &va[index]))
            return 2;
    if (load(create.handle, &module, &function) != TU_UAPI_OK ||
        !module || !function ||
        stream_create(create.handle, &streams[0]) != TU_UAPI_OK ||
        stream_create(create.handle, &streams[1]) != TU_UAPI_OK ||
        !streams[0] || !streams[1] || streams[0] == streams[1] ||
        event_negatives(create.handle) ||
        event_context_negative(create.handle, card) ||
        tu_user_yield() != TU_UAPI_OK)
        return 3;
    for (TuU32 round = 0; round < 2U; ++round) {
        TuU64 event_e = 0, event_f = 0, replacement = 0;

        for (TuU32 lane = 0; lane < WORDS; ++lane) {
            input_a[lane] = 2000U * card + 251U * slot +
                            43U * round + 3U * lane;
            input_b[lane] = 19U * card + 17U * slot +
                            13U * round + 5U * lane;
        }
        if (copy(create.handle, bo[0], input_a, TU_BO_COPY_H2D) != TU_UAPI_OK ||
            copy(create.handle, bo[1], input_b, TU_BO_COPY_H2D) != TU_UAPI_OK ||
            (round == 0U && tu_user_yield() != TU_UAPI_OK))
            return 4;
        if (event_create(create.handle, &event_e) != TU_UAPI_OK ||
            event_create(create.handle, &event_f) != TU_UAPI_OK ||
            !event_e || !event_f || event_e == event_f ||
            event_op(TU_UAPI_EVENT_QUERY, event_f) != TU_UAPI_OK)
            return 5; /* An unrecorded Event is the empty prefix. */
        parameters[0][0] = (TuU32)va[0];
        parameters[0][1] = (TuU32)va[1];
        parameters[0][2] = (TuU32)va[2];
        parameters[1][0] = (TuU32)va[2];
        parameters[1][1] = (TuU32)va[1];
        parameters[1][2] = (TuU32)va[3];
        parameters[2][0] = (TuU32)va[3];
        parameters[2][1] = (TuU32)va[1];
        parameters[2][2] = (TuU32)va[4];
        if (enqueue(create.handle, streams[0], function,
                    parameters[0]) != TU_UAPI_OK ||
            event_stream_op(TU_UAPI_EVENT_RECORD, event_e,
                            streams[0]) != TU_UAPI_OK ||
            event_stream_op(TU_UAPI_STREAM_WAIT_EVENT, event_e,
                            streams[1]) != TU_UAPI_OK ||
            enqueue(create.handle, streams[1], function,
                    parameters[1]) != TU_UAPI_OK ||
            event_stream_op(TU_UAPI_EVENT_RECORD, event_f,
                            streams[1]) != TU_UAPI_OK ||
            event_stream_op(TU_UAPI_STREAM_WAIT_EVENT, event_f,
                            streams[0]) != TU_UAPI_OK ||
            enqueue(create.handle, streams[0], function,
                    parameters[2]) != TU_UAPI_OK ||
            event_stream_op(TU_UAPI_EVENT_RECORD, event_e,
                            streams[0]) != TU_UAPI_OK)
            return 6;
        for (TuU32 image = 0; image < 3U; ++image)
            for (TuU32 field = 0; field < 3U; ++field)
                parameters[image][field] = 0xdead0000U + image * 3U + field;
        if (event_op(TU_UAPI_EVENT_DESTROY, event_e) != TU_UAPI_OK ||
            event_op(TU_UAPI_EVENT_QUERY, event_e) != TU_UAPI_STALE ||
            event_create(create.handle, &replacement) != TU_UAPI_OK ||
            !replacement || replacement == event_e ||
            event_op(TU_UAPI_EVENT_DESTROY, replacement) != TU_UAPI_OK)
            return 7; /* The already accepted C Wait still owns E_old. */
        if (event_op(TU_UAPI_EVENT_SYNC, event_f) != TU_UAPI_OK ||
            stream_op(TU_UAPI_STREAM_SYNC, streams[0]) != TU_UAPI_OK ||
            stream_op(TU_UAPI_STREAM_SYNC, streams[1]) != TU_UAPI_OK ||
            event_op(TU_UAPI_EVENT_QUERY, event_f) != TU_UAPI_OK)
            return 8;
        for (TuU32 image = 2U; image < BUFFERS; ++image) {
            TuU32 multiplier = image - 1U;

            if (copy(create.handle, bo[image], output,
                     TU_BO_COPY_D2H) != TU_UAPI_OK)
                return 9;
            for (TuU32 lane = 0; lane < WORDS; ++lane)
                if (output[lane] != input_a[lane] +
                                     multiplier * input_b[lane])
                    return 10;
        }
        if (event_op(TU_UAPI_EVENT_DESTROY, event_f) != TU_UAPI_OK)
            return 11;
    }
    if (stream_op(TU_UAPI_STREAM_DESTROY, streams[0]) != TU_UAPI_OK ||
        stream_op(TU_UAPI_STREAM_DESTROY, streams[1]) != TU_UAPI_OK)
        return 12;
    TuModuleUnload unload = {0};

    header(&unload.header, sizeof(unload));
    unload.module = module;
    if (external_request(TU_UAPI_MODULE_UNLOAD, &unload,
                         sizeof(unload)) != TU_UAPI_OK)
        return 13;
    for (TuU32 index = 0; index < BUFFERS; ++index) {
        TuVmUnmap unmap = {0};
        TuVaRelease release = {0};
        TuBoDestroy bo_destroy = {0};

        header(&unmap.header, sizeof(unmap));
        unmap.context = create.handle;
        unmap.address = va[index];
        unmap.bytes = PAGE64K;
        header(&release.header, sizeof(release));
        release.context = create.handle;
        release.address = va[index];
        release.bytes = PAGE64K;
        header(&bo_destroy.header, sizeof(bo_destroy));
        bo_destroy.context = create.handle;
        bo_destroy.handle = bo[index];
        if (external_request(TU_UAPI_VM_UNMAP, &unmap,
                             sizeof(unmap)) != TU_UAPI_OK ||
            tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                           sizeof(release)) != TU_UAPI_OK ||
            tu_gpu_request(TU_UAPI_BO_DESTROY, &bo_destroy,
                           sizeof(bo_destroy)) != TU_UAPI_OK)
            return 14;
    }
    header(&destroy.header, sizeof(destroy));
    destroy.handle = create.handle;
    return external_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                            sizeof(destroy)) == TU_UAPI_OK ? 0 : 15;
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
        int status = one_card(card, (TuU32)slot);
        if (status)
            return 10 + status;
    }
    return 0;
}

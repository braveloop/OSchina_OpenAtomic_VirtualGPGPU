#include "tu_userlib.h"
#include "tu_device_abi.h"

#define U30_BLOCK 65536U
#define U30_WORDS 32U
#define U30_BYTES (U30_WORDS * sizeof(TuU32))

typedef struct PoolBlock {
    TuU64 block;
    TuU64 bo;
    TuU64 bo_offset;
    TuU64 gpu_va;
} PoolBlock;

extern const unsigned char tu_user_gpu_stream_add_start[];
extern const unsigned char tu_user_gpu_stream_add_end[];

_Alignas(4096) static unsigned char seed[U30_BLOCK];
_Alignas(4096) static unsigned char readback[U30_BLOCK];
_Alignas(4096) static TuU32 input[U30_WORDS];
_Alignas(4096) static TuU32 output[U30_WORDS];
static TuU32 parameters[3];

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 request(TuU32 operation, void *argument, TuU32 bytes)
{
    for (TuU32 attempt = 0; attempt < 8192U; ++attempt) {
        TuS64 status = tu_gpu_request(operation, argument, bytes);

        if (status != TU_UAPI_BUSY)
            return status;
        if (tu_user_yield() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_TIMEOUT;
}

static TuS64 pool_create(TuU64 context, TuU64 *pool)
{
    TuPoolCreate value = {0};
    TuS64 status;

    header(&value.header, sizeof(value));
    value.context = context;
    value.capacity_bytes = 4U * U30_BLOCK;
    status = request(TU_UAPI_POOL_CREATE, &value, sizeof(value));
    if (status == TU_UAPI_OK)
        *pool = value.pool;
    return status;
}

static TuS64 pool_alloc(TuU64 pool, PoolBlock *block)
{
    TuPoolAlloc value = {0};
    TuS64 status;

    header(&value.header, sizeof(value));
    value.pool = pool;
    value.bytes = U30_BLOCK;
    status = request(TU_UAPI_POOL_ALLOC, &value, sizeof(value));
    if (status == TU_UAPI_OK)
        *block = (PoolBlock){value.block, value.bo, value.bo_offset,
                             value.gpu_va};
    return status;
}

static TuS64 pool_free(TuU64 pool, TuU64 block)
{
    TuPoolFree value = {0};

    header(&value.header, sizeof(value));
    value.pool = pool;
    value.block = block;
    return request(TU_UAPI_POOL_FREE, &value, sizeof(value));
}

static TuS64 pool_free_async(TuU64 context, TuU64 stream,
                             TuU64 pool, TuU64 block)
{
    TuPoolFreeAsync value = {0};

    header(&value.header, sizeof(value));
    value.context = context;
    value.stream = stream;
    value.pool = pool;
    value.block = block;
    return request(TU_UAPI_POOL_FREE_ASYNC, &value, sizeof(value));
}

static TuS64 event_call(TuU32 operation, TuU64 event, TuU64 stream)
{
    TuEventStreamOp value = {0};

    header(&value.header, sizeof(value));
    value.event = event;
    value.stream = stream;
    return request(operation, &value, sizeof(value));
}

static TuS64 pool_destroy(TuU64 pool)
{
    TuPoolDestroy value = {0};

    header(&value.header, sizeof(value));
    value.pool = pool;
    return request(TU_UAPI_POOL_DESTROY, &value, sizeof(value));
}

static TuS64 bo_copy(TuU64 context, const PoolBlock *block,
                     void *host, TuU32 bytes, TuU32 direction)
{
    TuBoCopy copy = {0};

    header(&copy.header, sizeof(copy));
    copy.context = context;
    copy.handle = block->bo;
    copy.offset = block->bo_offset;
    copy.user_va = (TuU64)host;
    copy.bytes = bytes;
    copy.direction = direction;
    return request(TU_UAPI_BO_COPY, &copy, sizeof(copy));
}

static TuS64 pin(void *host, TuU32 access, TuU64 *handle)
{
    TuHostRegister value = {0};
    TuS64 status;

    header(&value.header, sizeof(value));
    value.user_va = (TuU64)host;
    value.bytes = U30_BYTES;
    value.access = access;
    status = request(TU_UAPI_HOST_REGISTER, &value, sizeof(value));
    if (status == TU_UAPI_OK)
        *handle = value.pin;
    return status;
}

static TuS64 unpin(TuU64 handle)
{
    TuHostUnregister value = {0};

    header(&value.header, sizeof(value));
    value.pin = handle;
    return request(TU_UAPI_HOST_UNREGISTER, &value, sizeof(value));
}

static TuS64 stream_call(TuU32 operation, TuU64 stream)
{
    TuStreamHandle value = {0};

    header(&value.header, sizeof(value));
    value.stream = stream;
    return request(operation, &value, sizeof(value));
}

static TuS64 load_kernel(TuU64 context, TuU64 *module, TuU64 *function)
{
    TuModuleLoad load = {0};
    TuFunctionGet get = {0};
    TuS64 status;

    header(&load.header, sizeof(load));
    load.context = context;
    load.image_uva = (TuU64)tu_user_gpu_stream_add_start;
    load.image_bytes = (TuU32)((TuU64)tu_user_gpu_stream_add_end -
                                (TuU64)tu_user_gpu_stream_add_start);
    load.param_bytes = sizeof(parameters);
    status = request(TU_UAPI_MODULE_LOAD, &load, sizeof(load));
    if (status != TU_UAPI_OK)
        return status;
    *module = load.module;
    header(&get.header, sizeof(get));
    get.module = *module;
    get.name[0] = 'm'; get.name[1] = 'a';
    get.name[2] = 'i'; get.name[3] = 'n';
    status = request(TU_UAPI_FUNCTION_GET, &get, sizeof(get));
    if (status == TU_UAPI_OK)
        *function = get.function;
    return status;
}

static TuS64 copy_host(TuU64 context, TuU64 stream, TuU64 pin_handle,
                       const PoolBlock *block, TuU32 direction)
{
    TuCopyAsync copy = {0};

    header(&copy.header, sizeof(copy));
    copy.context = context;
    copy.stream = stream;
    copy.pin = pin_handle;
    copy.bo = block->bo;
    copy.bo_offset = block->bo_offset;
    copy.bytes = U30_BYTES;
    copy.direction = direction;
    return request(TU_UAPI_COPY_ASYNC, &copy, sizeof(copy));
}

static TuS64 copy_d2d(TuU64 context, TuU64 stream,
                      const PoolBlock *source, const PoolBlock *target)
{
    TuCopyD2DAsync copy = {0};

    header(&copy.header, sizeof(copy));
    copy.context = context;
    copy.stream = stream;
    copy.src_va = source->gpu_va;
    copy.dst_va = target->gpu_va;
    copy.bytes = U30_BYTES;
    return request(TU_UAPI_COPY_D2D_ASYNC, &copy, sizeof(copy));
}

static TuU32 word(TuU32 card, TuU32 slot, TuU32 round, TuU32 lane)
{
    return 2800U + card * 1009U + slot * 107U + round * 37U + lane * 3U;
}

static int seed_block(TuU64 context, const PoolBlock *block,
                      TuU32 card, TuU32 slot, TuU32 round, TuU32 index)
{
    for (TuU32 byte = 0; byte < U30_BLOCK; ++byte)
        seed[byte] = (unsigned char)(0x28U + card * 13U + slot * 17U +
                                     round * 23U + index * 29U + byte);
    return bo_copy(context, block, seed, U30_BLOCK, TU_BO_COPY_H2D) ==
           TU_UAPI_OK ? 0 : -1;
}

static int check_block(TuU64 context, const PoolBlock *block,
                       TuU32 card, TuU32 slot, TuU32 round, TuU32 index)
{
    if (bo_copy(context, block, readback, U30_BLOCK,
                TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 byte = 0; byte < U30_BLOCK; ++byte)
        if (readback[byte] != (unsigned char)(0x28U + card * 13U +
            slot * 17U + round * 23U + index * 29U + byte))
            return -1;
    return 0;
}

static int check_work_block(TuU64 context, const PoolBlock *block,
                            TuU32 card, TuU32 slot, TuU32 round,
                            TuU32 index)
{
    if (bo_copy(context, block, readback, U30_BLOCK,
                TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 byte = 0; byte < U30_BLOCK; ++byte) {
        unsigned char expected = (unsigned char)(0x28U + card * 13U +
            slot * 17U + round * 23U + index * 29U + byte);

        if (byte < U30_BYTES) {
            TuU32 value = word(card, slot, round, byte / sizeof(TuU32));

            if (index == 2U)
                value *= 2U;
            expected = (unsigned char)(value >> (8U *
                       (byte & (sizeof(TuU32) - 1U))));
        }
        if (readback[byte] != expected)
            return -1;
    }
    return 0;
}

static int kernel_round(TuU32 card, TuU32 slot, TuU32 round,
                        TuU64 context, TuU64 stream, TuU64 function,
                        const PoolBlock *source, const PoolBlock *target,
                        const PoolBlock *result, TuU64 input_pin,
                        TuU64 output_pin)
{
    TuLaunchAsync launch = {0};

    for (TuU32 lane = 0; lane < U30_WORDS; ++lane) {
        input[lane] = word(card, slot, round, lane);
        output[lane] = 0xeeeeeeeeU;
    }
    parameters[0] = (TuU32)target->gpu_va;
    parameters[1] = (TuU32)target->gpu_va;
    parameters[2] = (TuU32)result->gpu_va;
    header(&launch.header, sizeof(launch));
    launch.context = context;
    launch.stream = stream;
    launch.function = function;
    launch.params_uva = (TuU64)parameters;
    launch.param_bytes = sizeof(parameters);
    launch.grid = 1U;
    launch.block = 32U;
    if (copy_host(context, stream, input_pin, source,
                  TU_BO_COPY_H2D) != TU_UAPI_OK ||
        copy_d2d(context, stream, source, target) != TU_UAPI_OK ||
        request(TU_UAPI_LAUNCH_ASYNC, &launch,
                sizeof(launch)) != TU_UAPI_OK ||
        copy_host(context, stream, output_pin, result,
                  TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    return 0;
}

static int one_card(TuU32 card, TuU32 slot, int keep_live)
{
    TuContextCreate create = {0};
    TuContextDestroy destroy = {0};
    TuStreamCreate stream_create = {0};
    TuStreamCreate free_create = {0};
    TuEventCreate event_create = {0};
    TuEventHandle event_destroy = {0};
    TuModuleUnload unload = {0};
    PoolBlock block[2][3];
    PoolBlock previous;
    TuU64 context, stream, free_stream, event, pool[2] = {0};
    TuU64 input_pin = 0, output_pin = 0, module = 0, function = 0;

    header(&create.header, sizeof(create));
    create.device = card;
    if (request(TU_UAPI_CONTEXT_CREATE, &create,
                sizeof(create)) != TU_UAPI_OK)
        return 1;
    context = create.handle;
    if (pool_create(context, &pool[0]) != TU_UAPI_OK ||
        pool_create(context, &pool[1]) != TU_UAPI_OK)
        return 2;
    for (TuU32 group = 0; group < 2U; ++group)
        for (TuU32 index = 0; index < 3U; ++index)
            if (pool_alloc(pool[group], &block[group][index]) != TU_UAPI_OK ||
                (block[group][index].bo_offset & (U30_BLOCK - 1U)) ||
                (block[group][index].gpu_va & (U30_BLOCK - 1U)))
                return 3;
    header(&stream_create.header, sizeof(stream_create));
    stream_create.context = context;
    if (request(TU_UAPI_STREAM_CREATE, &stream_create,
                sizeof(stream_create)) != TU_UAPI_OK)
        return 4;
    stream = stream_create.stream;
    header(&free_create.header, sizeof(free_create));
    free_create.context = context;
    if (request(TU_UAPI_STREAM_CREATE, &free_create,
                sizeof(free_create)) != TU_UAPI_OK)
        return 20;
    free_stream = free_create.stream;
    header(&event_create.header, sizeof(event_create));
    event_create.context = context;
    if (request(TU_UAPI_EVENT_CREATE, &event_create,
                sizeof(event_create)) != TU_UAPI_OK)
        return 21;
    event = event_create.event;
    if (pin(input, TU_HOST_ACCESS_READ, &input_pin) != TU_UAPI_OK ||
        pin(output, TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
            &output_pin) != TU_UAPI_OK ||
        load_kernel(context, &module, &function) != TU_UAPI_OK)
        return 5;
    if (card == 0U && tu_user_yield() != TU_UAPI_OK)
        return 6;
    for (TuU32 index = 0; index < 3U; ++index)
        if (seed_block(context, &block[1][index], card, slot, 0U,
                       index + 3U))
            return 7;
    for (TuU32 round = 0; round < 2U; ++round) {
        for (TuU32 index = 0; index < 3U; ++index)
            if (seed_block(context, &block[0][index], card, slot,
                           round, index))
                return 8;
        if (kernel_round(card, slot, round, context, stream, function,
                         &block[0][0], &block[0][1], &block[0][2],
                         input_pin, output_pin))
            return 9;
        if (round == 0U) {
            previous = block[1][1];
            if (event_call(TU_UAPI_EVENT_RECORD, event, stream) != TU_UAPI_OK ||
                event_call(TU_UAPI_STREAM_WAIT_EVENT, event,
                           free_stream) != TU_UAPI_OK ||
                pool_free_async(context, free_stream, pool[1],
                                previous.block) != TU_UAPI_OK ||
                stream_call(TU_UAPI_STREAM_SYNC,
                            free_stream) != TU_UAPI_OK)
                return 11;
        }
        if (stream_call(TU_UAPI_STREAM_SYNC, stream) != TU_UAPI_OK)
            return 24;
        for (TuU32 lane = 0; lane < U30_WORDS; ++lane)
            if (output[lane] != 2U * word(card, slot, round, lane))
                return 25;
        for (TuU32 index = 0; index < 3U; ++index)
            if (check_work_block(context, &block[0][index], card, slot,
                                 round, index))
                return 16;
        for (TuU32 index = 0; index < 3U; ++index) {
            if (round == 0U && index == 1U)
                continue;
            if (check_block(context, &block[1][index], card, slot,
                            index == 1U && round == 1U ? 1U : 0U,
                            index + 3U))
                return 10;
        }
        if (round == 0U) {
            if (pool_alloc(pool[1], &block[1][1]) != TU_UAPI_OK ||
                block[1][1].bo != previous.bo ||
                block[1][1].bo_offset != previous.bo_offset ||
                block[1][1].gpu_va != previous.gpu_va ||
                block[1][1].block == previous.block ||
                pool_free(pool[1], previous.block) != TU_UAPI_STALE ||
                seed_block(context, &block[1][1], card, slot, 1U, 4U))
                return 11;
        }
    }
    if (unpin(input_pin) != TU_UAPI_OK ||
        unpin(output_pin) != TU_UAPI_OK)
        return 12;
    header(&unload.header, sizeof(unload));
    unload.module = module;
    if (request(TU_UAPI_MODULE_UNLOAD, &unload,
                sizeof(unload)) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_DESTROY, stream) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_DESTROY, free_stream) != TU_UAPI_OK)
        return 13;
    header(&event_destroy.header, sizeof(event_destroy));
    event_destroy.event = event;
    if (request(TU_UAPI_EVENT_DESTROY, &event_destroy,
                sizeof(event_destroy)) != TU_UAPI_OK)
        return 22;
    for (TuU32 index = 0; index < 3U; ++index)
        if (pool_free(pool[0], block[0][index].block) != TU_UAPI_OK)
            return 14;
    if (pool_destroy(pool[0]) != TU_UAPI_OK)
        return 15;
    if (!keep_live) {
        for (TuU32 index = 0; index < 3U; ++index)
            if (pool_free(pool[1], block[1][index].block) != TU_UAPI_OK)
                return 17;
        if (pool_destroy(pool[1]) != TU_UAPI_OK)
            return 18;
        header(&destroy.header, sizeof(destroy));
        destroy.handle = context;
        if (request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                    sizeof(destroy)) != TU_UAPI_OK)
            return 19;
    } else {
        TuStreamCreate exit_create = {0};
        TuHostRegister exit_pin = {0};
        TuCopyAsync copy = {0};
        TuPoolFreeAsync free_op = {0};

        for (TuU32 byte = 0; byte < U30_BLOCK; ++byte)
            seed[byte] = (unsigned char)(0x28U + card * 7U +
                                          slot * 19U + byte);
        header(&exit_create.header, sizeof(exit_create));
        exit_create.context = context;
        if (tu_gpu_request(TU_UAPI_STREAM_CREATE, &exit_create,
                           sizeof(exit_create)) != TU_UAPI_OK)
            return 23;
        header(&exit_pin.header, sizeof(exit_pin));
        exit_pin.user_va = (TuU64)seed;
        exit_pin.bytes = U30_BLOCK;
        exit_pin.access = TU_HOST_ACCESS_READ;
        if (tu_gpu_request(TU_UAPI_HOST_REGISTER, &exit_pin,
                           sizeof(exit_pin)) != TU_UAPI_OK)
            return 26;
        header(&copy.header, sizeof(copy));
        copy.context = context;
        copy.stream = exit_create.stream;
        copy.pin = exit_pin.pin;
        copy.bo = block[1][0].bo;
        copy.bo_offset = block[1][0].bo_offset;
        copy.bytes = U30_BLOCK;
        copy.direction = TU_BO_COPY_H2D;
        if (tu_gpu_request(TU_UAPI_COPY_ASYNC, &copy,
                           sizeof(copy)) != TU_UAPI_OK)
            return 27;
        header(&free_op.header, sizeof(free_op));
        free_op.context = context;
        free_op.stream = exit_create.stream;
        free_op.pool = pool[1];
        free_op.block = block[1][0].block;
        if (tu_gpu_request(TU_UAPI_POOL_FREE_ASYNC, &free_op,
                           sizeof(free_op)) != TU_UAPI_OK)
            return 28;
    }
    /* Exit cancels any remaining queued Free, then drains started Copy. */
    return 0;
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
        int status = one_card(card, (TuU32)slot,
                              card + 1U == query.count);

        if (status)
            return 10 + status;
    }
    return 0;
}

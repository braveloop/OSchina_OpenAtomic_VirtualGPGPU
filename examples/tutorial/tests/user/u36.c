#include "tu_userlib.h"
#include "tu_device_abi.h"

#define U36_PAGE 65536U
#define U36_INPUT_BYTES (16U * U36_PAGE)
#define U36_RESULTS 512U
#define U36_RESULT_BYTES (U36_RESULTS * sizeof(TuU32))
#define U36_STRIPE_BYTES (4096U + 73U)
#define U36_HOST_OFFSET 53U
#define U36_D2D_SOURCE 53U
#define U36_D2D_TARGET 61U
#define U36_INPUT_VA 0x40000ULL
#define U36_OUTPUT_VA 0x200000ULL
#define U36_COPY_VA 0x220000ULL

extern const unsigned char tu_user_gpu_u36_reduce_start[];
extern const unsigned char tu_user_gpu_u36_reduce_end[];

_Alignas(4096) static unsigned char staging[U36_PAGE];
_Alignas(4096) static unsigned char readback[U36_PAGE];
static TuU32 parameters[2];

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

static TuS64 bo_copy(TuU64 context, TuU64 bo, TuU64 offset,
                     void *host, TuU64 bytes, TuU32 direction)
{
    TuBoCopy value = {0};

    header(&value.header, sizeof(value));
    value.context = context;
    value.handle = bo;
    value.offset = offset;
    value.user_va = (TuU64)host;
    value.bytes = bytes;
    value.direction = direction;
    return request(TU_UAPI_BO_COPY, &value, sizeof(value));
}

static TuS64 mapped_bo(TuU64 context, TuU64 address, TuU64 bytes,
                       TuU32 permissions, TuU64 *bo)
{
    TuBoCreate create = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};
    TuS64 status;

    header(&create.header, sizeof(create));
    create.context = context;
    create.bytes = bytes;
    status = request(TU_UAPI_BO_CREATE, &create, sizeof(create));
    if (status != TU_UAPI_OK)
        return status;
    *bo = create.handle;
    header(&reserve.header, sizeof(reserve));
    reserve.context = context;
    reserve.address = address;
    reserve.bytes = bytes;
    status = request(TU_UAPI_VA_RESERVE, &reserve, sizeof(reserve));
    if (status != TU_UAPI_OK || reserve.address != address)
        return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
    header(&map.header, sizeof(map));
    map.context = context;
    map.address = address;
    map.bo_handle = *bo;
    map.bytes = bytes;
    map.permissions = permissions;
    return request(TU_UAPI_VM_MAP, &map, sizeof(map));
}

static TuS64 release_bo(TuU64 context, TuU64 address, TuU64 bytes,
                        TuU64 bo)
{
    TuVmUnmap unmap = {0};
    TuVaRelease release = {0};
    TuBoDestroy destroy = {0};

    header(&unmap.header, sizeof(unmap));
    unmap.context = context;
    unmap.address = address;
    unmap.bytes = bytes;
    header(&release.header, sizeof(release));
    release.context = context;
    release.address = address;
    release.bytes = bytes;
    header(&destroy.header, sizeof(destroy));
    destroy.context = context;
    destroy.handle = bo;
    if (request(TU_UAPI_VM_UNMAP, &unmap, sizeof(unmap)) != TU_UAPI_OK ||
        request(TU_UAPI_VA_RELEASE, &release,
                sizeof(release)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return request(TU_UAPI_BO_DESTROY, &destroy, sizeof(destroy));
}

static TuS64 stream_call(TuU32 operation, TuU64 stream)
{
    TuStreamHandle value = {0};

    header(&value.header, sizeof(value));
    value.stream = stream;
    return request(operation, &value, sizeof(value));
}

static TuS64 event_call(TuU32 operation, TuU64 event, TuU64 stream)
{
    TuEventStreamOp value = {0};

    header(&value.header, sizeof(value));
    value.event = event;
    value.stream = stream;
    return request(operation, &value, sizeof(value));
}

static TuS64 pin(void *host, TuU32 access, TuU64 *handle)
{
    TuHostRegister value = {0};
    TuS64 status;

    header(&value.header, sizeof(value));
    value.user_va = (TuU64)host;
    value.bytes = U36_PAGE;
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

static TuS64 copy_host(TuU64 context, TuU64 stream, TuU64 pin_handle,
                       TuU64 bo, TuU64 bo_offset, TuU64 bytes,
                       TuU32 direction)
{
    TuCopyAsync value = {0};

    header(&value.header, sizeof(value));
    value.context = context;
    value.stream = stream;
    value.pin = pin_handle;
    value.bo = bo;
    value.bo_offset = bo_offset;
    value.bytes = bytes;
    value.direction = direction;
    return request(TU_UAPI_COPY_ASYNC, &value, sizeof(value));
}

static TuS64 copy_d2d(TuU64 context, TuU64 stream,
                      TuU64 source, TuU64 target, TuU64 bytes)
{
    TuCopyD2DAsync value = {0};

    header(&value.header, sizeof(value));
    value.context = context;
    value.stream = stream;
    value.src_va = source;
    value.dst_va = target;
    value.bytes = bytes;
    return request(TU_UAPI_COPY_D2D_ASYNC, &value, sizeof(value));
}

static TuU32 input_word(TuU32 card, TuU32 slot, TuU32 word)
{
    return 29U + card * 101U + slot * 37U + word * 3U;
}

static TuU32 expected_sum(TuU32 card, TuU32 slot, TuU32 lane)
{
    TuU32 base = 29U + card * 101U + slot * 37U;
    TuU32 first = lane * 512U;

    return 512U * (base + first * 3U) +
           3U * 511U * 512U / 2U;
}

static unsigned char input_byte(TuU32 card, TuU32 slot, TuU32 byte)
{
    TuU32 word = input_word(card, slot, byte / sizeof(TuU32));

    return (unsigned char)(word >> (8U * (byte & 3U)));
}

static unsigned char copy_byte(TuU32 card, TuU32 slot, TuU32 byte)
{
    return (unsigned char)(0x29U + card * 13U + slot * 19U +
                           byte * 7U + (byte >> 8));
}

static unsigned char stripe_byte(TuU32 card, TuU32 slot, TuU32 byte)
{
    return (unsigned char)(0x63U + card * 11U + slot * 17U +
                           byte * 5U + (byte >> 7));
}

static int initialize_input(TuU32 card, TuU32 slot,
                            TuU64 context, TuU64 bo)
{
    TuU32 *words = (TuU32 *)staging;

    for (TuU32 chunk = 0; chunk < 16U; ++chunk) {
        for (TuU32 i = 0; i < U36_PAGE / sizeof(TuU32); ++i)
            words[i] = input_word(card, slot,
                                  chunk * (U36_PAGE / sizeof(TuU32)) + i);
        if (bo_copy(context, bo, (TuU64)chunk * U36_PAGE,
                    staging, U36_PAGE, TU_BO_COPY_H2D) != TU_UAPI_OK)
            return -1;
    }
    return 0;
}

static void fill_output_guard(void)
{
    volatile unsigned char *bytes = staging;

    for (TuU32 byte = 0; byte < U36_PAGE; ++byte)
        bytes[byte] = 0xa7U;
}

static int verify_input(TuU32 card, TuU32 slot,
                        TuU64 context, TuU64 bo)
{
    for (TuU32 chunk = 0; chunk < 16U; ++chunk) {
        if (bo_copy(context, bo, (TuU64)chunk * U36_PAGE,
                    readback, U36_PAGE, TU_BO_COPY_D2H) != TU_UAPI_OK)
            return -1;
        for (TuU32 byte = 0; byte < U36_PAGE; ++byte)
            if (readback[byte] != input_byte(card, slot,
                                    chunk * U36_PAGE + byte))
                return -1;
    }
    return 0;
}

static int verify_output(TuU32 card, TuU32 slot,
                         TuU64 context, TuU64 bo)
{
    if (bo_copy(context, bo, 0U, readback,
                U36_PAGE, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 lane = 0; lane < U36_RESULTS; ++lane)
        if (((TuU32 *)readback)[lane] != expected_sum(card, slot, lane))
            return -1;
    for (TuU32 byte = U36_RESULT_BYTES; byte < U36_PAGE; ++byte)
        if (readback[byte] != 0xa7U)
            return -1;
    return 0;
}

static int verify_copy(TuU32 card, TuU32 slot,
                       TuU64 context, TuU64 bo, int stripe)
{
    if (bo_copy(context, bo, 0U, readback,
                U36_PAGE, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 byte = 0; byte < U36_PAGE; ++byte) {
        unsigned char expected = stripe && byte >= U36_HOST_OFFSET &&
            byte - U36_HOST_OFFSET < U36_STRIPE_BYTES ?
            stripe_byte(card, slot, byte - U36_HOST_OFFSET) :
            copy_byte(card, slot, byte);

        if (readback[byte] != expected)
            return -1;
    }
    return 0;
}

static int verify_copy_after_event(TuU32 card, TuU32 slot,
                                   TuU64 context, TuU64 bo)
{
    if (bo_copy(context, bo, 0U, readback,
                U36_PAGE, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 byte = 0; byte < U36_PAGE; ++byte) {
        unsigned char expected = copy_byte(card, slot, byte);

        if (byte < U36_RESULT_BYTES) {
            TuU32 sum = expected_sum(card, slot,
                                      byte / sizeof(TuU32));

            expected = (unsigned char)(sum >> (8U * (byte & 3U)));
        }
        if (readback[byte] != expected)
            return -1;
    }
    return 0;
}

static int verify_d2d(TuU32 card, TuU32 slot,
                      TuU64 context, TuU64 output_bo)
{
    if (bo_copy(context, output_bo, 0U, readback,
                U36_PAGE, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 byte = 0; byte < U36_PAGE; ++byte) {
        unsigned char expected;

        if (byte >= U36_D2D_TARGET &&
            byte - U36_D2D_TARGET < U36_STRIPE_BYTES)
            expected = input_byte(card, slot,
                                  U36_D2D_SOURCE + byte - U36_D2D_TARGET);
        else if (byte < U36_RESULT_BYTES) {
            TuU32 sum = expected_sum(card, slot, byte / sizeof(TuU32));

            expected = (unsigned char)(sum >> (8U * (byte & 3U)));
        } else
            expected = 0xa7U;
        if (readback[byte] != expected)
            return -1;
    }
    return 0;
}

static TuS64 load_kernel(TuU64 context, TuU64 *module, TuU64 *function)
{
    TuModuleLoad load = {0};
    TuFunctionGet get = {0};
    TuS64 status;

    header(&load.header, sizeof(load));
    load.context = context;
    load.image_uva = (TuU64)tu_user_gpu_u36_reduce_start;
    load.image_bytes = (TuU32)((TuU64)tu_user_gpu_u36_reduce_end -
                                (TuU64)tu_user_gpu_u36_reduce_start);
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

static int run_card(TuU32 card, TuU32 slot)
{
    TuContextCreate create = {0};
    TuContextDestroy destroy = {0};
    TuStreamCreate compute_create = {0}, copy_create = {0};
    TuEventCreate event_create = {0};
    TuEventHandle event_destroy = {0};
    TuLaunchAsync launch = {0};
    TuModuleUnload unload = {0};
    TuU64 context, input_bo = 0, output_bo = 0, copy_bo = 0;
    TuU64 compute_stream, copy_stream, module = 0, function = 0;
    TuU64 source_pin = 0, event = 0;

    header(&create.header, sizeof(create));
    create.device = card;
    if (request(TU_UAPI_CONTEXT_CREATE, &create,
                sizeof(create)) != TU_UAPI_OK)
        return 1;
    context = create.handle;
    if (mapped_bo(context, U36_INPUT_VA, U36_INPUT_BYTES,
                  TU_VM_ACCESS_R, &input_bo) != TU_UAPI_OK ||
        mapped_bo(context, U36_OUTPUT_VA, U36_PAGE,
                  TU_VM_ACCESS_R | TU_VM_ACCESS_W,
                  &output_bo) != TU_UAPI_OK ||
        mapped_bo(context, U36_COPY_VA, U36_PAGE,
                  TU_VM_ACCESS_R | TU_VM_ACCESS_W,
                  &copy_bo) != TU_UAPI_OK ||
        initialize_input(card, slot, context, input_bo))
        return 2;
    fill_output_guard();
    if (bo_copy(context, output_bo, 0U, staging,
                U36_PAGE, TU_BO_COPY_H2D) != TU_UAPI_OK ||
        load_kernel(context, &module, &function) != TU_UAPI_OK)
        return 3;
    header(&compute_create.header, sizeof(compute_create));
    compute_create.context = context;
    header(&copy_create.header, sizeof(copy_create));
    copy_create.context = context;
    if (request(TU_UAPI_STREAM_CREATE, &compute_create,
                sizeof(compute_create)) != TU_UAPI_OK ||
        request(TU_UAPI_STREAM_CREATE, &copy_create,
                sizeof(copy_create)) != TU_UAPI_OK)
        return 4;
    compute_stream = compute_create.stream;
    copy_stream = copy_create.stream;
    header(&event_create.header, sizeof(event_create));
    event_create.context = context;
    if (request(TU_UAPI_EVENT_CREATE, &event_create,
                sizeof(event_create)) != TU_UAPI_OK)
        return 11;
    event = event_create.event;
    if (card == 0U && tu_user_yield() != TU_UAPI_OK)
        return 5;
    for (TuU32 byte = 0; byte < U36_PAGE; ++byte)
        staging[byte] = copy_byte(card, slot, byte);
    if (pin(staging, TU_HOST_ACCESS_READ, &source_pin) != TU_UAPI_OK)
        return 6;
    parameters[0] = (TuU32)U36_INPUT_VA;
    parameters[1] = (TuU32)U36_OUTPUT_VA;
    header(&launch.header, sizeof(launch));
    launch.context = context;
    launch.stream = compute_stream;
    launch.function = function;
    launch.params_uva = (TuU64)parameters;
    launch.param_bytes = sizeof(parameters);
    launch.grid = 16U;
    launch.block = 32U;
    if (request(TU_UAPI_LAUNCH_ASYNC, &launch,
                sizeof(launch)) != TU_UAPI_OK ||
        copy_host(context, copy_stream, source_pin, copy_bo,
                  0U, U36_PAGE, TU_BO_COPY_H2D) != TU_UAPI_OK ||
        event_call(TU_UAPI_EVENT_RECORD, event,
                   compute_stream) != TU_UAPI_OK ||
        event_call(TU_UAPI_STREAM_WAIT_EVENT, event,
                   copy_stream) != TU_UAPI_OK ||
        copy_d2d(context, copy_stream, U36_OUTPUT_VA,
                  U36_COPY_VA, U36_RESULT_BYTES) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_SYNC, copy_stream) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_SYNC, compute_stream) != TU_UAPI_OK ||
        verify_output(card, slot, context, output_bo) ||
        verify_copy_after_event(card, slot, context, copy_bo) ||
        verify_input(card, slot, context, input_bo))
        return 7;
    if (copy_host(context, copy_stream, source_pin, copy_bo,
                  0U, U36_PAGE, TU_BO_COPY_H2D) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_SYNC, copy_stream) != TU_UAPI_OK ||
        verify_copy(card, slot, context, copy_bo, 0))
        return 12;
    /* The first Copy is quiet before the pinned CPU source is rewritten. */
    for (TuU32 byte = 0; byte < U36_STRIPE_BYTES; ++byte)
        staging[byte] = stripe_byte(card, slot, byte);
    if (copy_host(context, copy_stream, source_pin, copy_bo,
                  U36_HOST_OFFSET, U36_STRIPE_BYTES,
                  TU_BO_COPY_H2D) != TU_UAPI_OK ||
        copy_d2d(context, copy_stream,
                  U36_INPUT_VA + U36_D2D_SOURCE,
                  U36_OUTPUT_VA + U36_D2D_TARGET,
                  U36_STRIPE_BYTES) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_SYNC, copy_stream) != TU_UAPI_OK ||
        verify_copy(card, slot, context, copy_bo, 1) ||
        verify_d2d(card, slot, context, output_bo) ||
        verify_input(card, slot, context, input_bo) ||
        unpin(source_pin) != TU_UAPI_OK)
        return 8;
    header(&unload.header, sizeof(unload));
    unload.module = module;
    header(&event_destroy.header, sizeof(event_destroy));
    event_destroy.event = event;
    if (request(TU_UAPI_MODULE_UNLOAD, &unload,
                sizeof(unload)) != TU_UAPI_OK ||
        request(TU_UAPI_EVENT_DESTROY, &event_destroy,
                sizeof(event_destroy)) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_DESTROY,
                    copy_stream) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_DESTROY,
                    compute_stream) != TU_UAPI_OK ||
        release_bo(context, U36_COPY_VA, U36_PAGE,
                    copy_bo) != TU_UAPI_OK ||
        release_bo(context, U36_OUTPUT_VA, U36_PAGE,
                    output_bo) != TU_UAPI_OK ||
        release_bo(context, U36_INPUT_VA, U36_INPUT_BYTES,
                    input_bo) != TU_UAPI_OK)
        return 9;
    header(&destroy.header, sizeof(destroy));
    destroy.handle = context;
    return request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                   sizeof(destroy)) == TU_UAPI_OK ? 0 : 10;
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
        int result = run_card(card, (TuU32)slot);

        if (result)
            return 10 + result;
    }
    return 0;
}

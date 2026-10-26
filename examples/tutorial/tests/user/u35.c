#include "tu_userlib.h"
#include "tu_device_abi.h"

#define U35_GPU_PAGE 65536ULL
#define U35_SPAN (2U * 65536U)
#define U35_COPY_BYTES (65536ULL + 4096ULL + 37ULL)
#define U35_SRC_OFFSET 17ULL
#define U35_DST_OFFSET 29ULL

extern const unsigned char tu_user_gpu_stream_add_start[];
extern const unsigned char tu_user_gpu_stream_add_end[];

_Alignas(4096) static unsigned char source[U35_SPAN];
_Alignas(4096) static unsigned char destination[U35_SPAN];
_Alignas(4096) static unsigned char readback[U35_SPAN];
_Alignas(4096) static TuU32 fifo_input[32];
_Alignas(4096) static TuU32 fifo_output[32];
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

static TuS64 bo_copy(TuU64 context, TuU64 bo, TuU64 offset,
                     void *host, TuU64 bytes, TuU32 direction)
{
    TuBoCopy copy = {0};

    header(&copy.header, sizeof(copy));
    copy.context = context;
    copy.handle = bo;
    copy.offset = offset;
    copy.user_va = (TuU64)host;
    copy.bytes = bytes;
    copy.direction = direction;
    return request(TU_UAPI_BO_COPY, &copy, sizeof(copy));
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
    status = tu_gpu_request(TU_UAPI_VA_RESERVE, &reserve, sizeof(reserve));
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
        tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                       sizeof(release)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return request(TU_UAPI_BO_DESTROY, &destroy, sizeof(destroy));
}

static TuS64 copy_d2d(TuU64 context, TuU64 stream, TuU64 source_va,
                      TuU64 target_va, TuU64 bytes)
{
    TuCopyD2DAsync copy = {0};

    header(&copy.header, sizeof(copy));
    copy.context = context;
    copy.stream = stream;
    copy.src_va = source_va;
    copy.dst_va = target_va;
    copy.bytes = bytes;
    return request(TU_UAPI_COPY_D2D_ASYNC, &copy, sizeof(copy));
}

static TuS64 copy_host(TuU64 context, TuU64 stream, TuU64 pin,
                       TuU64 bo, TuU32 direction)
{
    TuCopyAsync copy = {0};

    header(&copy.header, sizeof(copy));
    copy.context = context;
    copy.stream = stream;
    copy.pin = pin;
    copy.bo = bo;
    copy.bytes = sizeof(fifo_input);
    copy.direction = direction;
    return request(TU_UAPI_COPY_ASYNC, &copy, sizeof(copy));
}

static TuS64 pin(void *host, TuU32 access, TuU64 *handle)
{
    TuHostRegister registration = {0};
    TuS64 status;

    header(&registration.header, sizeof(registration));
    registration.user_va = (TuU64)host;
    registration.bytes = sizeof(fifo_input);
    registration.access = access;
    status = tu_gpu_request(TU_UAPI_HOST_REGISTER,
                            &registration, sizeof(registration));
    if (status == TU_UAPI_OK)
        *handle = registration.pin;
    return status;
}

static TuS64 stream_call(TuU32 operation, TuU64 stream)
{
    TuStreamHandle call = {0};

    header(&call.header, sizeof(call));
    call.stream = stream;
    return request(operation, &call, sizeof(call));
}

static int verify_large(TuU32 card, TuU32 slot, TuU64 context,
                        TuU64 src_bo, TuU64 dst_bo)
{
    for (TuU32 byte = 0; byte < U35_SPAN; ++byte) {
        source[byte] = (unsigned char)(0x26U + card * 17U +
                         slot * 31U + byte * 7U + (byte >> 8));
        destination[byte] = 0x6dU;
    }
    if (bo_copy(context, src_bo, 0, source, U35_SPAN,
                TU_BO_COPY_H2D) != TU_UAPI_OK ||
        bo_copy(context, dst_bo, 0, destination, U35_SPAN,
                TU_BO_COPY_H2D) != TU_UAPI_OK)
        return 1;
    return 0;
}

static int check_large(TuU64 context, TuU64 src_bo, TuU64 dst_bo)
{
    if (bo_copy(context, src_bo, 0, readback, U35_SPAN,
                TU_BO_COPY_D2H) != TU_UAPI_OK)
        return 1;
    for (TuU32 byte = 0; byte < U35_SPAN; ++byte)
        if (readback[byte] != source[byte])
            return 2;
    if (bo_copy(context, dst_bo, 0, readback, U35_SPAN,
                TU_BO_COPY_D2H) != TU_UAPI_OK)
        return 3;
    for (TuU32 byte = 0; byte < U35_SPAN; ++byte) {
        unsigned char expected = byte >= U35_DST_OFFSET &&
            (TuU64)byte - U35_DST_OFFSET < U35_COPY_BYTES ?
            source[U35_SRC_OFFSET + byte - U35_DST_OFFSET] : 0x6dU;

        if (readback[byte] != expected)
            return 4;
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
    status = tu_gpu_request(TU_UAPI_FUNCTION_GET, &get, sizeof(get));
    if (status == TU_UAPI_OK)
        *function = get.function;
    return status;
}

static int fifo_kernel(TuU32 card, TuU32 slot, TuU64 context,
                       TuU64 stream, TuU64 src_bo, TuU64 dst_bo,
                       TuU64 output_bo)
{
    TuU64 input_pin = 0, output_pin = 0, module = 0, function = 0;
    TuLaunchAsync launch = {0};
    TuModuleUnload unload = {0};
    TuHostUnregister registration = {0};

    for (TuU32 lane = 0; lane < 32U; ++lane) {
        fifo_input[lane] = 2600U + card * 101U + slot * 37U + lane * 3U;
        fifo_output[lane] = 0xeeeeeeeeU;
    }
    if (pin(fifo_input, TU_HOST_ACCESS_READ, &input_pin) != TU_UAPI_OK ||
        pin(fifo_output, TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
            &output_pin) != TU_UAPI_OK ||
        load_kernel(context, &module, &function) != TU_UAPI_OK)
        return 1;
    parameters[0] = 0x40000U;
    parameters[1] = 0x60000U;
    parameters[2] = 0x80000U;
    header(&launch.header, sizeof(launch));
    launch.context = context;
    launch.stream = stream;
    launch.function = function;
    launch.params_uva = (TuU64)parameters;
    launch.param_bytes = sizeof(parameters);
    launch.grid = 1U;
    launch.block = 32U;
    if (copy_host(context, stream, input_pin, src_bo,
                  TU_BO_COPY_H2D) != TU_UAPI_OK ||
        copy_d2d(context, stream, 0x40000ULL, 0x60000ULL,
                  sizeof(fifo_input)) != TU_UAPI_OK ||
        request(TU_UAPI_LAUNCH_ASYNC, &launch,
                sizeof(launch)) != TU_UAPI_OK ||
        copy_host(context, stream, output_pin, output_bo,
                  TU_BO_COPY_D2H) != TU_UAPI_OK ||
        tu_user_yield() != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_SYNC, stream) != TU_UAPI_OK)
        return 2;
    for (TuU32 lane = 0; lane < 32U; ++lane)
        if (fifo_output[lane] != 2U * fifo_input[lane])
            return 3;
    header(&registration.header, sizeof(registration));
    registration.pin = input_pin;
    if (tu_gpu_request(TU_UAPI_HOST_UNREGISTER, &registration,
                       sizeof(registration)) != TU_UAPI_OK)
        return 4;
    registration.pin = output_pin;
    if (tu_gpu_request(TU_UAPI_HOST_UNREGISTER, &registration,
                       sizeof(registration)) != TU_UAPI_OK)
        return 5;
    header(&unload.header, sizeof(unload));
    unload.module = module;
    return request(TU_UAPI_MODULE_UNLOAD, &unload,
                   sizeof(unload)) == TU_UAPI_OK ? 0 : 6;
}

static int one_card(TuU32 card, TuU32 slot)
{
    TuContextCreate create = {0};
    TuContextDestroy destroy = {0};
    TuStreamCreate stream_create = {0};
    TuU64 context, stream, src_bo = 0, dst_bo = 0, output_bo = 0;

    header(&create.header, sizeof(create));
    create.device = card;
    if (request(TU_UAPI_CONTEXT_CREATE, &create,
                sizeof(create)) != TU_UAPI_OK)
        return 1;
    context = create.handle;
    if (mapped_bo(context, 0x40000ULL, U35_SPAN, TU_VM_ACCESS_R,
                   &src_bo) != TU_UAPI_OK ||
        mapped_bo(context, 0x60000ULL, U35_SPAN,
                   TU_VM_ACCESS_R | TU_VM_ACCESS_W,
                   &dst_bo) != TU_UAPI_OK ||
        mapped_bo(context, 0x80000ULL, U35_GPU_PAGE,
                   TU_VM_ACCESS_R | TU_VM_ACCESS_W,
                   &output_bo) != TU_UAPI_OK ||
        verify_large(card, slot, context, src_bo, dst_bo))
        return 2;
    header(&stream_create.header, sizeof(stream_create));
    stream_create.context = context;
    if (request(TU_UAPI_STREAM_CREATE, &stream_create,
                sizeof(stream_create)) != TU_UAPI_OK)
        return 3;
    stream = stream_create.stream;
    if (copy_d2d(context, stream,
                  0x40000ULL + U35_SRC_OFFSET,
                  0x60000ULL + U35_DST_OFFSET,
                  U35_COPY_BYTES) != TU_UAPI_OK ||
        tu_user_yield() != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_SYNC, stream) != TU_UAPI_OK ||
        check_large(context, src_bo, dst_bo))
        return 4;
    if (fifo_kernel(card, slot, context, stream,
                    src_bo, dst_bo, output_bo))
        return 5;
    if (stream_call(TU_UAPI_STREAM_DESTROY, stream) != TU_UAPI_OK ||
        release_bo(context, 0x80000ULL, U35_GPU_PAGE,
                    output_bo) != TU_UAPI_OK ||
        release_bo(context, 0x60000ULL, U35_SPAN,
                    dst_bo) != TU_UAPI_OK ||
        release_bo(context, 0x40000ULL, U35_SPAN,
                    src_bo) != TU_UAPI_OK)
        return 6;
    header(&destroy.header, sizeof(destroy));
    destroy.handle = context;
    return request(TU_UAPI_CONTEXT_DESTROY, &destroy,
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
        int status = one_card(card, (TuU32)slot);

        if (status)
            return 10 + status;
    }
    return 0;
}

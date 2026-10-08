#include "tu_userlib.h"
#include "tu_device_abi.h"

#define U25_PAGE 4096U
#define U25_GPU_PAGE 65536ULL
#define U25_SPAN (4U * U25_PAGE)
#define U25_WIDTH 4109U
#define U25_ROWS 3U
#define U25_SRC_OFFSET 37U
#define U25_SRC_PITCH 4237U
#define U25_BO_OFFSET 53U
#define U25_BO_PITCH 4351U
#define U25_DST_OFFSET 61U
#define U25_DST_PITCH 4511U
#define U25_SMALL_WIDTH 73U
#define U25_SMALL_ROWS 5U
#define U25_SMALL_BO_PITCH 149U
#define U25_SMALL_HOST_PITCH 181U

extern const unsigned char tu_user_gpu_stream_add_start[];
extern const unsigned char tu_user_gpu_stream_add_end[];

_Alignas(U25_PAGE) static unsigned char source[U25_SPAN];
_Alignas(U25_PAGE) static unsigned char target[U25_SPAN];
_Alignas(U25_PAGE) static unsigned char bo_seed[U25_GPU_PAGE];
_Alignas(U25_PAGE) static unsigned char bo_check[U25_GPU_PAGE];
_Alignas(U25_PAGE) static TuU32 kernel_a[32];
_Alignas(U25_PAGE) static TuU32 kernel_b[32];
_Alignas(U25_PAGE) static unsigned char kernel_seed[U25_PAGE];
_Alignas(U25_PAGE) static unsigned char kernel_check[U25_PAGE];
_Alignas(U25_PAGE) static unsigned char small_target[U25_PAGE];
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

static TuS64 pin(unsigned char *base, TuU64 bytes, TuU32 access,
                 TuU64 *handle)
{
    TuHostRegister operation = {0};
    TuS64 status;

    header(&operation.header, sizeof(operation));
    operation.user_va = (TuU64)base;
    operation.bytes = bytes;
    operation.access = access;
    status = tu_gpu_request(TU_UAPI_HOST_REGISTER,
                            &operation, sizeof(operation));
    if (status == TU_UAPI_OK)
        *handle = operation.pin;
    return status;
}

static TuS64 unpin(TuU64 handle)
{
    TuHostUnregister operation = {0};

    header(&operation.header, sizeof(operation));
    operation.pin = handle;
    return tu_gpu_request(TU_UAPI_HOST_UNREGISTER,
                          &operation, sizeof(operation));
}

static TuS64 stream_call(TuU32 operation, TuU64 stream)
{
    TuStreamHandle argument = {0};

    header(&argument.header, sizeof(argument));
    argument.stream = stream;
    return tu_gpu_request(operation, &argument, sizeof(argument));
}

static TuS64 copy_2d(TuU64 context, TuU64 stream, TuU64 pin_handle,
                      TuU64 host_offset, TuU64 bo, TuU64 bo_offset,
                      TuU64 width, TuU64 rows, TuU64 host_pitch,
                      TuU64 bo_pitch, TuU32 direction)
{
    TuCopy2DAsync operation = {0};

    header(&operation.header, sizeof(operation));
    operation.context = context;
    operation.stream = stream;
    operation.pin = pin_handle;
    operation.host_offset = host_offset;
    operation.bo = bo;
    operation.bo_offset = bo_offset;
    operation.width_bytes = width;
    operation.height = rows;
    operation.host_pitch = host_pitch;
    operation.bo_pitch = bo_pitch;
    operation.direction = direction;
    return request(TU_UAPI_COPY_2D_ASYNC, &operation,
                   sizeof(operation));
}

static unsigned char pattern(TuU32 card, TuU32 slot, TuU32 row,
                             TuU32 byte)
{
    return (unsigned char)(0x25U + card * 19U + slot * 43U +
                           row * 71U + byte * 13U + (byte >> 8));
}

static int active_byte(TuU32 position, TuU32 start, TuU32 pitch,
                       TuU32 width, TuU32 rows, TuU32 *row,
                       TuU32 *column)
{
    for (TuU32 index = 0; index < rows; ++index) {
        TuU32 begin = start + index * pitch;

        if (position >= begin && position - begin < width) {
            *row = index;
            *column = position - begin;
            return 1;
        }
    }
    return 0;
}

static void fill_pitched(TuU32 card, TuU32 slot)
{
    for (TuU32 byte = 0; byte < U25_SPAN; ++byte) {
        source[byte] = 0xa5U;
        target[byte] = 0x7bU;
    }
    for (TuU32 byte = 0; byte < U25_GPU_PAGE; ++byte)
        bo_seed[byte] = 0x66U;
    for (TuU32 row = 0; row < U25_ROWS; ++row)
        for (TuU32 byte = 0; byte < U25_WIDTH; ++byte)
            source[U25_SRC_OFFSET + row * U25_SRC_PITCH + byte] =
                pattern(card, slot, row, byte);
}

static int check_pitched(TuU32 card, TuU32 slot)
{
    for (TuU32 byte = 0; byte < U25_SPAN; ++byte) {
        TuU32 row = 0, column = 0;
        unsigned char source_value = active_byte(byte, U25_SRC_OFFSET,
                                        U25_SRC_PITCH, U25_WIDTH,
                                        U25_ROWS, &row, &column) ?
            pattern(card, slot, row, column) : 0xa5U;
        unsigned char target_value = active_byte(byte, U25_DST_OFFSET,
                                        U25_DST_PITCH, U25_WIDTH,
                                        U25_ROWS, &row, &column) ?
            pattern(card, slot, row, column) : 0x7bU;

        if (source[byte] != source_value || target[byte] != target_value)
            return -1;
    }
    for (TuU32 byte = 0; byte < U25_GPU_PAGE; ++byte) {
        TuU32 row = 0, column = 0;
        unsigned char value = active_byte(byte, U25_BO_OFFSET, U25_BO_PITCH,
                                 U25_WIDTH, U25_ROWS, &row, &column) ?
            pattern(card, slot, row, column) : 0x66U;

        if (bo_check[byte] != value)
            return -1;
    }
    return 0;
}

static TuS64 mapped_bo(TuU64 context, TuU32 index,
                       TuU64 *bo, TuU64 *va)
{
    TuBoCreate create = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};
    TuS64 status;

    header(&create.header, sizeof(create));
    create.context = context;
    create.bytes = U25_GPU_PAGE;
    status = request(TU_UAPI_BO_CREATE, &create, sizeof(create));
    if (status != TU_UAPI_OK)
        return status;
    *bo = create.handle;
    header(&reserve.header, sizeof(reserve));
    reserve.context = context;
    reserve.address = 0x40000ULL + (TuU64)index * U25_GPU_PAGE;
    reserve.bytes = U25_GPU_PAGE;
    status = tu_gpu_request(TU_UAPI_VA_RESERVE, &reserve, sizeof(reserve));
    if (status != TU_UAPI_OK)
        return status;
    *va = reserve.address;
    header(&map.header, sizeof(map));
    map.context = context;
    map.address = *va;
    map.bo_handle = *bo;
    map.bytes = U25_GPU_PAGE;
    map.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    return request(TU_UAPI_VM_MAP, &map, sizeof(map));
}

static TuS64 release_mapped_bo(TuU64 context, TuU64 bo, TuU64 va)
{
    TuVmUnmap unmap = {0};
    TuVaRelease release = {0};
    TuBoDestroy destroy = {0};

    header(&unmap.header, sizeof(unmap));
    unmap.context = context;
    unmap.address = va;
    unmap.bytes = U25_GPU_PAGE;
    header(&release.header, sizeof(release));
    release.context = context;
    release.address = va;
    release.bytes = U25_GPU_PAGE;
    header(&destroy.header, sizeof(destroy));
    destroy.context = context;
    destroy.handle = bo;
    if (request(TU_UAPI_VM_UNMAP, &unmap, sizeof(unmap)) != TU_UAPI_OK ||
        tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                       sizeof(release)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return tu_gpu_request(TU_UAPI_BO_DESTROY, &destroy, sizeof(destroy));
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

static int kernel_fifo(TuU32 card, TuU32 slot, TuU64 context,
                       TuU64 stream)
{
    TuU64 bo[3] = {0}, va[3] = {0}, input_pin = 0, output_pin = 0;
    TuU64 module = 0, function = 0;
    TuLaunchAsync launch = {0};
    TuModuleUnload unload = {0};

    for (TuU32 lane = 0; lane < 32U; ++lane) {
        kernel_a[lane] = 25U * card + 7U * slot + lane;
        kernel_b[lane] = 31U * card + 11U * slot + 3U * lane;
    }
    for (TuU32 byte = 0; byte < U25_PAGE; ++byte) {
        kernel_seed[byte] = 0x91U;
        small_target[byte] = 0x5dU;
    }
    for (TuU32 index = 0; index < 3U; ++index)
        if (mapped_bo(context, index + 1U, &bo[index],
                       &va[index]) != TU_UAPI_OK)
            return 1;
    if (bo_copy(context, bo[1], 0, kernel_b,
                sizeof(kernel_b), TU_BO_COPY_H2D) != TU_UAPI_OK ||
        bo_copy(context, bo[2], 0, kernel_seed,
                sizeof(kernel_seed), TU_BO_COPY_H2D) != TU_UAPI_OK ||
        load_kernel(context, &module, &function) != TU_UAPI_OK ||
        pin((unsigned char *)kernel_a, sizeof(kernel_a), TU_HOST_ACCESS_READ,
            &input_pin) != TU_UAPI_OK ||
        pin(small_target, sizeof(small_target),
            TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
            &output_pin) != TU_UAPI_OK)
        return 2;
    parameters[0] = (TuU32)va[0];
    parameters[1] = (TuU32)va[1];
    parameters[2] = (TuU32)va[2];
    header(&launch.header, sizeof(launch));
    launch.context = context;
    launch.stream = stream;
    launch.function = function;
    launch.params_uva = (TuU64)parameters;
    launch.param_bytes = sizeof(parameters);
    launch.grid = 1U;
    launch.block = 32U;
    if (copy_2d(context, stream, input_pin, 0, bo[0], 0,
                sizeof(kernel_a), 1U, sizeof(kernel_a),
                sizeof(kernel_a), TU_BO_COPY_H2D) != TU_UAPI_OK ||
        request(TU_UAPI_LAUNCH_ASYNC, &launch,
                sizeof(launch)) != TU_UAPI_OK ||
        copy_2d(context, stream, output_pin, U25_DST_OFFSET, bo[2], 0,
                U25_SMALL_WIDTH, U25_SMALL_ROWS,
                U25_SMALL_HOST_PITCH, U25_SMALL_BO_PITCH,
                TU_BO_COPY_D2H) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_SYNC, stream) != TU_UAPI_OK ||
        bo_copy(context, bo[2], 0, kernel_check,
                sizeof(kernel_check), TU_BO_COPY_D2H) != TU_UAPI_OK)
        return 3;
    for (TuU32 byte = 0; byte < U25_PAGE; ++byte) {
        TuU32 row = 0, column = 0;
        unsigned char bo_expected = byte < sizeof(kernel_a) ?
            (unsigned char)((kernel_a[byte / 4U] + kernel_b[byte / 4U]) >>
                            (8U * (byte % 4U))) : 0x91U;
        unsigned char target_expected = 0x5dU;

        if (active_byte(byte, U25_DST_OFFSET, U25_SMALL_HOST_PITCH,
                        U25_SMALL_WIDTH, U25_SMALL_ROWS,
                        &row, &column)) {
            TuU32 bo_position = row * U25_SMALL_BO_PITCH + column;

            target_expected = bo_position < sizeof(kernel_a) ?
                (unsigned char)((kernel_a[bo_position / 4U] +
                                 kernel_b[bo_position / 4U]) >>
                                (8U * (bo_position % 4U))) : 0x91U;
        }
        if (kernel_check[byte] != bo_expected ||
            small_target[byte] != target_expected)
            return 4;
    }
    if (unpin(input_pin) != TU_UAPI_OK ||
        unpin(output_pin) != TU_UAPI_OK)
        return 5;
    header(&unload.header, sizeof(unload));
    unload.module = module;
    if (request(TU_UAPI_MODULE_UNLOAD, &unload,
                sizeof(unload)) != TU_UAPI_OK)
        return 6;
    for (TuU32 index = 0; index < 3U; ++index)
        if (release_mapped_bo(context, bo[index],
                              va[index]) != TU_UAPI_OK)
            return 7;
    return 0;
}

static int one_card(TuU32 card, TuU32 slot)
{
    TuContextCreate create = {0};
    TuContextDestroy destroy = {0};
    TuStreamCreate stream_create = {0};
    TuBoCreate bo_create = {0};
    TuBoDestroy bo_destroy = {0};
    TuU64 input_pin = 0, output_pin = 0;
    TuU64 context, stream, bo;

    fill_pitched(card, slot);
    header(&create.header, sizeof(create));
    create.device = card;
    if (request(TU_UAPI_CONTEXT_CREATE, &create,
                sizeof(create)) != TU_UAPI_OK)
        return 1;
    context = create.handle;
    header(&bo_create.header, sizeof(bo_create));
    bo_create.context = context;
    bo_create.bytes = U25_GPU_PAGE;
    if (request(TU_UAPI_BO_CREATE, &bo_create,
                sizeof(bo_create)) != TU_UAPI_OK)
        return 2;
    bo = bo_create.handle;
    if (bo_copy(context, bo, 0, bo_seed,
                U25_GPU_PAGE, TU_BO_COPY_H2D) != TU_UAPI_OK)
        return 3;
    header(&stream_create.header, sizeof(stream_create));
    stream_create.context = context;
    if (request(TU_UAPI_STREAM_CREATE, &stream_create,
                sizeof(stream_create)) != TU_UAPI_OK)
        return 4;
    stream = stream_create.stream;
    if (pin(source, sizeof(source), TU_HOST_ACCESS_READ,
            &input_pin) != TU_UAPI_OK ||
        pin(target, sizeof(target),
            TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
            &output_pin) != TU_UAPI_OK)
        return 5;
    if (card == 0U && tu_user_yield() != TU_UAPI_OK)
        return 11;
    if (copy_2d(context, stream, input_pin, U25_SRC_OFFSET,
                bo, U25_BO_OFFSET, U25_WIDTH, U25_ROWS,
                U25_SRC_PITCH, U25_BO_PITCH,
                TU_BO_COPY_H2D) != TU_UAPI_OK ||
        copy_2d(context, stream, output_pin, U25_DST_OFFSET,
                bo, U25_BO_OFFSET, U25_WIDTH, U25_ROWS,
                U25_DST_PITCH, U25_BO_PITCH,
                TU_BO_COPY_D2H) != TU_UAPI_OK ||
        stream_call(TU_UAPI_STREAM_SYNC, stream) != TU_UAPI_OK ||
        bo_copy(context, bo, 0, bo_check,
                U25_GPU_PAGE, TU_BO_COPY_D2H) != TU_UAPI_OK ||
        check_pitched(card, slot))
        return 6;
    if (unpin(input_pin) != TU_UAPI_OK ||
        unpin(output_pin) != TU_UAPI_OK ||
        kernel_fifo(card, slot, context, stream))
        return 7;
    if (stream_call(TU_UAPI_STREAM_DESTROY, stream) != TU_UAPI_OK)
        return 8;
    header(&bo_destroy.header, sizeof(bo_destroy));
    bo_destroy.context = context;
    bo_destroy.handle = bo;
    if (request(TU_UAPI_BO_DESTROY, &bo_destroy,
                sizeof(bo_destroy)) != TU_UAPI_OK)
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
        int status = one_card(card, (TuU32)slot);

        if (status)
            return 10 + status;
    }
    return 0;
}

#include "tu_userlib.h"
#include "tu_device_abi.h"

#define U33_GPU_PAGE 65536ULL
#define U33_CPU_PAGE 4096U
#define U33_WORDS (3U * U33_CPU_PAGE / sizeof(TuU32))
#define U33_BYTES (U33_WORDS * sizeof(TuU32))
#define U33_LANES 32U

extern const unsigned char tu_user_gpu_stream_add_start[];
extern const unsigned char tu_user_gpu_stream_add_end[];

/* The payload begins four bytes into an aligned page and spans four pages. */
_Alignas(U33_CPU_PAGE) static TuU32 host_a[U33_WORDS + 2U];
_Alignas(U33_CPU_PAGE) static TuU32 host_b[U33_WORDS + 2U];
_Alignas(U33_CPU_PAGE) static TuU32 host_c[U33_WORDS + 2U];
static TuU32 parameters[3];

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

/* A peer Task may have accepted work on the same physical card. */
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

static TuS64 mapped_buffer(TuU64 context, TuU32 index,
                           TuU64 *bo, TuU64 *va)
{
    TuBoCreate create = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};
    TuS64 status;

    header(&create.header, sizeof(create));
    create.context = context;
    create.bytes = U33_GPU_PAGE;
    status = external_request(TU_UAPI_BO_CREATE, &create, sizeof(create));
    if (status != TU_UAPI_OK)
        return status;
    *bo = create.handle;
    header(&reserve.header, sizeof(reserve));
    reserve.context = context;
    reserve.address = 0x40000ULL + (TuU64)index * U33_GPU_PAGE;
    reserve.bytes = U33_GPU_PAGE;
    status = tu_gpu_request(TU_UAPI_VA_RESERVE, &reserve, sizeof(reserve));
    if (status != TU_UAPI_OK)
        return status;
    *va = reserve.address;
    header(&map.header, sizeof(map));
    map.context = context;
    map.address = *va;
    map.bo_handle = *bo;
    map.bytes = U33_GPU_PAGE;
    map.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    return external_request(TU_UAPI_VM_MAP, &map, sizeof(map));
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
    request.param_bytes = sizeof(parameters);
    status = external_request(TU_UAPI_MODULE_LOAD, &request, sizeof(request));
    if (status != TU_UAPI_OK)
        return status;
    *module = request.module;
    header(&get.header, sizeof(get));
    get.module = *module;
    get.name[0] = 'm'; get.name[1] = 'a';
    get.name[2] = 'i'; get.name[3] = 'n';
    status = tu_gpu_request(TU_UAPI_FUNCTION_GET, &get, sizeof(get));
    if (status == TU_UAPI_OK)
        *function = get.function;
    return status;
}

static TuS64 register_pages(TuU32 *words, TuU32 access, TuU64 *pin)
{
    TuHostRegister request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.user_va = (TuU64)&words[1];
    request.bytes = U33_BYTES;
    request.access = access;
    status = tu_gpu_request(TU_UAPI_HOST_REGISTER, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK)
        *pin = request.pin;
    return status;
}

static TuS64 unregister_pages(TuU64 pin)
{
    TuHostUnregister request = {0};

    header(&request.header, sizeof(request));
    request.pin = pin;
    return tu_gpu_request(TU_UAPI_HOST_UNREGISTER, &request,
                          sizeof(request));
}

static TuS64 stream_op(TuU32 operation, TuU64 stream)
{
    TuStreamHandle request = {0};

    header(&request.header, sizeof(request));
    request.stream = stream;
    return tu_gpu_request(operation, &request, sizeof(request));
}

static TuS64 copy_async(TuU64 context, TuU64 stream, TuU64 pin,
                        TuU64 bo, TuU32 direction)
{
    TuCopyAsync request = {0};

    header(&request.header, sizeof(request));
    request.context = context;
    request.stream = stream;
    request.pin = pin;
    request.bo = bo;
    request.bytes = U33_BYTES;
    request.direction = direction;
    return external_request(TU_UAPI_COPY_ASYNC, &request,
                            sizeof(request));
}

static TuS64 seed_output(TuU64 context, TuU64 bo)
{
    TuBoCopy request = {0};

    header(&request.header, sizeof(request));
    request.context = context;
    request.handle = bo;
    request.user_va = (TuU64)&host_c[1];
    request.bytes = U33_BYTES;
    request.direction = TU_BO_COPY_H2D;
    return external_request(TU_UAPI_BO_COPY, &request, sizeof(request));
}

static TuU32 sentinel(TuU32 card, TuU32 slot, TuU32 word)
{
    return 0x24000000U + 0x100000U * card + 0x10000U * slot + word;
}

static void fill(TuU32 card, TuU32 slot)
{
    host_a[0] = 0xa24a0001U;
    host_a[U33_WORDS + 1U] = 0xa24a0002U;
    host_b[0] = 0xb24b0001U;
    host_b[U33_WORDS + 1U] = 0xb24b0002U;
    host_c[0] = 0xc24c0001U;
    host_c[U33_WORDS + 1U] = 0xc24c0002U;
    for (TuU32 word = 0; word < U33_WORDS; ++word) {
        host_a[word + 1U] = 2400U * card + 61U * slot + 3U * word;
        host_b[word + 1U] = 241U * card + 37U * slot + 5U * word;
        host_c[word + 1U] = sentinel(card, slot, word);
    }
}

static int check(TuU32 card, TuU32 slot)
{
    if (host_a[0] != 0xa24a0001U ||
        host_a[U33_WORDS + 1U] != 0xa24a0002U ||
        host_b[0] != 0xb24b0001U ||
        host_b[U33_WORDS + 1U] != 0xb24b0002U ||
        host_c[0] != 0xc24c0001U ||
        host_c[U33_WORDS + 1U] != 0xc24c0002U)
        return -1;
    for (TuU32 word = 0; word < U33_WORDS; ++word) {
        TuU32 expected = word < U33_LANES ?
            host_a[word + 1U] + host_b[word + 1U] :
            sentinel(card, slot, word);

        if (host_a[word + 1U] !=
                2400U * card + 61U * slot + 3U * word ||
            host_b[word + 1U] !=
                241U * card + 37U * slot + 5U * word ||
            host_c[word + 1U] != expected)
            return -1;
    }
    return 0;
}

static int one_card(TuU32 card, TuU32 slot, int last)
{
    TuContextCreate create = {0};
    TuStreamCreate stream_create = {0};
    TuContextDestroy destroy = {0};
    TuU64 bo[3] = {0}, va[3] = {0}, pin[3] = {0};
    TuU64 module = 0, function = 0;
    TuModuleUnload unload = {0};

    fill(card, slot);
    if (((TuU64)&host_a[1] & (U33_CPU_PAGE - 1U)) != 4U ||
        ((TuU64)&host_b[1] & (U33_CPU_PAGE - 1U)) != 4U ||
        ((TuU64)&host_c[1] & (U33_CPU_PAGE - 1U)) != 4U)
        return 1;
    header(&create.header, sizeof(create));
    create.device = card;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &create,
                       sizeof(create)) != TU_UAPI_OK)
        return 2;
    for (TuU32 index = 0; index < 3U; ++index)
        if (mapped_buffer(create.handle, index, &bo[index], &va[index]) !=
            TU_UAPI_OK)
            return 3;
    if (load(create.handle, &module, &function) != TU_UAPI_OK ||
        !module || !function ||
        seed_output(create.handle, bo[2]) != TU_UAPI_OK)
        return 4;
    header(&stream_create.header, sizeof(stream_create));
    stream_create.context = create.handle;
    if (tu_gpu_request(TU_UAPI_STREAM_CREATE, &stream_create,
                       sizeof(stream_create)) != TU_UAPI_OK ||
        !stream_create.stream)
        return 5;
    if (register_pages(host_a, TU_HOST_ACCESS_READ, &pin[0]) != TU_UAPI_OK ||
        register_pages(host_b, TU_HOST_ACCESS_READ, &pin[1]) != TU_UAPI_OK ||
        register_pages(host_c, TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                       &pin[2]) != TU_UAPI_OK)
        return 6;
    if (copy_async(create.handle, stream_create.stream, pin[0], bo[2],
                   TU_BO_COPY_D2H) != TU_UAPI_INVALID ||
        tu_user_yield() != TU_UAPI_OK)
        return 7; /* A read-only pin cannot be a D2H destination. */
    parameters[0] = (TuU32)va[0];
    parameters[1] = (TuU32)va[1];
    parameters[2] = (TuU32)va[2];
    if (copy_async(create.handle, stream_create.stream, pin[0], bo[0],
                   TU_BO_COPY_H2D) != TU_UAPI_OK ||
        copy_async(create.handle, stream_create.stream, pin[1], bo[1],
                   TU_BO_COPY_H2D) != TU_UAPI_OK)
        return 8;
    {
        TuLaunchAsync launch = {0};

        header(&launch.header, sizeof(launch));
        launch.context = create.handle;
        launch.stream = stream_create.stream;
        launch.function = function;
        launch.params_uva = (TuU64)parameters;
        launch.param_bytes = sizeof(parameters);
        launch.grid = 1U;
        launch.block = U33_LANES;
        if (tu_gpu_request(TU_UAPI_LAUNCH_ASYNC, &launch,
                           sizeof(launch)) != TU_UAPI_OK)
            return 9;
    }
    if (copy_async(create.handle, stream_create.stream, pin[2], bo[2],
                   TU_BO_COPY_D2H) != TU_UAPI_OK ||
        stream_op(TU_UAPI_STREAM_SYNC, stream_create.stream) != TU_UAPI_OK ||
        check(card, slot))
        return 10;
    for (TuU32 index = 0; index < (last ? 2U : 3U); ++index)
        if (unregister_pages(pin[index]) != TU_UAPI_OK)
            return 11;
    /* The last idle Pin belongs to Task, not Context, until real Task exit. */
    if (stream_op(TU_UAPI_STREAM_DESTROY, stream_create.stream) != TU_UAPI_OK)
        return 12;
    header(&unload.header, sizeof(unload));
    unload.module = module;
    if (external_request(TU_UAPI_MODULE_UNLOAD, &unload,
                         sizeof(unload)) != TU_UAPI_OK)
        return 13;
    for (TuU32 index = 0; index < 3U; ++index) {
        TuVmUnmap unmap = {0};
        TuVaRelease release = {0};
        TuBoDestroy bo_destroy = {0};

        header(&unmap.header, sizeof(unmap));
        unmap.context = create.handle;
        unmap.address = va[index];
        unmap.bytes = U33_GPU_PAGE;
        header(&release.header, sizeof(release));
        release.context = create.handle;
        release.address = va[index];
        release.bytes = U33_GPU_PAGE;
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
        int status = one_card(card, (TuU32)slot,
                              card + 1U == query.count);

        if (status)
            return 10 + status;
    }
    return 0;
}

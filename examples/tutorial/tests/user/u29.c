#include "tu_userlib.h"
#include "tu_device_abi.h"

#define PAGE64K 65536ULL
#define WORDS 32U

extern const unsigned char tu_user_gpu_module_add_start[];
extern const unsigned char tu_user_gpu_module_add_end[];
extern const unsigned char tu_user_gpu_module_xor_start[];
extern const unsigned char tu_user_gpu_module_xor_end[];

static TuU32 input_a[WORDS], input_b[WORDS], output[WORDS];
static TuU32 arguments[3];

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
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
    return tu_gpu_request(TU_UAPI_BO_COPY, &request, sizeof(request));
}

static TuS64 load(TuU64 context, const unsigned char *start,
                  const unsigned char *end, TuU64 *module)
{
    TuModuleLoad request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.context = context;
    request.image_uva = (TuU64)start;
    request.image_bytes = (TuU32)((TuU64)end - (TuU64)start);
    request.param_bytes = sizeof(arguments);
    status = tu_gpu_request(TU_UAPI_MODULE_LOAD, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *module = request.module;
    return status;
}

static TuS64 function(TuU64 module, TuU64 *handle)
{
    TuFunctionGet request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.module = module;
    request.name[0] = 'm';
    request.name[1] = 'a';
    request.name[2] = 'i';
    request.name[3] = 'n';
    status = tu_gpu_request(TU_UAPI_FUNCTION_GET, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *handle = request.function;
    return status;
}

static TuS64 launch(TuU64 context, TuU64 function_handle)
{
    TuLaunchSync request = {0};

    header(&request.header, sizeof(request));
    request.context = context;
    request.function = function_handle;
    request.params_uva = (TuU64)arguments;
    request.param_bytes = sizeof(arguments);
    request.grid = 1U;
    request.block = WORDS;
    return tu_gpu_request(TU_UAPI_LAUNCH_SYNC, &request, sizeof(request));
}

static int public_negatives(TuU64 context, TuU64 module,
                            TuU64 function_handle, TuU32 card)
{
    TuModuleLoad bad_image = {0};
    TuFunctionGet bad_name = {0};
    TuLaunchSync bad_launch = {0};
    TuContextCreate other = {0};
    TuContextDestroy destroy = {0};

    header(&bad_image.header, sizeof(bad_image));
    bad_image.context = context;
    bad_image.image_uva = ~0ULL;
    bad_image.image_bytes = (TuU32)((TuU64)tu_user_gpu_module_add_end -
                                     (TuU64)tu_user_gpu_module_add_start);
    bad_image.param_bytes = sizeof(arguments);
    if (tu_gpu_request(TU_UAPI_MODULE_LOAD, &bad_image,
                       sizeof(bad_image)) != TU_UAPI_FAULT ||
        bad_image.module)
        return -1;
    header(&bad_name.header, sizeof(bad_name));
    bad_name.module = module;
    bad_name.name[0] = 'n';
    bad_name.name[1] = 'o';
    bad_name.name[2] = 'p';
    if (tu_gpu_request(TU_UAPI_FUNCTION_GET, &bad_name,
                       sizeof(bad_name)) != TU_UAPI_INVALID ||
        bad_name.function)
        return -1;
    header(&bad_launch.header, sizeof(bad_launch));
    bad_launch.context = context;
    bad_launch.function = function_handle;
    bad_launch.params_uva = ~0ULL;
    bad_launch.param_bytes = sizeof(arguments);
    bad_launch.grid = 1U;
    bad_launch.block = WORDS;
    if (tu_gpu_request(TU_UAPI_LAUNCH_SYNC, &bad_launch,
                       sizeof(bad_launch)) != TU_UAPI_FAULT)
        return -1;
    bad_launch.params_uva = (TuU64)arguments;
    bad_launch.param_bytes -= sizeof(TuU32);
    if (tu_gpu_request(TU_UAPI_LAUNCH_SYNC, &bad_launch,
                       sizeof(bad_launch)) != TU_UAPI_INVALID)
        return -1;
    bad_launch.param_bytes = sizeof(arguments);
    bad_launch.block = WORDS - 1U;
    if (tu_gpu_request(TU_UAPI_LAUNCH_SYNC, &bad_launch,
                       sizeof(bad_launch)) != TU_UAPI_INVALID)
        return -1;
    header(&other.header, sizeof(other));
    other.device = card;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &other,
                       sizeof(other)) != TU_UAPI_OK)
        return -1;
    bad_launch.context = other.handle;
    bad_launch.block = WORDS;
    if (tu_gpu_request(TU_UAPI_LAUNCH_SYNC, &bad_launch,
                       sizeof(bad_launch)) != TU_UAPI_STALE)
        return -1;
    header(&destroy.header, sizeof(destroy));
    destroy.handle = other.handle;
    return tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                          sizeof(destroy)) == TU_UAPI_OK ? 0 : -1;
}

static TuS64 unload(TuU64 module)
{
    TuModuleUnload request = {0};

    header(&request.header, sizeof(request));
    request.module = module;
    return tu_gpu_request(TU_UAPI_MODULE_UNLOAD, &request, sizeof(request));
}

static int mapped_buffer(TuU64 context, TuU32 index, TuU64 *bo, TuU64 *va)
{
    TuBoCreate create = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};

    header(&create.header, sizeof(create));
    create.context = context;
    create.bytes = PAGE64K;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &create,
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
    return tu_gpu_request(TU_UAPI_VM_MAP, &map, sizeof(map)) == TU_UAPI_OK ?
           0 : -1;
}

static int one_card(TuU32 card, TuU32 slot)
{
    TuContextCreate create = {0};
    TuContextDestroy destroy = {0};
    TuU64 bo[3] = {0}, va[3] = {0};
    TuU64 module[2] = {0}, function_handle[2] = {0};
    const unsigned char *start[2] = {
        tu_user_gpu_module_add_start, tu_user_gpu_module_xor_start};
    const unsigned char *end[2] = {
        tu_user_gpu_module_add_end, tu_user_gpu_module_xor_end};

    header(&create.header, sizeof(create));
    create.device = card;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &create,
                       sizeof(create)) != TU_UAPI_OK)
        return 1;
    for (TuU32 index = 0; index < 3; ++index)
        if (mapped_buffer(create.handle, index, &bo[index], &va[index]))
            return 2;
    for (TuU32 index = 0; index < 3; ++index)
        arguments[index] = (TuU32)va[index];
    for (TuU32 image = 0; image < 2; ++image)
        if (load(create.handle, start[image], end[image],
                 &module[image]) != TU_UAPI_OK ||
            function(module[image], &function_handle[image]) != TU_UAPI_OK)
            return 3;
    if (!module[0] || !module[1] || module[0] == module[1] ||
        !function_handle[0] || !function_handle[1] ||
        function_handle[0] == function_handle[1] ||
        public_negatives(create.handle, module[0],
                         function_handle[0], card) ||
        tu_user_yield() != TU_UAPI_OK)
        return 4;
    for (TuU32 round = 0; round < 2; ++round) {
        for (TuU32 lane = 0; lane < WORDS; ++lane) {
            input_a[lane] = 2000U * card + 257U * slot +
                            31U * round + 3U * lane;
            input_b[lane] = 17U * card + 11U * slot +
                            13U * round + 5U * lane;
        }
        if (copy(create.handle, bo[0], input_a, TU_BO_COPY_H2D) != TU_UAPI_OK ||
            copy(create.handle, bo[1], input_b, TU_BO_COPY_H2D) != TU_UAPI_OK)
            return 5;
        for (TuU32 image = 0; image < 2; ++image) {
            if (launch(create.handle, function_handle[image]) != TU_UAPI_OK ||
                copy(create.handle, bo[2], output,
                     TU_BO_COPY_D2H) != TU_UAPI_OK)
                return 6;
            for (TuU32 lane = 0; lane < WORDS; ++lane) {
                TuU32 expected = input_a[lane] + input_b[lane];
                if (image)
                    expected ^= 0x5a5U;
                if (output[lane] != expected)
                    return 7;
            }
        }
    }
    for (TuU32 image = 0; image < 2; ++image)
        if (unload(module[image]) != TU_UAPI_OK)
            return 8;
    if (launch(create.handle, function_handle[0]) != TU_UAPI_STALE)
        return 8;
    for (TuU32 index = 0; index < 3; ++index) {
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
        if (tu_gpu_request(TU_UAPI_VM_UNMAP, &unmap,
                           sizeof(unmap)) != TU_UAPI_OK ||
            tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                           sizeof(release)) != TU_UAPI_OK ||
            tu_gpu_request(TU_UAPI_BO_DESTROY, &bo_destroy,
                           sizeof(bo_destroy)) != TU_UAPI_OK)
            return 9;
    }
    header(&destroy.header, sizeof(destroy));
    destroy.handle = create.handle;
    return tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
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

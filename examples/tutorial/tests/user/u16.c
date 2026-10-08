#include "tu_userlib.h"
#include "tu_device_abi.h"

#define PAGE64K 65536ULL

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 bind(TuU64 context, TuVmBindOp *ops, TuU32 count)
{
    TuVmBind request = {0};

    header(&request.header, sizeof(request));
    request.context = context;
    request.operations = (TuU64)ops;
    request.count = count;
    return tu_gpu_request(TU_UAPI_VM_BIND, &request, sizeof(request));
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    TuContextCreate context = {0};
    TuContextDestroy destroy = {0};
    TuBoCreate bo[2] = {{0}};
    TuBoDestroy bo_destroy = {0};
    TuVaReserve va[2] = {{0}};
    TuVaRelease release = {0};
    TuVmBindOp ops[2] = {{0}};

    header(&query.header, sizeof(query));
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U))
        return 1;
    header(&context.header, sizeof(context));
    context.device = (TuU32)slot % query.count;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &context,
                       sizeof(context)) != TU_UAPI_OK)
        return 2;
    for (TuU32 i = 0; i < 2U; ++i) {
        header(&bo[i].header, sizeof(bo[i]));
        bo[i].context = context.handle;
        bo[i].bytes = PAGE64K;
        if (tu_gpu_request(TU_UAPI_BO_CREATE, &bo[i],
                           sizeof(bo[i])) != TU_UAPI_OK)
            return 3;
        header(&va[i].header, sizeof(va[i]));
        va[i].context = context.handle;
        va[i].address = 0x40000ULL + i * 2U * PAGE64K;
        va[i].bytes = PAGE64K;
        if (tu_gpu_request(TU_UAPI_VA_RESERVE, &va[i],
                           sizeof(va[i])) != TU_UAPI_OK)
            return 4;
        ops[i].operation = TU_VM_BIND_MAP;
        ops[i].permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
        ops[i].address = va[i].address;
        ops[i].bytes = PAGE64K;
        ops[i].bo_handle = bo[i].handle;
    }
    if (bind(context.handle, ops, 0U) != TU_UAPI_INVALID ||
        bind(context.handle, ops, TU_VM_BIND_MAX_OPS + 1U) !=
            TU_UAPI_INVALID)
        return 5;
    if (bind(context.handle, ops, 2) != TU_UAPI_OK)
        return 6;
    ops[0].operation = TU_VM_BIND_PROTECT;
    ops[0].permissions = TU_VM_ACCESS_R;
    ops[0].bo_handle = 0;
    ops[1].operation = TU_VM_BIND_UNMAP;
    ops[1].permissions = 0;
    ops[1].bo_handle = 0;
    ops[1].reserved = 1;
    if (bind(context.handle, ops, 2) != TU_UAPI_INVALID)
        return 7; /* Late malformed entry must not publish PROTECT. */
    ops[1].reserved = 0;
    if (bind(context.handle, ops, 2) != TU_UAPI_OK)
        return 8;
    header(&release.header, sizeof(release));
    release.context = context.handle;
    release.address = va[0].address;
    release.bytes = PAGE64K;
    if (tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                       sizeof(release)) != TU_UAPI_BUSY)
        return 9;
    if (tu_user_yield() != TU_UAPI_OK)
        return 10;
    ops[0].operation = TU_VM_BIND_UNMAP;
    ops[0].permissions = 0;
    if (bind(context.handle, ops, 1) != TU_UAPI_OK)
        return 11;
    for (TuU32 i = 0; i < 2U; ++i) {
        release.address = va[i].address;
        if (tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                           sizeof(release)) != TU_UAPI_OK)
            return 12;
        header(&bo_destroy.header, sizeof(bo_destroy));
        bo_destroy.context = context.handle;
        bo_destroy.handle = bo[i].handle;
        if (tu_gpu_request(TU_UAPI_BO_DESTROY, &bo_destroy,
                           sizeof(bo_destroy)) != TU_UAPI_OK)
            return 13;
    }
    header(&destroy.header, sizeof(destroy));
    destroy.handle = context.handle;
    if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_OK)
        return 14;
    return 0;
}

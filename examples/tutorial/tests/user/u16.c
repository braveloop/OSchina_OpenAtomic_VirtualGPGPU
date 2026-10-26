#include "tu_userlib.h"
#include "tu_device_abi.h"

#define PAGE64K 65536ULL

static void tu_header(TuUapiHeader *header, TuU32 size)
{
    header->version = TU_UAPI_VERSION;
    header->size = size;
    header->reserved[0] = header->reserved[1] = 0;
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    TuContextCreate context = {0}, other = {0};
    TuContextDestroy destroy = {0};
    TuBoCreate bo = {0};
    TuBoDestroy bo_destroy = {0};
    TuVaReserve reserve = {0};
    TuVaRelease release = {0};
    TuVmMap map = {0};
    TuVmUnmap unmap = {0};

    tu_header(&query.header, sizeof(query));
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U))
        return 1;
    tu_header(&context.header, sizeof(context));
    context.device = (TuU32)slot % query.count;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &context,
                       sizeof(context)) != TU_UAPI_OK)
        return 2;
    tu_header(&other.header, sizeof(other));
    other.device = context.device;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &other,
                       sizeof(other)) != TU_UAPI_OK)
        return 3;
    tu_header(&bo.header, sizeof(bo));
    bo.context = context.handle;
    bo.bytes = 2U * PAGE64K;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &bo,
                       sizeof(bo)) != TU_UAPI_OK)
        return 4;
    tu_header(&reserve.header, sizeof(reserve));
    reserve.context = context.handle;
    reserve.address = 0x40000ULL;
    reserve.bytes = bo.bytes;
    if (tu_gpu_request(TU_UAPI_VA_RESERVE, &reserve,
                       sizeof(reserve)) != TU_UAPI_OK ||
        reserve.address != 0x40000ULL)
        return 5;
    tu_header(&map.header, sizeof(map));
    map.context = context.handle;
    map.address = reserve.address;
    map.bo_handle = bo.handle;
    map.bytes = reserve.bytes;
    map.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    if (tu_gpu_request(TU_UAPI_VM_MAP, &map,
                       sizeof(map)) != TU_UAPI_OK)
        return 6;
    tu_header(&release.header, sizeof(release));
    release.context = context.handle;
    release.address = reserve.address;
    release.bytes = reserve.bytes;
    tu_header(&bo_destroy.header, sizeof(bo_destroy));
    bo_destroy.context = context.handle;
    bo_destroy.handle = bo.handle;
    if (tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                       sizeof(release)) != TU_UAPI_BUSY ||
        tu_gpu_request(TU_UAPI_BO_DESTROY, &bo_destroy,
                       sizeof(bo_destroy)) != TU_UAPI_BUSY ||
        tu_gpu_request(TU_UAPI_VM_MAP, &map,
                       sizeof(map)) != TU_UAPI_BUSY)
        return 7;
    if (tu_user_yield() != TU_UAPI_OK)
        return 8;
    map.context = other.handle;
    if (tu_gpu_request(TU_UAPI_VM_MAP, &map,
                       sizeof(map)) != TU_UAPI_STALE)
        return 9;
    map.context = context.handle;
    map.permissions = 0;
    if (tu_gpu_request(TU_UAPI_VM_MAP, &map,
                       sizeof(map)) != TU_UAPI_INVALID)
        return 10;
    map.permissions = TU_VM_ACCESS_R;
    map.bo_offset = PAGE64K;
    if (tu_gpu_request(TU_UAPI_VM_MAP, &map,
                       sizeof(map)) != TU_UAPI_INVALID)
        return 11;
    map.bo_offset = 0;
    map.bytes = PAGE64K;
    if (tu_gpu_request(TU_UAPI_VM_MAP, &map,
                       sizeof(map)) != TU_UAPI_INVALID)
        return 12;
    if (slot == 1)
        return 0; /* Exit with a live mapping; owner cleanup must quiet it. */
    tu_header(&unmap.header, sizeof(unmap));
    unmap.context = context.handle;
    unmap.address = reserve.address;
    unmap.bytes = reserve.bytes;
    if (tu_gpu_request(TU_UAPI_VM_UNMAP, &unmap,
                       sizeof(unmap)) != TU_UAPI_OK)
        return 13;
    if (tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                       sizeof(release)) != TU_UAPI_OK ||
        tu_gpu_request(TU_UAPI_BO_DESTROY, &bo_destroy,
                       sizeof(bo_destroy)) != TU_UAPI_OK)
        return 14;
    tu_header(&destroy.header, sizeof(destroy));
    destroy.handle = context.handle;
    if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_OK)
        return 15;
    destroy.handle = other.handle;
    if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_OK)
        return 16;
    return 0;
}

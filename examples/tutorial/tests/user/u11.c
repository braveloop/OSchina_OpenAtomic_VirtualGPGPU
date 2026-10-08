#include "tu_userlib.h"

static TuDeviceQuery query;
static TuContextCreate create;
static TuContextInfo info;
static TuContextDestroy destroy;

int main(int slot)
{
    TuU64 first, second;
    TuU32 count, device;

    if (slot < 0 || slot > 1)
        return 1;
    query.header.version = TU_UAPI_VERSION;
    query.header.size = sizeof(query);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK)
        return 2;
    count = query.count;
    if (count != 1U && count != 6U)
        return 3;
    device = (TuU32)slot % count;
    create.header.version = TU_UAPI_VERSION;
    create.header.size = sizeof(create);
    create.device = device;
    create.flags = 1U;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &create,
                       sizeof(create)) != TU_UAPI_INVALID)
        return 4;
    create.flags = 0;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &create,
                       sizeof(create)) != TU_UAPI_OK || !create.handle)
        return 5;
    first = create.handle;
    if (tu_user_yield() != TU_UAPI_OK)
        return 6;
    info.header.version = TU_UAPI_VERSION;
    info.header.size = sizeof(info);
    info.handle = first;
    if (tu_gpu_request(TU_UAPI_CONTEXT_INFO, &info,
                       sizeof(info)) != TU_UAPI_OK ||
        info.device != device || info.state != TU_CONTEXT_ACTIVE)
        return 7;
    info.device = 0;
    info.state = 0;
    info.device_generation = 0;
    info.handle = first + (1ULL << 32);
    if (tu_gpu_request(TU_UAPI_CONTEXT_INFO, &info,
                       sizeof(info)) != TU_UAPI_STALE)
        return 8;
    destroy.header.version = TU_UAPI_VERSION;
    destroy.header.size = sizeof(destroy);
    destroy.handle = first;
    if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_OK ||
        tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_STALE)
        return 9;
    create.handle = 0;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &create,
                       sizeof(create)) != TU_UAPI_OK ||
        create.handle == first)
        return 10;
    second = create.handle;
    info.handle = first;
    if (tu_gpu_request(TU_UAPI_CONTEXT_INFO, &info,
                       sizeof(info)) != TU_UAPI_STALE)
        return 11;
    destroy.handle = second;
    if (slot == 0 &&
        tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_OK)
        return 12;
    /* Slot 1 leaves a live Context for normal Task-exit cleanup. */
    return 0;
}

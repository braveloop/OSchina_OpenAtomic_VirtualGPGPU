#include "tu_userlib.h"

static volatile TuU64 witness;

static const TuContextCreate readonly_driver_create = {
    .header = {.version = TU_UAPI_VERSION,
               .size = sizeof(TuContextCreate)},
    .device = 0U,
};

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 create(TuU64 operation, TuU32 device, TuU64 *handle)
{
    TuContextCreate request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.device = device;
    status = tu_gpu_request(operation, &request, sizeof(request));
    if (status == TU_UAPI_OK)
        *handle = request.handle;
    return status;
}

static TuS64 current(TuU64 operation, TuU64 input, TuU64 *output)
{
    TuCurrent request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.handle = input;
    status = tu_gpu_request(operation, &request, sizeof(request));
    if (status == TU_UAPI_OK && output)
        *output = request.handle;
    return status;
}

static TuS64 destroy(TuU64 handle)
{
    TuContextDestroy request = {0};

    header(&request.header, sizeof(request));
    request.handle = handle;
    return tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &request,
                          sizeof(request));
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    TuU64 old = 0, driver = 0, nested = 0, exiting = 0;
    TuU64 seen = ~0ULL;
    TuU32 card;

    if (witness)
        return 1;
    witness = 0x180000U + (TuU32)slot;
    header(&query.header, sizeof(query));
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U))
        return 2;
    card = (TuU32)slot % query.count;
    if (current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != 0 ||
        current(TU_UAPI_CONTEXT_POP, 0, &seen) != TU_UAPI_NOT_READY)
        return 3;
    if (create(TU_UAPI_CONTEXT_CREATE, card, &old) != TU_UAPI_OK ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != 0 ||
        create(TU_UAPI_DRIVER_CONTEXT_CREATE, card,
               &driver) != TU_UAPI_OK ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != driver)
        return 4;
    if (create(TU_UAPI_CONTEXT_CREATE, card, &nested) != TU_UAPI_OK ||
        current(TU_UAPI_CONTEXT_PUSH, nested, 0) != TU_UAPI_OK ||
        tu_user_yield() != TU_UAPI_OK ||
        witness != 0x180000U + (TuU32)slot ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != nested)
        return 5;
    for (TuU32 i = 0; i < 6U; ++i)
        if (current(TU_UAPI_CONTEXT_PUSH, nested, 0) != TU_UAPI_OK)
            return 6;
    if (current(TU_UAPI_CONTEXT_PUSH, nested, 0) !=
            TU_UAPI_NO_MEMORY ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != nested)
        return 7;
    for (TuU32 i = 0; i < 6U; ++i)
        if (current(TU_UAPI_CONTEXT_POP, 0, &seen) != TU_UAPI_OK ||
            seen != nested)
            return 8;
    if (current(TU_UAPI_CONTEXT_POP, 0, &seen) != TU_UAPI_OK ||
        seen != nested ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != driver ||
        current(TU_UAPI_CONTEXT_SET, nested, 0) != TU_UAPI_OK ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != nested)
        return 9;
    if (current(TU_UAPI_CONTEXT_SET, 0, 0) != TU_UAPI_OK ||
        current(TU_UAPI_CONTEXT_SET, 0, 0) != TU_UAPI_OK ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != 0 ||
        current(TU_UAPI_CONTEXT_PUSH, driver, 0) != TU_UAPI_OK ||
        destroy(driver) != TU_UAPI_OK ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != 0)
        return 10;
    if (destroy(nested) != TU_UAPI_OK ||
        destroy(old) != TU_UAPI_OK ||
        current(TU_UAPI_CONTEXT_PUSH, nested, 0) != TU_UAPI_STALE ||
        current(TU_UAPI_CONTEXT_SET, ~0ULL, 0) != TU_UAPI_STALE)
        return 11;
    if (tu_gpu_request(TU_UAPI_DRIVER_CONTEXT_CREATE,
                       (void *)(TuU64)&readonly_driver_create,
                       sizeof(readonly_driver_create)) != TU_UAPI_FAULT ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != 0)
        return 12;
    if (create(TU_UAPI_DRIVER_CONTEXT_CREATE, card,
               &exiting) != TU_UAPI_OK ||
        current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
        seen != exiting)
        return 13;
    /* EXIT clears the borrowed stack then reclaims the live Context object. */
    return 0;
}

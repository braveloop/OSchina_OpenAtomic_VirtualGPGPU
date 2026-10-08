#include "tu_userlib.h"

#define PAGE64K 65536ULL

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = 0;
    value->reserved[1] = 0;
}

static TuS64 reserve(TuU64 context, TuU64 requested, TuU64 bytes,
                     TuU64 *result)
{
    TuVaReserve request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.context = context;
    request.address = requested;
    request.bytes = bytes;
    status = tu_gpu_request(TU_UAPI_VA_RESERVE, &request, sizeof(request));
    if (status == TU_UAPI_OK && result)
        *result = request.address;
    return status;
}

static TuS64 release(TuU64 context, TuU64 address, TuU64 bytes)
{
    TuVaRelease request = {0};

    header(&request.header, sizeof(request));
    request.context = context;
    request.address = address;
    request.bytes = bytes;
    return tu_gpu_request(TU_UAPI_VA_RELEASE, &request, sizeof(request));
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    TuContextCreate first = {0}, second = {0};
    TuContextDestroy destroy = {0};
    TuVaReserve malformed = {0};
    TuU64 exact_a = 0, exact_b = 0, adjacent = 0, automatic = 0;
    TuU32 device;

    header(&query.header, sizeof(query));
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U))
        return 1;
    device = (TuU32)slot % query.count;
    header(&first.header, sizeof(first));
    first.device = device;
    header(&second.header, sizeof(second));
    second.device = device;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &first,
                       sizeof(first)) != TU_UAPI_OK ||
        tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &second,
                       sizeof(second)) != TU_UAPI_OK)
        return 2;
    if (reserve(first.handle, 0x20000ULL, PAGE64K,
                &exact_a) != TU_UAPI_OK || exact_a != 0x20000ULL ||
        reserve(second.handle, 0x20000ULL, PAGE64K,
                &exact_b) != TU_UAPI_OK || exact_b != exact_a)
        return 3;
    if (reserve(first.handle, exact_a, PAGE64K,
                (TuU64 *)0) != TU_UAPI_INVALID ||
        reserve(first.handle, 0x30000ULL, PAGE64K,
                &adjacent) != TU_UAPI_OK || adjacent != 0x30000ULL)
        return 4;
    if (tu_user_yield() != TU_UAPI_OK)
        return 5;
    if (reserve(first.handle, 0, PAGE64K,
                &automatic) != TU_UAPI_OK || automatic != 0x10000ULL ||
        release(first.handle, automatic, PAGE64K) != TU_UAPI_OK ||
        reserve(first.handle, 0, PAGE64K,
                &automatic) != TU_UAPI_OK || automatic != 0x10000ULL ||
        release(first.handle, automatic, PAGE64K) != TU_UAPI_OK)
        return 6;
    header(&destroy.header, sizeof(destroy));
    destroy.handle = first.handle;
    if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_BUSY)
        return 7;
    if (reserve(first.handle, 0, 0, (TuU64 *)0) != TU_UAPI_INVALID ||
        reserve(first.handle, 0x18000ULL, PAGE64K,
                (TuU64 *)0) != TU_UAPI_INVALID ||
        reserve(first.handle, 0x10000ULL, PAGE64K - 1U,
                (TuU64 *)0) != TU_UAPI_INVALID ||
        reserve(first.handle, 0xffff0000ULL, 2U * PAGE64K,
                (TuU64 *)0) != TU_UAPI_INVALID ||
        reserve(first.handle, ~(TuU64)0, PAGE64K,
                (TuU64 *)0) != TU_UAPI_INVALID)
        return 8;
    header(&malformed.header, sizeof(malformed));
    malformed.context = first.handle;
    malformed.address = 0x50000ULL;
    malformed.bytes = PAGE64K;
    malformed.flags = 1;
    if (tu_gpu_request(TU_UAPI_VA_RESERVE, &malformed,
                       sizeof(malformed)) != TU_UAPI_INVALID)
        return 8;
    malformed.flags = 0;
    malformed.reserved = 1;
    if (tu_gpu_request(TU_UAPI_VA_RESERVE, &malformed,
                       sizeof(malformed)) != TU_UAPI_INVALID)
        return 8;
    malformed.reserved = 0;
    if (tu_gpu_request(TU_UAPI_VA_RESERVE, &malformed,
                       sizeof(malformed) - 1U) != TU_UAPI_INVALID ||
        reserve(first.handle, 0xffff0000ULL, PAGE64K,
                &automatic) != TU_UAPI_OK ||
        automatic != 0xffff0000ULL ||
        release(first.handle, automatic, PAGE64K) != TU_UAPI_OK)
        return 8;
    if (release(first.handle, exact_a, 2U * PAGE64K) != TU_UAPI_INVALID ||
        release(first.handle, exact_a + PAGE64K / 2U,
                PAGE64K) != TU_UAPI_INVALID ||
        release(first.handle, exact_a, PAGE64K / 2U) != TU_UAPI_INVALID)
        return 9;
    if (release(first.handle, exact_a, PAGE64K) != TU_UAPI_OK ||
        release(first.handle, exact_a, PAGE64K) != TU_UAPI_INVALID ||
        release(first.handle, adjacent, PAGE64K) != TU_UAPI_OK)
        return 10;
    if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_OK)
        return 11;
    if (slot == 0) {
        if (release(second.handle, exact_b, PAGE64K) != TU_UAPI_OK)
            return 12;
        destroy.handle = second.handle;
        if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &destroy,
                           sizeof(destroy)) != TU_UAPI_OK)
            return 13;
    }
    /* Slot 1 exits with a live reservation and Context for owner cleanup. */
    return 0;
}

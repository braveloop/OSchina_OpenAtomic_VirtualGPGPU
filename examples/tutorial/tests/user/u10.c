#include "tu_userlib.h"

static TuDeviceQuery query;
static volatile TuU32 task_witness;
static _Alignas(4096) unsigned char crossing_pages[8192];
static const TuDeviceQuery read_only_query = {
    .header = { .version = TU_UAPI_VERSION,
                .size = sizeof(TuDeviceQuery) },
    .ordinal = 0,
};
extern unsigned char __user_image_end[];

static void tu_query_input(TuDeviceQuery *request, TuU32 ordinal)
{
    request->header.version = TU_UAPI_VERSION;
    request->header.size = sizeof(*request);
    request->header.reserved[0] = 0;
    request->header.reserved[1] = 0;
    request->ordinal = ordinal;
    request->count = 0;
    request->device_version = 0;
    request->caps = 0;
    request->vram_bytes = 0;
}

static int tu_invalid_unchanged(TuDeviceQuery *request)
{
    unsigned char before[sizeof(*request)];
    const volatile unsigned char *now =
        (const volatile unsigned char *)request;

    for (TuU32 index = 0; index < sizeof(*request); ++index)
        before[index] = now[index];
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, request,
                       sizeof(*request)) != TU_UAPI_INVALID)
        return -1;
    for (TuU32 index = 0; index < sizeof(*request); ++index) {
        if (now[index] != before[index])
            return -1;
    }
    return 0;
}

static int tu_bad_query_inputs(TuU32 count)
{
    for (TuU32 item = 0; item < 9U; ++item) {
        tu_query_input(&query, 0U);
        switch (item) {
        case 0: query.header.version = 2U; break;
        case 1: query.header.size = sizeof(query) - 1U; break;
        case 2: query.header.reserved[0] = 1U; break;
        case 3: query.header.reserved[1] = 1U; break;
        case 4: query.count = 1U; break;
        case 5: query.device_version = 1U; break;
        case 6: query.caps = 1U; break;
        case 7: query.vram_bytes = 1U; break;
        case 8: query.ordinal = count; break;
        }
        if (tu_invalid_unchanged(&query) != 0)
            return -1;
    }
    return 0;
}

static int tu_ro_and_page_boundaries(TuU32 count)
{
    unsigned char before[sizeof(read_only_query)];
    const volatile unsigned char *ro =
        (const volatile unsigned char *)&read_only_query;
    TuDeviceQuery *cross =
        (TuDeviceQuery *)(crossing_pages + 4096U - 24U);
    volatile TuU32 *tail =
        (volatile TuU32 *)(__user_image_end - 24U);

    for (TuU32 index = 0; index < sizeof(before); ++index)
        before[index] = ro[index];
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY,
                       (void *)(unsigned long)&read_only_query,
                       sizeof(read_only_query)) != TU_UAPI_FAULT)
        return -1;
    for (TuU32 index = 0; index < sizeof(before); ++index) {
        if (ro[index] != before[index])
            return -1;
    }
    tu_query_input(cross, 0U);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, cross,
                       sizeof(*cross)) != TU_UAPI_OK ||
        cross->count != count || cross->caps ||
        cross->device_version != (0x54550000U | TU_STAGE) ||
        cross->vram_bytes != (1ULL << 32))
        return -1;
    tail[0] = TU_UAPI_VERSION;
    tail[1] = sizeof(TuDeviceQuery);
    tail[2] = 0;
    tail[3] = 0;
    tail[4] = 0;
    tail[5] = 0;
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, (void *)tail,
                       sizeof(TuDeviceQuery)) != TU_UAPI_FAULT)
        return -1;
    if (tail[0] != TU_UAPI_VERSION ||
        tail[1] != sizeof(TuDeviceQuery) ||
        tail[2] || tail[3] || tail[4] || tail[5])
        return -1;
    return 0;
}

int main(int slot)
{
    TuU32 count;

    if (slot < 0 || slot > 1 || task_witness)
        return 1;
    if (tu_gpu_request(99U, &query, sizeof(query)) !=
        TU_UAPI_NOT_SUPPORTED ||
        tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query) - 1U) != TU_UAPI_INVALID ||
        tu_gpu_request(TU_UAPI_DEVICE_QUERY, (void *)0,
                       sizeof(query)) != TU_UAPI_FAULT)
        return 2;
    tu_query_input(&query, 0U);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK)
        return 3;
    count = query.count;
    if ((count != 1U && count != 6U) ||
        query.device_version != (0x54550000U | TU_STAGE) ||
        query.caps || query.vram_bytes != (1ULL << 32))
        return 4;
    for (TuU32 ordinal = 1U; ordinal < count; ++ordinal) {
        tu_query_input(&query, ordinal);
        if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                           sizeof(query)) != TU_UAPI_OK ||
            query.count != count ||
            query.device_version != (0x54550000U | TU_STAGE) ||
            query.caps || query.vram_bytes != (1ULL << 32))
            return 5;
    }
    if (tu_bad_query_inputs(count) != 0 ||
        tu_ro_and_page_boundaries(count) != 0)
        return 6;
    task_witness = 0x53000000U | (TuU32)slot;
    if (tu_user_yield() != TU_UAPI_OK ||
        task_witness != (0x53000000U | (TuU32)slot))
        return 7;
    tu_query_input(&query, (TuU32)slot % count);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        query.count != count ||
        query.device_version != (0x54550000U | TU_STAGE) ||
        query.caps || query.vram_bytes != (1ULL << 32))
        return 8;
    return 0;
}

#include "transport.h"

#define TAIL_BYTES (4096U + 37U)

_Alignas(4096) static unsigned char pages[4][TU_TRANSPORT_PAGE];
static TuTransport transport;

static TuU32 cards(void)
{
    TuDeviceQuery query = {0};

    query.header.version = TU_UAPI_VERSION;
    query.header.size = sizeof(query);
    return tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                          sizeof(query)) == TU_UAPI_OK ? query.count : 0;
}

static unsigned char pattern(TuU32 index, int slot)
{
    return (unsigned char)(0x42U + (TuU32)slot * 13U + index * 7U +
                           (index >> 8));
}

int main(int slot)
{
    TuRuntimeBuffer source = {0}, target = {0};
    TuU32 target_card = cards() == 6U ? 1U : 0U;

    if (tu_user_yield() != TU_UAPI_OK)
        return 9;
    if (cards() != 1U && cards() != 6U)
        return 1;
    for (TuU32 i = 0; i < TU_TRANSPORT_PAGE; ++i) {
        pages[0][i] = pattern(i, slot);
        pages[1][i] = 0xa5U;
    }
    if (tu_runtime_set_device(0U) != TU_UAPI_OK ||
        tu_runtime_malloc(TU_TRANSPORT_PAGE, &source) != TU_UAPI_OK ||
        tu_runtime_copy(&source, 0U, pages[0], TU_TRANSPORT_PAGE,
                         TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transport_endpoint(&transport, 0U, 0U, &source) != TU_UAPI_OK ||
        tu_runtime_set_device(target_card) != TU_UAPI_OK ||
        tu_runtime_malloc(TU_TRANSPORT_PAGE, &target) != TU_UAPI_OK ||
        tu_runtime_copy(&target, 0U, pages[1], TU_TRANSPORT_PAGE,
                         TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transport_endpoint(&transport, 1U, target_card,
                               &target) != TU_UAPI_OK)
        return 2;
    for (TuU32 i = 0; i < TU_TRANSPORT_SLOTS; ++i)
        if (tu_transport_window(&transport, i, pages[i]) != TU_UAPI_OK)
            return 3;
    if (tu_transport_post(&transport, 0U, 0U, 1U,
                           TAIL_BYTES) != TU_UAPI_OK ||
        tu_transport_post(&transport, 0U, 0U, 1U,
                           TAIL_BYTES) != TU_UAPI_BUSY ||
        tu_transport_unregister(&transport, 0U) != TU_UAPI_BUSY ||
        tu_transport_progress(&transport, 0U) != TU_UAPI_OK ||
        tu_transport_complete(&transport, 0U) != TU_UAPI_OK ||
        tu_runtime_set_device(target_card) != TU_UAPI_OK ||
        tu_runtime_copy(&target, 0U, pages[1], TU_TRANSPORT_PAGE,
                         TU_BO_COPY_D2H) != TU_UAPI_OK)
        return 4;
    for (TuU32 i = 0; i < TU_TRANSPORT_PAGE; ++i)
        if (pages[1][i] != (i < TAIL_BYTES ? pattern(i, slot) : 0xa5U))
            return 5;
    if (tu_transport_post(&transport, 2U, 0U, 1U, 32U) != TU_UAPI_OK ||
        tu_transport_abort(&transport, 2U) != TU_UAPI_OK ||
        tu_transport_abort(&transport, 2U) != TU_UAPI_OK)
        return 6;
    for (TuU32 i = 0; i < TU_TRANSPORT_SLOTS; ++i)
        if (tu_transport_unregister(&transport, i) != TU_UAPI_OK)
            return 7;
    if (tu_runtime_set_device(target_card) != TU_UAPI_OK ||
        tu_runtime_free(&target) != TU_UAPI_OK ||
        tu_runtime_set_device(0U) != TU_UAPI_OK ||
        tu_runtime_free(&source) != TU_UAPI_OK)
        return 8;
    return 0;
}

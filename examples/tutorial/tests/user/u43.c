#include "transport.h"

#define EXCHANGE_BYTES (4096U + 43U)

_Alignas(4096) static unsigned char pages[4][TU_TRANSPORT_PAGE];
static TuTransport transport;
static TuRuntimeBuffer source[6], target[6];
static TuU32 visits[6];

static TuU32 cards(void)
{
    TuDeviceQuery query = {0};

    query.header.version = TU_UAPI_VERSION;
    query.header.size = sizeof(query);
    return tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                          sizeof(query)) == TU_UAPI_OK ? query.count : 0;
}

static unsigned char pattern(TuU32 card, TuU32 index, int slot)
{
    return (unsigned char)(0x43U + card * 19U + (TuU32)slot * 23U +
                           index * 3U + (index >> 8));
}

int main(int slot)
{
    TuU32 count = cards();
    TuU32 pairs = 0;

    if (tu_user_yield() != TU_UAPI_OK)
        return 11;
    if (count != 1U && count != 6U)
        return 1;
    for (TuU32 card = 0; card < count; ++card) {
        for (TuU32 byte = 0; byte < TU_TRANSPORT_PAGE; ++byte)
            pages[0][byte] = pattern(card, byte, slot);
        if (tu_runtime_set_device(card) != TU_UAPI_OK ||
            tu_runtime_malloc(TU_TRANSPORT_PAGE,
                               &source[card]) != TU_UAPI_OK ||
            tu_runtime_malloc(TU_TRANSPORT_PAGE,
                               &target[card]) != TU_UAPI_OK ||
            tu_runtime_copy(&source[card], 0U, pages[0],
                             TU_TRANSPORT_PAGE,
                             TU_BO_COPY_H2D) != TU_UAPI_OK ||
            tu_transport_endpoint(&transport, card, card,
                                   &source[card]) != TU_UAPI_OK ||
            tu_transport_endpoint(&transport, card + 6U, card,
                                   &target[card]) != TU_UAPI_OK)
            return 2;
    }
    for (TuU32 i = 0; i < TU_TRANSPORT_SLOTS; ++i)
        if (tu_transport_window(&transport, i, pages[i]) != TU_UAPI_OK)
            return 3;
    for (TuU32 dst = 0; dst < count; ++dst) {
        for (TuU32 src = 0; src < count; ++src) {
            if (src == dst)
                continue;
            TuU32 slot_id = pairs % TU_TRANSPORT_SLOTS;

            if (visits[dst] & (1U << src) ||
                tu_transport_post(&transport, slot_id, src, dst + 6U,
                                   EXCHANGE_BYTES) != TU_UAPI_OK ||
                tu_transport_progress(&transport, slot_id) != TU_UAPI_OK ||
                tu_transport_complete(&transport, slot_id) != TU_UAPI_OK ||
                tu_runtime_set_device(dst) != TU_UAPI_OK ||
                tu_runtime_copy(&target[dst], 0U, pages[slot_id],
                                 EXCHANGE_BYTES,
                                 TU_BO_COPY_D2H) != TU_UAPI_OK)
                return 4;
            for (TuU32 byte = 0; byte < EXCHANGE_BYTES; ++byte)
                if (pages[slot_id][byte] != pattern(src, byte, slot))
                    return 5;
            visits[dst] |= 1U << src;
            ++pairs;
        }
    }
    if (count == 1U) {
        if (tu_transport_post(&transport, 0U, 0U, 6U,
                               EXCHANGE_BYTES) != TU_UAPI_OK ||
            tu_transport_progress(&transport, 0U) != TU_UAPI_OK ||
            tu_transport_complete(&transport, 0U) != TU_UAPI_OK)
            return 6;
        pairs = 1U;
    } else {
        for (TuU32 dst = 0; dst < count; ++dst)
            if (visits[dst] != ((1U << count) - 1U) - (1U << dst))
                return 7;
        if (pairs != 30U)
            return 8;
    }
    for (TuU32 i = 0; i < TU_TRANSPORT_SLOTS; ++i)
        if (tu_transport_unregister(&transport, i) != TU_UAPI_OK)
            return 9;
    for (TuU32 card = 0; card < count; ++card)
        if (tu_runtime_set_device(card) != TU_UAPI_OK ||
            tu_runtime_free(&target[card]) != TU_UAPI_OK ||
            tu_runtime_free(&source[card]) != TU_UAPI_OK)
            return 10;
    return 0;
}

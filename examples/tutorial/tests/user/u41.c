#include "transport.h"

_Alignas(4096) static unsigned char page[TU_TRANSPORT_PAGE];
static TuTransport transport;
static TuRuntimeBuffer buffer[6];

static TuU32 cards(void)
{
    TuDeviceQuery query = {0};

    query.header.version = TU_UAPI_VERSION;
    query.header.size = sizeof(query);
    return tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                          sizeof(query)) == TU_UAPI_OK ? query.count : 0;
}

int main(int slot)
{
    TuU32 count = cards();

    if (tu_user_yield() != TU_UAPI_OK)
        return 5;
    if (!count || count > 6U ||
        tu_transport_window(&transport, 4U, page) != TU_UAPI_INVALID ||
        tu_transport_window(&transport, 0U, page + 1U) != TU_UAPI_INVALID)
        return 1;
    for (TuU32 card = 0; card < count; ++card) {
        if (tu_runtime_set_device(card) != TU_UAPI_OK ||
            tu_runtime_malloc(TU_TRANSPORT_PAGE, &buffer[card]) != TU_UAPI_OK ||
            tu_transport_endpoint(&transport, card, card,
                                   &buffer[card]) != TU_UAPI_OK ||
            tu_transport_endpoint(&transport, card, (card + 1U) % count,
                                   &buffer[card]) !=
                (count == 1U ? TU_UAPI_OK : TU_UAPI_STALE))
            return 2;
    }
    if (tu_transport_window(&transport, 0U, page) != TU_UAPI_OK ||
        tu_transport_window(&transport, 0U, page) != TU_UAPI_BUSY ||
        tu_transport_unregister(&transport, 0U) != TU_UAPI_OK ||
        tu_transport_unregister(&transport, 0U) != TU_UAPI_STALE)
        return 3;
    for (TuU32 card = 0; card < count; ++card)
        if (tu_runtime_set_device(card) != TU_UAPI_OK ||
            tu_runtime_free(&buffer[card]) != TU_UAPI_OK)
            return 4;
    (void)slot;
    return 0;
}

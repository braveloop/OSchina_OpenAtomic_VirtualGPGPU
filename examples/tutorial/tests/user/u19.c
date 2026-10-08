#include "runtime.h"

static volatile TuU64 witness;
static unsigned char input[96], output[96];

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = 0;
    value->reserved[1] = 0;
}

static TuS64 driver_create(TuU32 device, TuU64 *handle)
{
    TuContextCreate request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.device = device;
    status = tu_gpu_request(TU_UAPI_DRIVER_CONTEXT_CREATE, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK)
        *handle = request.handle;
    return status;
}

static TuS64 current(TuU32 operation, TuU64 input_handle,
                     TuU64 *output_handle)
{
    TuCurrent request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.handle = input_handle;
    status = tu_gpu_request(operation, &request, sizeof(request));
    if (status == TU_UAPI_OK && output_handle)
        *output_handle = request.handle;
    return status;
}

static TuS64 primary_retain(TuU32 device, TuU64 *handle)
{
    TuPrimaryRetain request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.device = device;
    status = tu_gpu_request(TU_UAPI_PRIMARY_RETAIN, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK)
        *handle = request.handle;
    return status;
}

static TuS64 primary_device(TuU32 operation, TuU32 device)
{
    TuPrimaryDevice request = {0};

    header(&request.header, sizeof(request));
    request.device = device;
    return tu_gpu_request(operation, &request, sizeof(request));
}

static TuS64 destroy(TuU64 handle)
{
    TuContextDestroy request = {0};

    header(&request.header, sizeof(request));
    request.handle = handle;
    return tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &request,
                          sizeof(request));
}

static TuS64 primary_state(TuU32 device, TuPrimaryState *state)
{
    TuPrimaryState request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.device = device;
    status = tu_gpu_request(TU_UAPI_PRIMARY_STATE, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        state->header.version = request.header.version;
        state->header.size = request.header.size;
        state->header.reserved[0] = request.header.reserved[0];
        state->header.reserved[1] = request.header.reserved[1];
        state->device = request.device;
        state->flags = request.flags;
        state->active = request.active;
        state->retain_count = request.retain_count;
        state->handle = request.handle;
        state->resource_epoch = request.resource_epoch;
    }
    return status;
}

static int transfer_values(TuRuntimeBuffer *buffer, int slot, TuU32 round)
{
    for (TuU32 i = 0; i < sizeof(input); ++i) {
        input[i] = (unsigned char)(slot * 31 + round * 7U + i);
        output[i] = 0;
    }
    if (tu_runtime_copy(buffer, 0, input, sizeof(input),
                        TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_runtime_copy(buffer, 0, output, sizeof(output),
                        TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < sizeof(input); ++i)
        if (output[i] != input[i])
            return -1;
    return 0;
}

static int verify_values(TuRuntimeBuffer *buffer, int slot, TuU32 round)
{
    for (TuU32 i = 0; i < sizeof(output); ++i)
        output[i] = 0;
    if (tu_runtime_copy(buffer, 0, output, sizeof(output),
                        TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < sizeof(output); ++i)
        if (output[i] !=
            (unsigned char)(slot * 31 + round * 7U + i))
            return -1;
    return 0;
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    TuRuntimeResolve default_resolved;
    TuRuntimeBuffer default_buffer = {0};
    TuPrimaryState default_state = {0};
    TuU64 implicit_primary = 0;

    if (witness)
        return 1;
    witness = 0x1900U + (TuU32)slot;
    header(&query.header, sizeof(query));
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U))
        return 2;
    /* With an empty stack, a real BO transfer selects device-0 Primary. */
    if (tu_runtime_malloc(65536U, &default_buffer) != TU_UAPI_OK ||
        tu_runtime_resolve(&default_resolved) != TU_UAPI_OK ||
        default_resolved.device != 0U ||
        default_resolved.context != default_buffer.context ||
        transfer_values(&default_buffer, slot, 0U) != 0 ||
        tu_runtime_free(&default_buffer) != TU_UAPI_OK ||
        primary_state(0U, &default_state) != TU_UAPI_OK ||
        !default_state.active || default_state.retain_count ||
        default_state.handle != default_resolved.context ||
        current(TU_UAPI_CONTEXT_SET, 0, 0) != TU_UAPI_OK)
        return 2;
    implicit_primary = default_state.handle;
    for (TuU32 card = 0; card < query.count; ++card) {
        TuPrimaryState state = {0};
        TuRuntimeResolve resolved;
        TuRuntimeBuffer regular_buffer = {0};
        TuRuntimeBuffer old_primary_buffer = {0};
        TuRuntimeBuffer new_primary_buffer = {0};
        TuU64 regular = 0, primary = 0, spare = 0;
        TuU64 seen = 0, repeated = 0;
        TuU64 old_epoch, saved_epoch;
        TuU32 regular_round = card * 8U + 1U;
        TuU32 old_primary_round = card * 8U + 2U;
        TuU32 new_primary_round = card * 8U + 3U;

        /* Phase A: both Task images retain live BOs before either resets. */
        if (driver_create(card, &regular) != TU_UAPI_OK ||
            tu_runtime_resolve(&resolved) != TU_UAPI_OK ||
            resolved.context != regular ||
            tu_runtime_malloc(65536U, &regular_buffer) != TU_UAPI_OK ||
            transfer_values(&regular_buffer, slot, regular_round) != 0 ||
            primary_device(TU_UAPI_PRIMARY_RELEASE, card) != TU_UAPI_STALE)
            return 3;
        if (primary_retain(card, &primary) != TU_UAPI_OK ||
            !primary || primary == regular ||
            (card == 0U && primary != implicit_primary) ||
            current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
            seen != regular ||
            primary_retain(card, &repeated) != TU_UAPI_OK ||
            repeated != primary ||
            primary_state(card, &state) != TU_UAPI_OK ||
            state.active != 1U || state.retain_count != 2U ||
            state.handle != primary)
            return 4;
        saved_epoch = state.resource_epoch;
        if (destroy(primary) != TU_UAPI_NOT_SUPPORTED ||
            primary_state(card, &state) != TU_UAPI_OK ||
            state.active != 1U || state.retain_count != 2U ||
            state.handle != primary || state.resource_epoch != saved_epoch ||
            current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
            seen != regular)
            return 4;
        if (tu_runtime_set_device(card) != TU_UAPI_OK ||
            current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
            seen != primary ||
            tu_runtime_set_device(card) != TU_UAPI_OK ||
            primary_state(card, &state) != TU_UAPI_OK ||
            state.retain_count != 2U ||
            tu_runtime_malloc(65536U, &old_primary_buffer) != TU_UAPI_OK ||
            transfer_values(&old_primary_buffer, slot,
                            old_primary_round) != 0 ||
            tu_user_yield() != TU_UAPI_OK ||
            witness != 0x1900U + (TuU32)slot)
            return 5;

        /* Phase B: read original data after the peer has finished setup. */
        if (verify_values(&old_primary_buffer, slot,
                          old_primary_round) != 0 ||
            current(TU_UAPI_CONTEXT_SET, regular, 0) != TU_UAPI_OK ||
            verify_values(&regular_buffer, slot, regular_round) != 0 ||
            current(TU_UAPI_CONTEXT_SET, primary, 0) != TU_UAPI_OK)
            return 6;
        old_epoch = state.resource_epoch;
        if (primary_device(TU_UAPI_PRIMARY_RESET, card) != TU_UAPI_OK ||
            primary_state(card, &state) != TU_UAPI_OK ||
            state.handle != primary || state.active ||
            state.retain_count != 2U ||
            state.resource_epoch != old_epoch + 1U ||
            current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
            seen != primary)
            return 7;
        {
            TuBoCreate blocked = {0};

            header(&blocked.header, sizeof(blocked));
            blocked.context = primary;
            blocked.bytes = 65536U;
            if (tu_gpu_request(TU_UAPI_BO_CREATE, &blocked,
                               sizeof(blocked)) != TU_UAPI_NOT_READY ||
                blocked.handle)
                return 8;
        }
        if (current(TU_UAPI_CONTEXT_POP, 0, &seen) != TU_UAPI_OK ||
            seen != primary ||
            current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK || seen ||
            current(TU_UAPI_CONTEXT_PUSH, primary, 0) != TU_UAPI_OK ||
            primary_state(card, &state) != TU_UAPI_OK ||
            state.active || state.handle != primary ||
            state.retain_count != 2U ||
            state.resource_epoch != old_epoch + 1U ||
            tu_runtime_resolve(&resolved) != TU_UAPI_OK ||
            resolved.device != card || resolved.context != primary ||
            resolved.resource_epoch != old_epoch + 1U ||
            current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
            seen != primary ||
            primary_state(card, &state) != TU_UAPI_OK ||
            state.active != 1U ||
            state.resource_epoch != old_epoch + 1U ||
            tu_runtime_malloc(65536U, &new_primary_buffer) != TU_UAPI_OK ||
            transfer_values(&new_primary_buffer, slot,
                            new_primary_round) != 0 ||
            tu_runtime_copy(&old_primary_buffer, 0, output,
                            sizeof(output), TU_BO_COPY_D2H) != TU_UAPI_STALE)
            return 9;
        if (primary_device(TU_UAPI_PRIMARY_RELEASE, card) != TU_UAPI_OK ||
            primary_device(TU_UAPI_PRIMARY_RELEASE, card) != TU_UAPI_OK ||
            primary_device(TU_UAPI_PRIMARY_RELEASE, card) != TU_UAPI_STALE ||
            primary_state(card, &state) != TU_UAPI_OK ||
            state.retain_count || !state.active ||
            current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
            seen != primary ||
            tu_user_yield() != TU_UAPI_OK ||
            witness != 0x1900U + (TuU32)slot)
            return 10;

        /* Phase C: peer Reset has happened; D2H must see stored data. */
        if (verify_values(&new_primary_buffer, slot,
                          new_primary_round) != 0 ||
            primary_state(card, &state) != TU_UAPI_OK ||
            state.handle != primary || state.retain_count ||
            !state.active || state.resource_epoch != old_epoch + 1U ||
            current(TU_UAPI_CONTEXT_SET, regular, 0) != TU_UAPI_OK ||
            tu_runtime_resolve(&resolved) != TU_UAPI_OK ||
            resolved.context != regular ||
            verify_values(&regular_buffer, slot, regular_round) != 0 ||
            tu_runtime_free(&regular_buffer) != TU_UAPI_OK ||
            current(TU_UAPI_CONTEXT_SET, primary, 0) != TU_UAPI_OK ||
            tu_runtime_free(&new_primary_buffer) != TU_UAPI_OK ||
            current(TU_UAPI_CONTEXT_SET, regular, 0) != TU_UAPI_OK ||
            driver_create(card, &spare) != TU_UAPI_OK ||
            destroy(regular) != TU_UAPI_OK ||
            current(TU_UAPI_CONTEXT_POP, 0, &seen) != TU_UAPI_OK ||
            seen != spare ||
            current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_STALE ||
            tu_runtime_resolve(&resolved) != TU_UAPI_STALE ||
            primary_state(card, &state) != TU_UAPI_OK ||
            state.handle != primary || state.retain_count ||
            !state.active || state.resource_epoch != old_epoch + 1U ||
            tu_runtime_set_device(card) != TU_UAPI_OK ||
            current(TU_UAPI_CONTEXT_GET, 0, &seen) != TU_UAPI_OK ||
            seen != primary ||
            destroy(spare) != TU_UAPI_OK ||
            current(TU_UAPI_CONTEXT_SET, 0, 0) != TU_UAPI_OK)
            return 11;
    }
    /* Only card_count Primary objects per Task remain for exit teardown. */
    return 0;
}

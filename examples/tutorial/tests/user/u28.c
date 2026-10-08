#include "runtime.h"
#include "tu_device_abi.h"

#define U28_PAGE 65536U
#define U28_CPU_PAGE 4096U
#define U28_WORDS 32U
#define U28_BYTES (U28_WORDS * sizeof(TuU32))

/* Failure-only exit_status decoder (decimal or hex):
 * code = 0x10000000 + card * 65536 + check * 512 + tag.
 * card is 0 for DeviceQuery/initial primary; phase 2 uses its actual card.
 * tag 0..509 means actual TuS64 status = tag - 255; 510 means the
 * captured status was outside [-255, 254]; 511 means a value mismatch.
 * Checks: 1 DeviceQuery request, 2 count; initial primary 3 stream null,
 * 4 event null, 5 stream create, 6 event create, 7 resolve, 8 device,
 * 9 context, 10 stream query, 11 event query, 12 reset, 13 stale stream,
 * 14 stale event, 15 new stream, 16 new event, 17 stream destroy,
 * 18 event destroy, 19 clear current; phase 2 20 set target device,
 * 21 target primary state, 22 target active/handle, 23 resolve,
 * 24 target identity/epoch, 25 stream query, 26 event query,
 * 27 restore device, 28 restore regular current, 29 resolve regular,
 * 30 regular identity, 31 pop other, 32 popped identity. Other one_card
 * phases retain their prior exit codes.
 */
#define U28_DIAG_BASE 0x10000000U

static int diagnostic_status(TuU32 card, TuU32 check, TuS64 actual)
{
    TuU32 tag = actual < -255 || actual > 254 ? 510U :
                  (TuU32)(actual + 255);

    return (int)(U28_DIAG_BASE + card * 65536U + check * 512U + tag);
}

static int diagnostic_mismatch(TuU32 card, TuU32 check)
{
    return (int)(U28_DIAG_BASE + card * 65536U + check * 512U + 511U);
}

#define U28_STATUS(card, check, call, expected) do { \
    TuS64 u28_actual = (call); \
    if (u28_actual != (expected)) \
        return diagnostic_status((card), (check), u28_actual); \
} while (0)
#define U28_MATCH(card, check, predicate) do { \
    if (!(predicate)) \
        return diagnostic_mismatch((card), (check)); \
} while (0)

extern const unsigned char tu_user_gpu_module_add_start[];
extern const unsigned char tu_user_gpu_module_add_end[];

_Alignas(U28_CPU_PAGE) static TuU32 input_a[U28_CPU_PAGE / 4U];
_Alignas(U28_CPU_PAGE) static TuU32 input_b[U28_CPU_PAGE / 4U];
_Alignas(U28_CPU_PAGE) static TuU32 output[U28_CPU_PAGE / 4U];
_Alignas(U28_CPU_PAGE) static unsigned char readback[U28_PAGE];
static TuU32 params[3];

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

/* Only the fixture retries card-wide BUSY; Runtime wrappers make one call. */
static TuS64 request(TuU32 operation, void *argument, TuU32 bytes)
{
    for (TuU32 attempt = 0; attempt < 8192U; ++attempt) {
        TuS64 status = tu_gpu_request(operation, argument, bytes);

        if (status != TU_UAPI_BUSY)
            return status;
        if (tu_user_yield() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_TIMEOUT;
}

static TuS64 current(TuU64 handle)
{
    TuCurrent value = {0};

    header(&value.header, sizeof(value));
    value.handle = handle;
    return tu_gpu_request(TU_UAPI_CONTEXT_SET, &value, sizeof(value));
}

static TuS64 current_handle(TuU32 operation, TuU64 *handle)
{
    TuCurrent value = {0};
    TuS64 status;

    header(&value.header, sizeof(value));
    status = tu_gpu_request(operation, &value, sizeof(value));
    if (status == TU_UAPI_OK)
        *handle = value.handle;
    return status;
}

static TuS64 primary_state(TuU32 card, TuPrimaryState *state)
{
    TuPrimaryState value = {0};
    TuS64 status;

    header(&value.header, sizeof(value));
    value.device = card;
    status = tu_gpu_request(TU_UAPI_PRIMARY_STATE, &value, sizeof(value));
    if (status == TU_UAPI_OK)
        *state = value;
    return status;
}

static TuS64 create_context(TuU32 card, TuU64 *context)
{
    TuContextCreate value = {0};
    TuS64 status;

    header(&value.header, sizeof(value));
    value.device = card;
    status = request(TU_UAPI_DRIVER_CONTEXT_CREATE, &value, sizeof(value));
    if (status == TU_UAPI_OK)
        *context = value.handle;
    return status;
}

static TuS64 destroy_context(TuU64 context)
{
    TuContextDestroy value = {0};

    header(&value.header, sizeof(value));
    value.handle = context;
    return request(TU_UAPI_CONTEXT_DESTROY, &value, sizeof(value));
}

static TuS64 mapped_bo(TuU64 context, TuU64 address, TuU64 *bo)
{
    TuBoCreate create = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};
    TuS64 status;

    header(&create.header, sizeof(create));
    create.context = context;
    create.bytes = U28_PAGE;
    status = request(TU_UAPI_BO_CREATE, &create, sizeof(create));
    if (status != TU_UAPI_OK)
        return status;
    *bo = create.handle;
    header(&reserve.header, sizeof(reserve));
    reserve.context = context;
    reserve.address = address;
    reserve.bytes = U28_PAGE;
    status = request(TU_UAPI_VA_RESERVE, &reserve, sizeof(reserve));
    if (status != TU_UAPI_OK || reserve.address != address)
        return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
    header(&map.header, sizeof(map));
    map.context = context;
    map.address = address;
    map.bo_handle = *bo;
    map.bytes = U28_PAGE;
    map.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    return request(TU_UAPI_VM_MAP, &map, sizeof(map));
}

static TuS64 release_bo(TuU64 context, TuU64 address, TuU64 bo)
{
    TuVmUnmap unmap = {0};
    TuVaRelease release = {0};
    TuBoDestroy destroy = {0};

    header(&unmap.header, sizeof(unmap));
    unmap.context = context;
    unmap.address = address;
    unmap.bytes = U28_PAGE;
    header(&release.header, sizeof(release));
    release.context = context;
    release.address = address;
    release.bytes = U28_PAGE;
    header(&destroy.header, sizeof(destroy));
    destroy.context = context;
    destroy.handle = bo;
    if (request(TU_UAPI_VM_UNMAP, &unmap, sizeof(unmap)) != TU_UAPI_OK ||
        request(TU_UAPI_VA_RELEASE, &release, sizeof(release)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return request(TU_UAPI_BO_DESTROY, &destroy, sizeof(destroy));
}

static TuS64 bo_copy(TuU64 context, TuU64 bo, void *host, TuU64 bytes,
                     TuU32 direction)
{
    TuBoCopy value = {0};

    header(&value.header, sizeof(value));
    value.context = context;
    value.handle = bo;
    value.user_va = (TuU64)host;
    value.bytes = bytes;
    value.direction = direction;
    return request(TU_UAPI_BO_COPY, &value, sizeof(value));
}

static TuS64 pin(void *host, TuU32 access, TuU64 *handle)
{
    TuHostRegister value = {0};
    TuS64 status;

    header(&value.header, sizeof(value));
    value.user_va = (TuU64)host;
    value.bytes = U28_CPU_PAGE;
    value.access = access;
    status = request(TU_UAPI_HOST_REGISTER, &value, sizeof(value));
    if (status == TU_UAPI_OK)
        *handle = value.pin;
    return status;
}

static TuS64 unpin(TuU64 handle)
{
    TuHostUnregister value = {0};

    header(&value.header, sizeof(value));
    value.pin = handle;
    return request(TU_UAPI_HOST_UNREGISTER, &value, sizeof(value));
}

static TuS64 copy_async(TuU64 context, TuU64 stream, TuU64 pin_handle,
                        TuU64 bo, TuU32 direction)
{
    TuCopyAsync value = {0};

    header(&value.header, sizeof(value));
    value.context = context;
    value.stream = stream;
    value.pin = pin_handle;
    value.bo = bo;
    value.bytes = U28_BYTES;
    value.direction = direction;
    return request(TU_UAPI_COPY_ASYNC, &value, sizeof(value));
}

static TuS64 load(TuU64 context, TuU64 *module, TuU64 *function)
{
    TuModuleLoad value = {0};
    TuFunctionGet get = {0};
    TuS64 status;

    header(&value.header, sizeof(value));
    value.context = context;
    value.image_uva = (TuU64)tu_user_gpu_module_add_start;
    value.image_bytes = (TuU32)((TuU64)tu_user_gpu_module_add_end -
                                 (TuU64)tu_user_gpu_module_add_start);
    value.param_bytes = sizeof(params);
    status = request(TU_UAPI_MODULE_LOAD, &value, sizeof(value));
    if (status != TU_UAPI_OK)
        return status;
    *module = value.module;
    header(&get.header, sizeof(get));
    get.module = *module;
    get.name[0] = 'm';
    get.name[1] = 'a';
    get.name[2] = 'i';
    get.name[3] = 'n';
    status = tu_gpu_request(TU_UAPI_FUNCTION_GET, &get, sizeof(get));
    if (status == TU_UAPI_OK)
        *function = get.function;
    return status;
}

static TuS64 launch(TuU64 context, TuU64 stream, TuU64 function)
{
    TuLaunchAsync value = {0};

    header(&value.header, sizeof(value));
    value.context = context;
    value.stream = stream;
    value.function = function;
    value.params_uva = (TuU64)params;
    value.param_bytes = sizeof(params);
    value.grid = 1U;
    value.block = U28_WORDS;
    return request(TU_UAPI_LAUNCH_ASYNC, &value, sizeof(value));
}

static TuS64 unload(TuU64 module)
{
    TuModuleUnload value = {0};

    header(&value.header, sizeof(value));
    value.module = module;
    return request(TU_UAPI_MODULE_UNLOAD, &value, sizeof(value));
}

static TuS64 primary_reset(TuU32 card)
{
    TuPrimaryDevice value = {0};

    header(&value.header, sizeof(value));
    value.device = card;
    return request(TU_UAPI_PRIMARY_RESET, &value, sizeof(value));
}

static int initial_primary(void)
{
    TuRuntimeResolve resolved;
    TuU64 stream = 0x3001ULL, event = 0x3002ULL;

    U28_STATUS(0U, 3U, tu_runtime_stream_create(0), TU_UAPI_INVALID);
    U28_STATUS(0U, 4U, tu_runtime_event_create(0), TU_UAPI_INVALID);
    U28_STATUS(0U, 5U, tu_runtime_stream_create(&stream), TU_UAPI_OK);
    U28_STATUS(0U, 6U, tu_runtime_event_create(&event), TU_UAPI_OK);
    U28_STATUS(0U, 7U, tu_runtime_resolve(&resolved), TU_UAPI_OK);
    U28_MATCH(0U, 8U, resolved.device == 0U);
    U28_MATCH(0U, 9U, resolved.context != 0U);
    U28_STATUS(0U, 10U, tu_runtime_stream_query(stream), TU_UAPI_OK);
    U28_STATUS(0U, 11U, tu_runtime_event_query(event), TU_UAPI_OK);
    U28_STATUS(0U, 12U, primary_reset(0U), TU_UAPI_OK);
    U28_STATUS(0U, 13U, tu_runtime_stream_query(stream), TU_UAPI_STALE);
    U28_STATUS(0U, 14U, tu_runtime_event_query(event), TU_UAPI_STALE);
    U28_STATUS(0U, 15U, tu_runtime_stream_create(&stream), TU_UAPI_OK);
    U28_STATUS(0U, 16U, tu_runtime_event_create(&event), TU_UAPI_OK);
    U28_STATUS(0U, 17U, tu_runtime_stream_destroy(stream), TU_UAPI_OK);
    U28_STATUS(0U, 18U, tu_runtime_event_destroy(event), TU_UAPI_OK);
    U28_STATUS(0U, 19U, current(0U), TU_UAPI_OK);
    return 0;
}

static int one_card(TuU32 card, TuU32 count, TuU32 slot)
{
    const TuU64 address[3] = {0x40000ULL, 0x50000ULL, 0x60000ULL};
    TuU64 context = 0, other = 0, spare = 0, seen = 0;
    TuU64 bo[3] = {0}, pin_handle[3] = {0};
    TuU64 p = 0, q = 0, e = 0, f = 0, module = 0, function = 0;
    TuU32 target = count == 1U ? card : (card + 1U) % count;
    TuPrimaryState target_state = {0}, card_state = {0};
    TuRuntimeResolve resolved;

    if (create_context(card, &context) != TU_UAPI_OK ||
        tu_runtime_resolve(&resolved) != TU_UAPI_OK ||
        resolved.context != context || resolved.device != card ||
        tu_runtime_stream_create(&p) != TU_UAPI_OK ||
        tu_runtime_stream_create(&q) != TU_UAPI_OK ||
        tu_runtime_event_create(&e) != TU_UAPI_OK ||
        tu_runtime_event_create(&f) != TU_UAPI_OK ||
        !p || !q || !e || !f || p == q || e == f)
        return 1;
    U28_STATUS(card, 20U, tu_runtime_set_device(target), TU_UAPI_OK);
    U28_STATUS(card, 21U, primary_state(target, &target_state), TU_UAPI_OK);
    U28_MATCH(card, 22U, target_state.active && target_state.handle);
    U28_STATUS(card, 23U, tu_runtime_resolve(&resolved), TU_UAPI_OK);
    U28_MATCH(card, 24U, resolved.device == target &&
              resolved.context == target_state.handle &&
              resolved.resource_epoch == target_state.resource_epoch);
    U28_STATUS(card, 25U, tu_runtime_stream_query(p), TU_UAPI_OK);
    U28_STATUS(card, 26U, tu_runtime_event_query(e), TU_UAPI_OK);
    U28_STATUS(card, 27U, tu_runtime_set_device(card), TU_UAPI_OK);
    U28_STATUS(card, 28U, current(context), TU_UAPI_OK);
    U28_STATUS(card, 29U, tu_runtime_resolve(&resolved), TU_UAPI_OK);
    U28_MATCH(card, 30U, resolved.context == context &&
              resolved.device == card);
    if (create_context(card, &other) != TU_UAPI_OK ||
        tu_runtime_event_record(e, p) != TU_UAPI_OK ||
        tu_runtime_stream_wait_event(q, e) != TU_UAPI_OK)
        return 3;
    U28_STATUS(card, 31U,
               current_handle(TU_UAPI_CONTEXT_POP, &seen), TU_UAPI_OK);
    U28_MATCH(card, 32U, seen == other);
    /* A different Context's Stream must be rejected after restoring R. */
    {
        TuU64 foreign_stream = 0;

        if (current(other) != TU_UAPI_OK ||
            tu_runtime_stream_create(&foreign_stream) != TU_UAPI_OK ||
            tu_runtime_event_record(e, foreign_stream) != TU_UAPI_STALE ||
            tu_runtime_stream_wait_event(foreign_stream, e) != TU_UAPI_STALE ||
            tu_runtime_stream_destroy(foreign_stream) != TU_UAPI_OK ||
            current(context) != TU_UAPI_OK ||
            tu_runtime_stream_sync(q) != TU_UAPI_OK ||
            destroy_context(other) != TU_UAPI_OK)
            return 4;
    }
    for (TuU32 i = 0; i < 3U; ++i)
        if (mapped_bo(context, address[i], &bo[i]) != TU_UAPI_OK)
            return 5;
    if (pin(input_a, TU_HOST_ACCESS_READ, &pin_handle[0]) != TU_UAPI_OK ||
        pin(input_b, TU_HOST_ACCESS_READ, &pin_handle[1]) != TU_UAPI_OK ||
        pin(output, TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
            &pin_handle[2]) != TU_UAPI_OK ||
        load(context, &module, &function) != TU_UAPI_OK ||
        tu_user_yield() != TU_UAPI_OK)
        return 6;
    params[0] = (TuU32)address[0];
    params[1] = (TuU32)address[1];
    params[2] = (TuU32)address[2];
    for (TuU32 round = 0; round < 2U; ++round) {
        for (TuU32 lane = 0; lane < U28_CPU_PAGE / sizeof(TuU32); ++lane) {
            input_a[lane] = 300U + card * 71U + slot * 37U +
                            round * 19U + lane * 3U;
            input_b[lane] = 23U + card * 17U + slot * 11U +
                            round * 7U + lane * 5U;
            output[lane] = 0xa5a5a5a5U;
        }
        if (copy_async(context, p, pin_handle[0], bo[0],
                       TU_BO_COPY_H2D) != TU_UAPI_OK ||
            copy_async(context, p, pin_handle[1], bo[1],
                       TU_BO_COPY_H2D) != TU_UAPI_OK ||
            tu_runtime_event_record(e, p) != TU_UAPI_OK ||
            tu_runtime_stream_wait_event(q, e) != TU_UAPI_OK ||
            launch(context, q, function) != TU_UAPI_OK ||
            tu_runtime_event_record(f, q) != TU_UAPI_OK ||
            tu_runtime_stream_wait_event(p, f) != TU_UAPI_OK ||
            copy_async(context, p, pin_handle[2], bo[2],
                       TU_BO_COPY_D2H) != TU_UAPI_OK ||
            tu_runtime_event_record(e, p) != TU_UAPI_OK ||
            tu_runtime_event_sync(e) != TU_UAPI_OK ||
            tu_runtime_stream_sync(p) != TU_UAPI_OK ||
            tu_runtime_stream_sync(q) != TU_UAPI_OK)
            return 7;
        for (TuU32 lane = 0; lane < U28_WORDS; ++lane)
            if (output[lane] != input_a[lane] + input_b[lane])
                return 8;
        for (TuU32 lane = U28_WORDS; lane < U28_CPU_PAGE / sizeof(TuU32);
             ++lane)
            if (output[lane] != 0xa5a5a5a5U)
                return 9;
        if (bo_copy(context, bo[2], readback, U28_PAGE,
                    TU_BO_COPY_D2H) != TU_UAPI_OK)
            return 10;
        for (TuU32 byte = U28_BYTES; byte < U28_PAGE; ++byte)
            if (readback[byte] != 0U)
                return 11; /* Only the 32 computed words may change X. */
    }
    if (unload(module) != TU_UAPI_OK ||
        unpin(pin_handle[0]) != TU_UAPI_OK ||
        unpin(pin_handle[1]) != TU_UAPI_OK ||
        unpin(pin_handle[2]) != TU_UAPI_OK ||
        tu_runtime_event_destroy(e) != TU_UAPI_OK ||
        tu_runtime_event_destroy(f) != TU_UAPI_OK ||
        tu_runtime_stream_destroy(p) != TU_UAPI_OK ||
        tu_runtime_stream_destroy(q) != TU_UAPI_OK ||
        tu_runtime_stream_query(p) != TU_UAPI_STALE ||
        tu_runtime_event_query(e) != TU_UAPI_STALE)
        return 12;
    for (TuU32 i = 0; i < 3U; ++i)
        if (release_bo(context, address[i], bo[i]) != TU_UAPI_OK)
            return 13;
    if (create_context(card, &spare) != TU_UAPI_OK ||
        destroy_context(context) != TU_UAPI_OK ||
        current_handle(TU_UAPI_CONTEXT_POP, &seen) != TU_UAPI_OK ||
        seen != spare)
        return 14;
    {
        TuU64 stale_stream = 0x30a0ULL;
        TuU64 stale_event = 0x30b0ULL;

        if (tu_runtime_stream_create(&stale_stream) != TU_UAPI_STALE ||
            stale_stream != 0x30a0ULL ||
            tu_runtime_event_create(&stale_event) != TU_UAPI_STALE ||
            stale_event != 0x30b0ULL ||
            tu_runtime_set_device(card) != TU_UAPI_OK ||
            primary_state(card, &card_state) != TU_UAPI_OK ||
            !card_state.active || !card_state.handle ||
            current_handle(TU_UAPI_CONTEXT_GET, &seen) != TU_UAPI_OK ||
            seen != card_state.handle ||
            destroy_context(spare) != TU_UAPI_OK ||
            current(0U) != TU_UAPI_OK ||
            current_handle(TU_UAPI_CONTEXT_GET, &seen) != TU_UAPI_OK ||
            seen != 0U)
            return 15;
    }
    return 0;
}

int main(int slot)
{
    TuDeviceQuery query = {0};

    header(&query.header, sizeof(query));
    U28_STATUS(0U, 1U, tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
               sizeof(query)), TU_UAPI_OK);
    U28_MATCH(0U, 2U, query.count == 1U || query.count == 6U);
    {
        int status = initial_primary();

        if (status)
            return status;
    }
    for (TuU32 card = 0; card < query.count; ++card) {
        int status = one_card(card, query.count, (TuU32)slot);

        if (status)
            return status >= (int)U28_DIAG_BASE ? status : 10 + status;
    }
    return 0;
}

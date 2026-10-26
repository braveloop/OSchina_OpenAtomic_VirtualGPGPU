#include "transformer.h"
#include "tu_device_abi.h"

#define F_W 0U
#define F_X 64U
#define F_B 80U
#define F_Y 96U
#define F_R 112U
#define F_Z 128U
#define F_PAGE 65536U
#define F_READONLY_VA 0x60000U

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static const TuU32 gemv_image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                    TU_FAST_GEMV, 0U};
static const TuU32 add_image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                   TU_FAST_RESIDUAL, 0U};
static const TuU32 bad_image[4] = {TU_FAST_MAGIC, 0U, TU_FAST_GEMV, 0U};
_Alignas(4096) static TuU32 source[F_PAGE / 4U];
_Alignas(4096) static TuU32 result[F_PAGE / 4U];

static void header(TuUapiHeader *h, TuU32 bytes)
{
    h->version = TU_UAPI_VERSION;
    h->size = bytes;
    h->reserved[0] = h->reserved[1] = 0;
}

static TuS64 request(TuU32 op, void *arg, TuU32 bytes)
{
    for (TuU32 i = 0; i < 8192U; ++i) {
        TuS64 status = tu_gpu_request(op, arg, bytes);
        if (status != TU_UAPI_BUSY)
            return status;
        if (tu_user_yield() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_TIMEOUT;
}

static TuS64 stream_op(TuU32 op, TuU64 stream)
{
    TuStreamHandle q = {0};
    header(&q.header, sizeof(q));
    q.stream = stream;
    return request(op, &q, sizeof(q));
}

static TuS64 event_op(TuU32 op, TuU64 event, TuU64 stream)
{
    TuEventStreamOp q = {0};
    header(&q.header, sizeof(q));
    q.event = event;
    q.stream = stream;
    return request(op, &q, sizeof(q));
}

static TuS64 module_load(TuU64 context, const TuU32 image[4],
                         TuU32 parameters, TuU64 *module, TuU64 *function)
{
    TuModuleLoad load = {0};
    TuFunctionGet get = {0};
    TuS64 status;

    header(&load.header, sizeof(load));
    load.context = context;
    load.image_uva = (TuU64)(unsigned long)image;
    load.image_bytes = 16U;
    load.param_bytes = parameters;
    status = request(TU_UAPI_MODULE_LOAD, &load, sizeof(load));
    if (status != TU_UAPI_OK)
        return status;
    *module = load.module;
    header(&get.header, sizeof(get));
    get.module = load.module;
    get.name[0] = 'm'; get.name[1] = 'a';
    get.name[2] = 'i'; get.name[3] = 'n';
    status = request(TU_UAPI_FUNCTION_GET, &get, sizeof(get));
    if (status == TU_UAPI_OK)
        *function = get.function;
    return status;
}

static TuS64 unload(TuU64 module)
{
    TuModuleUnload q = {0};
    header(&q.header, sizeof(q));
    q.module = module;
    return request(TU_UAPI_MODULE_UNLOAD, &q, sizeof(q));
}

static TuS64 try_inflight_release(TuTransformer *session, TuU64 *module)
{
    TuModuleUnload unload_request = {0};
    TuBoDestroy free_request = {0};

    header(&unload_request.header, sizeof(unload_request));
    unload_request.module = *module;
    header(&free_request.header, sizeof(free_request));
    free_request.context = session->context;
    free_request.handle = session->bo;
    {
        TuS64 status = tu_gpu_request(TU_UAPI_MODULE_UNLOAD,
                                      &unload_request,
                                      sizeof(unload_request));
        if (status == TU_UAPI_OK)
            *module = 0; /* Already retired at this linearization point. */
        else if (status != TU_UAPI_BUSY)
            return TU_UAPI_EXECUTION;
    }
    {
        TuS64 status = tu_gpu_request(TU_UAPI_BO_DESTROY,
                                      &free_request,
                                      sizeof(free_request));
        if (status != TU_UAPI_BUSY)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_OK;
}

static TuS64 pin(void *host, TuU32 access, TuU64 *out)
{
    TuHostRegister q = {0};
    TuS64 status;
    header(&q.header, sizeof(q));
    q.user_va = (TuU64)(unsigned long)host;
    q.bytes = F_PAGE;
    q.access = access;
    status = request(TU_UAPI_HOST_REGISTER, &q, sizeof(q));
    if (status == TU_UAPI_OK)
        *out = q.pin;
    return status;
}

static TuS64 unpin(TuU64 handle)
{
    TuHostUnregister q = {0};
    header(&q.header, sizeof(q));
    q.pin = handle;
    return request(TU_UAPI_HOST_UNREGISTER, &q, sizeof(q));
}

static TuS64 copy(TuTransformer *session, TuU64 stream, TuU64 pin_handle,
                  TuU32 direction)
{
    TuCopyAsync q = {0};
    header(&q.header, sizeof(q));
    q.context = session->context;
    q.stream = stream;
    q.pin = pin_handle;
    q.bo = session->bo;
    q.bytes = F_PAGE;
    q.direction = direction;
    return request(TU_UAPI_COPY_ASYNC, &q, sizeof(q));
}

static TuS64 readonly_open(TuTransformer *session, TuU64 *bo)
{
    TuBoCreate create = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};
    TuS64 status;

    header(&create.header, sizeof(create));
    create.context = session->context;
    create.bytes = F_PAGE;
    status = request(TU_UAPI_BO_CREATE, &create, sizeof(create));
    if (status != TU_UAPI_OK)
        return status;
    *bo = create.handle;
    header(&reserve.header, sizeof(reserve));
    reserve.context = session->context;
    reserve.address = F_READONLY_VA;
    reserve.bytes = F_PAGE;
    status = request(TU_UAPI_VA_RESERVE, &reserve, sizeof(reserve));
    if (status != TU_UAPI_OK || reserve.address != F_READONLY_VA)
        return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
    header(&map.header, sizeof(map));
    map.context = session->context;
    map.address = F_READONLY_VA;
    map.bo_handle = *bo;
    map.bytes = F_PAGE;
    map.permissions = TU_VM_ACCESS_R;
    return request(TU_UAPI_VM_MAP, &map, sizeof(map));
}

static TuS64 readonly_close(TuTransformer *session, TuU64 bo)
{
    TuVmUnmap unmap = {0};
    TuVaRelease release = {0};
    TuBoDestroy destroy = {0};

    header(&unmap.header, sizeof(unmap));
    unmap.context = session->context;
    unmap.address = F_READONLY_VA;
    unmap.bytes = F_PAGE;
    header(&release.header, sizeof(release));
    release.context = session->context;
    release.address = F_READONLY_VA;
    release.bytes = F_PAGE;
    header(&destroy.header, sizeof(destroy));
    destroy.context = session->context;
    destroy.handle = bo;
    if (request(TU_UAPI_VM_UNMAP, &unmap, sizeof(unmap)) != TU_UAPI_OK ||
        request(TU_UAPI_VA_RELEASE, &release,
                sizeof(release)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return request(TU_UAPI_BO_DESTROY, &destroy, sizeof(destroy));
}

static TuS64 launch(TuTransformer *session, TuU64 stream, TuU64 function,
                    const TuU32 *p, TuU32 count)
{
    TuLaunchAsync q = {0};
    header(&q.header, sizeof(q));
    q.context = session->context;
    q.stream = stream;
    q.function = function;
    q.params_uva = (TuU64)(unsigned long)p;
    q.param_bytes = count * 4U;
    q.grid = 1U;
    q.block = 32U;
    return request(TU_UAPI_LAUNCH_ASYNC, &q, sizeof(q));
}

static int run_card(TuU32 card)
{
    TuTransformer session = {0};
    TuStreamCreate a = {0}, b = {0};
    TuEventCreate event = {0};
    TuEventHandle event_destroy = {0};
    TuU64 gm = 0, gf = 0, am = 0, af = 0, src_pin = 0, dst_pin = 0;
    TuU64 readonly_bo = 0;
    TuU64 bad_module = 0, bad_function = 0;
    TuU32 gemv[7] = {TU_TRANSFORMER_VA + F_W,
                     TU_TRANSFORMER_VA + F_X,
                     TU_TRANSFORMER_VA + F_B,
                     TU_TRANSFORMER_VA + F_Y, 4U, 4U, 1U};
    TuU32 add[4] = {TU_TRANSFORMER_VA + F_Y,
                    TU_TRANSFORMER_VA + F_R,
                    TU_TRANSFORMER_VA + F_Z, 4U};
    int failed = 1;

    {
        TuS64 opened = tu_transformer_open(&session, card,
                            tu_user_gpu_transformer_bundle_start,
                            (TuU32)(tu_user_gpu_transformer_bundle_end -
                                    tu_user_gpu_transformer_bundle_start));
        if (opened != TU_UAPI_OK)
            return 100 + (int)session.position * 10 - (int)opened;
    }
    for (TuU32 i = 0; i < F_PAGE / 4U; ++i) {
        source[i] = 0xa5a5a5a5U;
        result[i] = 0U;
    }
    for (TuU32 row = 0; row < 4U; ++row)
        for (TuU32 col = 0; col < 4U; ++col)
            source[F_W / 4U + row * 4U + col] =
                row == col ? 0x3f800000U : 0U;
    source[F_X / 4U + 0U] = 0x3f800000U;
    source[F_X / 4U + 1U] = 0x40000000U;
    source[F_X / 4U + 2U] = 0x40400000U;
    source[F_X / 4U + 3U] = 0x40800000U;
    for (TuU32 i = 0; i < 4U; ++i) {
        source[F_B / 4U + i] = 0x3f800000U;
        source[F_R / 4U + i] = 0x3f800000U;
    }
    failed = 20;
    if (module_load(session.context, bad_image, 28U,
                    &bad_module, &bad_function) != TU_UAPI_INVALID ||
        module_load(session.context, gemv_image, 16U,
                    &bad_module, &bad_function) != TU_UAPI_INVALID ||
        module_load(session.context, gemv_image, 28U,
                    &gm, &gf) != TU_UAPI_OK ||
        module_load(session.context, add_image, 16U,
                    &am, &af) != TU_UAPI_OK)
        goto done;
    failed = 30;
    header(&a.header, sizeof(a)); a.context = session.context;
    header(&b.header, sizeof(b)); b.context = session.context;
    if (request(TU_UAPI_STREAM_CREATE, &a, sizeof(a)) != TU_UAPI_OK ||
        request(TU_UAPI_STREAM_CREATE, &b, sizeof(b)) != TU_UAPI_OK)
        goto done;
    failed = 35;
    if (readonly_open(&session, &readonly_bo) != TU_UAPI_OK)
        goto done;
    {
        TuU32 invalid[7];
        for (TuU32 i = 0; i < 7U; ++i)
            invalid[i] = gemv[i];
        if (launch(&session, a.stream, gf, invalid, 6U) != TU_UAPI_INVALID)
            goto done;
        invalid[4] = 33U;
        if (launch(&session, a.stream, gf, invalid, 7U) != TU_UAPI_INVALID)
            goto done;
        invalid[4] = 4U;
        invalid[3] = TU_TRANSFORMER_VA + F_PAGE - 8U;
        if (launch(&session, a.stream, gf, invalid, 7U) != TU_UAPI_INVALID)
            goto done;
        invalid[3] = F_READONLY_VA;
        if (launch(&session, a.stream, gf, invalid, 7U) != TU_UAPI_INVALID)
            goto done;
    }
    if (readonly_close(&session, readonly_bo) != TU_UAPI_OK)
        goto done;
    readonly_bo = 0;
    failed = 41;
    header(&event.header, sizeof(event)); event.context = session.context;
    if (request(TU_UAPI_EVENT_CREATE, &event, sizeof(event)) != TU_UAPI_OK)
        goto done;
    failed = 42;
    if (pin(source, TU_HOST_ACCESS_READ, &src_pin) != TU_UAPI_OK)
        goto done;
    failed = 43;
    if (pin(result, TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
            &dst_pin) != TU_UAPI_OK)
        goto done;
    failed = 50;
    if (copy(&session, a.stream, src_pin, TU_BO_COPY_H2D) != TU_UAPI_OK ||
        launch(&session, a.stream, gf, gemv, 7U) != TU_UAPI_OK)
        goto done;
#if TU_UNIT >= 57
    /* The same held mapping is observed again before Event handoff. */
    if (launch(&session, a.stream, gf, gemv, 7U) != TU_UAPI_OK)
        goto done;
#endif
    if (try_inflight_release(&session, &gm) != TU_UAPI_OK)
        goto done;
    if (
        event_op(TU_UAPI_EVENT_RECORD, event.event, a.stream) != TU_UAPI_OK ||
        event_op(TU_UAPI_STREAM_WAIT_EVENT, event.event,
                 b.stream) != TU_UAPI_OK ||
        launch(&session, b.stream, af, add, 4U) != TU_UAPI_OK ||
        copy(&session, b.stream, dst_pin, TU_BO_COPY_D2H) != TU_UAPI_OK ||
        stream_op(TU_UAPI_STREAM_SYNC, b.stream) != TU_UAPI_OK ||
        stream_op(TU_UAPI_STREAM_SYNC, a.stream) != TU_UAPI_OK)
        goto done;
    failed = 60;
    for (TuU32 i = 0; i < 4U; ++i) {
        const TuU32 expected_y[4] = {0x40000000U, 0x40400000U,
                                     0x40800000U, 0x40a00000U};
        const TuU32 expected_z[4] = {0x40400000U, 0x40800000U,
                                     0x40a00000U, 0x40c00000U};
        if (result[F_Y / 4U + i] != expected_y[i] ||
            result[F_Z / 4U + i] != expected_z[i])
            goto done;
    }
    failed = 70;
    for (TuU32 i = (F_Z + 16U) / 4U; i < F_PAGE / 4U; ++i)
        if (result[i] != 0xa5a5a5a5U)
            goto done;
    failed = 0;
done:
    if (readonly_bo && readonly_close(&session, readonly_bo) != TU_UAPI_OK &&
        !failed) failed = 10;
    if (src_pin && unpin(src_pin) != TU_UAPI_OK && !failed) failed = 2;
    if (dst_pin && unpin(dst_pin) != TU_UAPI_OK && !failed) failed = 3;
    if (event.event) {
        header(&event_destroy.header, sizeof(event_destroy));
        event_destroy.event = event.event;
        if (request(TU_UAPI_EVENT_DESTROY, &event_destroy,
                    sizeof(event_destroy)) != TU_UAPI_OK && !failed) failed = 4;
    }
    if (a.stream && stream_op(TU_UAPI_STREAM_DESTROY,
                              a.stream) != TU_UAPI_OK && !failed) failed = 5;
    if (b.stream && stream_op(TU_UAPI_STREAM_DESTROY,
                              b.stream) != TU_UAPI_OK && !failed) failed = 6;
    if (gm && unload(gm) != TU_UAPI_OK && !failed) failed = 7;
    if (am && unload(am) != TU_UAPI_OK && !failed) failed = 8;
    if (tu_transformer_close(&session) != TU_UAPI_OK && !failed) failed = 9;
    return failed;
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    (void)slot;
    header(&query.header, sizeof(query));
    if (request(TU_UAPI_DEVICE_QUERY, &query, sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U) ||
        tu_user_yield() != TU_UAPI_OK)
        return 1;
    for (TuU32 card = 0; card < query.count; ++card) {
        int status = run_card(card);
        if (status)
            return 10 + status;
    }
    return 0;
}

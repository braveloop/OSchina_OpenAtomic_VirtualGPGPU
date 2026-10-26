#include "transformer.h"
#include "tu_device_abi.h"

#define PAGE_BYTES 65536U
#define W_OFF 0U
#define X_OFF 64U
#define B_OFF 80U
#define Y_OFF 96U
#define R_OFF 112U
#define Z_OFF 128U

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static const TuU32 gemv_image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                    TU_FAST_GEMV, 0U};
static const TuU32 residual_image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                        TU_FAST_RESIDUAL, 0U};
_Alignas(4096) static TuU32 source[PAGE_BYTES / 4U];
_Alignas(4096) static TuU32 result[PAGE_BYTES / 4U];

static void hdr(TuUapiHeader *h, TuU32 bytes)
{
    h->version = TU_UAPI_VERSION;
    h->size = bytes;
    h->reserved[0] = h->reserved[1] = 0;
}

static TuS64 call(TuU32 op, void *arg, TuU32 bytes)
{
    for (TuU32 n = 0; n < 8192U; ++n) {
        TuS64 status = tu_gpu_request(op, arg, bytes);
        if (status != TU_UAPI_BUSY)
            return status;
        if (tu_user_yield() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_TIMEOUT;
}

static TuS64 stream(TuU32 op, TuU64 handle)
{
    TuStreamHandle q = {0};
    hdr(&q.header, sizeof(q)); q.stream = handle;
    return call(op, &q, sizeof(q));
}

static TuS64 event(TuU32 op, TuU64 handle, TuU64 stream_handle)
{
    TuEventStreamOp q = {0};
    hdr(&q.header, sizeof(q)); q.event = handle; q.stream = stream_handle;
    return call(op, &q, sizeof(q));
}

static TuS64 module(TuU64 context, const TuU32 image[4], TuU32 bytes,
                    TuU64 *module_handle, TuU64 *function)
{
    TuModuleLoad q = {0};
    TuFunctionGet f = {0};
    hdr(&q.header, sizeof(q)); q.context = context;
    q.image_uva = (TuU64)(unsigned long)image;
    q.image_bytes = 16U; q.param_bytes = bytes;
    if (call(TU_UAPI_MODULE_LOAD, &q, sizeof(q)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    *module_handle = q.module;
    hdr(&f.header, sizeof(f)); f.module = q.module;
    f.name[0] = 'm'; f.name[1] = 'a'; f.name[2] = 'i'; f.name[3] = 'n';
    if (call(TU_UAPI_FUNCTION_GET, &f, sizeof(f)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    *function = f.function;
    return TU_UAPI_OK;
}

static TuS64 launch(TuU64 context, TuU64 stream_handle, TuU64 function,
                    const TuU32 *params, TuU32 words)
{
    TuLaunchAsync q = {0};
    hdr(&q.header, sizeof(q)); q.context = context; q.stream = stream_handle;
    q.function = function; q.params_uva = (TuU64)(unsigned long)params;
    q.param_bytes = words * 4U; q.grid = 1U; q.block = 32U;
    return call(TU_UAPI_LAUNCH_ASYNC, &q, sizeof(q));
}

static TuS64 host_pin(void *page, TuU32 access, TuU64 *pin)
{
    TuHostRegister q = {0};
    hdr(&q.header, sizeof(q));
    q.user_va = (TuU64)(unsigned long)page;
    q.bytes = PAGE_BYTES; q.access = access;
    if (call(TU_UAPI_HOST_REGISTER, &q, sizeof(q)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    *pin = q.pin;
    return TU_UAPI_OK;
}

static TuS64 copy(TuTransformer *session, TuU64 queue, TuU64 pin,
                  TuU32 direction)
{
    TuCopyAsync q = {0};
    hdr(&q.header, sizeof(q)); q.context = session->context;
    q.stream = queue; q.pin = pin; q.bo = session->bo;
    q.bytes = PAGE_BYTES; q.direction = direction;
    return call(TU_UAPI_COPY_ASYNC, &q, sizeof(q));
}

static TuS64 capture(TuTransformer *session, TuU64 queue, TuU64 function,
                     const TuU32 *params, TuU64 *graph, TuU64 *exec)
{
    TuGraphBegin begin = {0};
    TuGraphEnd end = {0};
    TuGraphInstantiate instance = {0};
    hdr(&begin.header, sizeof(begin));
    begin.context = session->context; begin.stream = queue;
    if (call(TU_UAPI_GRAPH_BEGIN, &begin, sizeof(begin)) != TU_UAPI_OK ||
        launch(session->context, queue, function, params, 4U) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    hdr(&end.header, sizeof(end)); end.stream = queue;
    if (call(TU_UAPI_GRAPH_END, &end, sizeof(end)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    *graph = end.graph;
    hdr(&instance.header, sizeof(instance)); instance.graph = *graph;
    if (call(TU_UAPI_GRAPH_INSTANTIATE, &instance,
             sizeof(instance)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    *exec = instance.exec;
    return TU_UAPI_OK;
}

static TuS64 graph_launch(TuU64 exec, TuU64 queue)
{
    TuGraphLaunch q = {0};
    hdr(&q.header, sizeof(q)); q.exec = exec; q.stream = queue;
    return call(TU_UAPI_GRAPH_LAUNCH, &q, sizeof(q));
}

static TuS64 drop_graph(TuU32 op, TuU64 handle)
{
    if (op == TU_UAPI_GRAPH_DESTROY) {
        TuGraphHandle q = {0};
        hdr(&q.header, sizeof(q)); q.graph = handle;
        return call(op, &q, sizeof(q));
    }
    TuGraphExecDestroy q = {0};
    hdr(&q.header, sizeof(q)); q.exec = handle;
    return call(op, &q, sizeof(q));
}

static TuS64 unpin(TuU64 pin)
{
    TuHostUnregister q = {0};
    hdr(&q.header, sizeof(q)); q.pin = pin;
    return call(TU_UAPI_HOST_UNREGISTER, &q, sizeof(q));
}

static TuS64 unload(TuU64 module_handle)
{
    TuModuleUnload q = {0};
    hdr(&q.header, sizeof(q)); q.module = module_handle;
    return call(TU_UAPI_MODULE_UNLOAD, &q, sizeof(q));
}

int main(int slot)
{
    static const TuU32 numbers[8] = {0x3f800000U, 0x40000000U,
        0x40400000U, 0x40800000U, 0x40a00000U, 0x40c00000U,
        0x40e00000U, 0x41000000U};
    TuDeviceQuery devices = {0};
    TuTransformer session = {0};
    TuStreamCreate a = {0}, b = {0};
    TuEventCreate e = {0};
    TuEventHandle ed = {0};
    TuU64 gm = 0, gf = 0, rm = 0, rf = 0;
    TuU64 input_pin = 0, output_pin = 0, graph = 0, exec = 0;
    TuU32 card;
    TuU32 gemv[7] = {TU_TRANSFORMER_VA + W_OFF,
                     TU_TRANSFORMER_VA + X_OFF,
                     TU_TRANSFORMER_VA + B_OFF,
                     TU_TRANSFORMER_VA + Y_OFF, 4U, 4U, 1U};
    TuU32 add[4] = {TU_TRANSFORMER_VA + Y_OFF,
                    TU_TRANSFORMER_VA + R_OFF,
                    TU_TRANSFORMER_VA + Z_OFF, 4U};
    int phase = 1;
    hdr(&devices.header, sizeof(devices));
    if (call(TU_UAPI_DEVICE_QUERY, &devices, sizeof(devices)) != TU_UAPI_OK ||
        (devices.count != 1U && devices.count != 6U))
        return phase;
    card = devices.count == 6U ? (TuU32)slot : 0U;
    phase = 2;
    if (tu_transformer_open(&session, card,
                            tu_user_gpu_transformer_bundle_start,
                            (TuU32)(tu_user_gpu_transformer_bundle_end -
                                    tu_user_gpu_transformer_bundle_start)) !=
        TU_UAPI_OK)
        return phase;
    for (TuU32 i = 0; i < PAGE_BYTES / 4U; ++i) {
        source[i] = 0xa5a5a5a5U;
        result[i] = 0xb6b6b6b6U;
    }
    for (TuU32 row = 0; row < 4U; ++row) {
        for (TuU32 col = 0; col < 4U; ++col)
            source[W_OFF / 4U + row * 4U + col] =
                row == col ? 0x3f800000U : 0U;
        source[X_OFF / 4U + row] = numbers[row + (TuU32)slot];
        source[B_OFF / 4U + row] = 0x3f800000U;
        source[R_OFF / 4U + row] = 0x3f800000U;
    }
    phase = 3;
    if (module(session.context, gemv_image, 28U, &gm, &gf) != TU_UAPI_OK ||
        module(session.context, residual_image, 16U, &rm, &rf) != TU_UAPI_OK)
        return phase;
    hdr(&a.header, sizeof(a)); a.context = session.context;
    hdr(&b.header, sizeof(b)); b.context = session.context;
    hdr(&e.header, sizeof(e)); e.context = session.context;
    if (call(TU_UAPI_STREAM_CREATE, &a, sizeof(a)) != TU_UAPI_OK ||
        call(TU_UAPI_STREAM_CREATE, &b, sizeof(b)) != TU_UAPI_OK ||
        call(TU_UAPI_EVENT_CREATE, &e, sizeof(e)) != TU_UAPI_OK ||
        host_pin(source, TU_HOST_ACCESS_READ, &input_pin) != TU_UAPI_OK ||
        host_pin(result, TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
                 &output_pin) != TU_UAPI_OK ||
        capture(&session, b.stream, rf, add, &graph, &exec) != TU_UAPI_OK)
        return phase;
    phase = 4;
    if (copy(&session, a.stream, input_pin, TU_BO_COPY_H2D) != TU_UAPI_OK ||
        launch(session.context, a.stream, gf, gemv, 7U) != TU_UAPI_OK ||
        event(TU_UAPI_EVENT_RECORD, e.event, a.stream) != TU_UAPI_OK ||
        event(TU_UAPI_STREAM_WAIT_EVENT, e.event, b.stream) != TU_UAPI_OK ||
        launch(session.context, b.stream, rf, add, 4U) != TU_UAPI_OK ||
        graph_launch(exec, b.stream) != TU_UAPI_OK ||
        copy(&session, b.stream, output_pin, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return phase;
    /* Both Tasks have submitted independent work before either waits. */
    if (tu_user_yield() != TU_UAPI_OK)
        return 5;
    if (slot == 0) {
        TuGraphLaunch q = {0};
        hdr(&q.header, sizeof(q)); q.exec = exec; q.stream = b.stream;
        /* Test-only atomic enqueue→exit: the normal scheduler owns the
         * queued cancellation, with no guessed worker delay. */
        (void)tu_gpu_request(TU_UAPI_GRAPH_LAUNCH_EXIT_TEST,
                             &q, sizeof(q));
        return 6;
    }
    phase = 7;
    if (stream(TU_UAPI_STREAM_SYNC, b.stream) != TU_UAPI_OK ||
        stream(TU_UAPI_STREAM_SYNC, a.stream) != TU_UAPI_OK)
        return phase;
    for (TuU32 i = 0; i < 4U; ++i) {
        if (result[Y_OFF / 4U + i] != numbers[i + (TuU32)slot + 1U] ||
            result[Z_OFF / 4U + i] != numbers[i + (TuU32)slot + 2U])
            return 8;
    }
    for (TuU32 i = (Z_OFF + 16U) / 4U; i < PAGE_BYTES / 4U; ++i)
        if (result[i] != 0xa5a5a5a5U)
            return 9;
    phase = 10;
    ed.event = e.event; hdr(&ed.header, sizeof(ed));
    if (drop_graph(TU_UAPI_GRAPH_EXEC_DESTROY, exec) != TU_UAPI_OK ||
        drop_graph(TU_UAPI_GRAPH_DESTROY, graph) != TU_UAPI_OK ||
        unpin(input_pin) != TU_UAPI_OK || unpin(output_pin) != TU_UAPI_OK ||
        call(TU_UAPI_EVENT_DESTROY, &ed, sizeof(ed)) != TU_UAPI_OK ||
        stream(TU_UAPI_STREAM_DESTROY, a.stream) != TU_UAPI_OK ||
        stream(TU_UAPI_STREAM_DESTROY, b.stream) != TU_UAPI_OK ||
        unload(gm) != TU_UAPI_OK || unload(rm) != TU_UAPI_OK ||
        tu_transformer_close(&session) != TU_UAPI_OK)
        return phase;
    return 0;
}

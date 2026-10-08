#include "transformer.h"
#include "transformer_layout.h"
#include "tu_device_abi.h"

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 call(TuU32 operation, void *argument, TuU32 bytes)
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

TuS64 tu_transformer_open(TuTransformer *session, TuU32 card,
                          const unsigned char *image, TuU32 image_bytes)
{
    TuRuntimeResolve resolved = {0};
    TuBoCreate bo = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};
    TuModuleLoad module = {0};
    TuFunctionGet function = {0};
    TuS64 status;
    TuU32 phase = 1U;

    if (!session || !image || !image_bytes || (image_bytes & 3U) ||
        card >= 6U)
        return TU_UAPI_INVALID;
    *session = (TuTransformer){0};
    session->card = card;
    status = tu_runtime_set_device(card);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK || resolved.device != card)
        return status == TU_UAPI_OK ? TU_UAPI_STALE : status;
    session->context = resolved.context;
    session->resource_epoch = resolved.resource_epoch;
    phase = 2U;
    header(&bo.header, sizeof(bo));
    bo.context = session->context;
    bo.bytes = TU_TRANSFORMER_ARENA;
    status = call(TU_UAPI_BO_CREATE, &bo, sizeof(bo));
    if (status != TU_UAPI_OK)
        goto failed;
    session->bo = bo.handle;
    phase = 3U;
    header(&reserve.header, sizeof(reserve));
    reserve.context = session->context;
    reserve.address = TU_TRANSFORMER_VA;
    reserve.bytes = TU_TRANSFORMER_ARENA;
    status = call(TU_UAPI_VA_RESERVE, &reserve, sizeof(reserve));
    if (status != TU_UAPI_OK)
        goto failed;
    session->reserved = 1U;
    phase = 4U;
    header(&map.header, sizeof(map));
    map.context = session->context;
    map.address = TU_TRANSFORMER_VA;
    map.bo_handle = bo.handle;
    map.bytes = TU_TRANSFORMER_ARENA;
    map.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    status = call(TU_UAPI_VM_MAP, &map, sizeof(map));
    if (status != TU_UAPI_OK)
        goto failed;
    session->mapped = 1U;
    phase = 5U;
    header(&module.header, sizeof(module));
    module.context = session->context;
    module.image_uva = (TuU64)(unsigned long)image;
    module.image_bytes = image_bytes;
    module.param_bytes = 12U * sizeof(TuU32);
    status = call(TU_UAPI_MODULE_LOAD, &module, sizeof(module));
    if (status != TU_UAPI_OK)
        goto failed;
    session->module = module.module;
    phase = 6U;
    header(&function.header, sizeof(function));
    function.module = module.module;
    function.name[0] = 'm';
    function.name[1] = 'a';
    function.name[2] = 'i';
    function.name[3] = 'n';
    status = call(TU_UAPI_FUNCTION_GET, &function, sizeof(function));
    if (status != TU_UAPI_OK)
        goto failed;
    session->function = function.function;
    return TU_UAPI_OK;
failed:
    tu_transformer_close(session);
    session->position = phase; /* Failure-only opening phase for the caller. */
    return status;
}

TuS64 tu_transformer_copy(TuTransformer *session, TuU32 offset,
                          void *host, TuU32 bytes, TuU32 direction)
{
    TuBoCopy request = {0};

    if (!session || !session->context || !session->bo || !host || !bytes ||
        offset >= TU_TRANSFORMER_ARENA ||
        bytes > TU_TRANSFORMER_ARENA - offset ||
        (direction != TU_BO_COPY_H2D && direction != TU_BO_COPY_D2H))
        return TU_UAPI_INVALID;
    header(&request.header, sizeof(request));
    request.context = session->context;
    request.handle = session->bo;
    request.offset = offset;
    request.user_va = (TuU64)(unsigned long)host;
    request.bytes = bytes;
    request.direction = direction;
    return call(TU_UAPI_BO_COPY, &request, sizeof(request));
}

TuS64 tu_transformer_launch(TuTransformer *session, TuU32 operation,
                            const TuU32 *arguments, TuU32 words,
                            TuU32 grid, TuU32 block, TuU32 shared)
{
    TuLaunchSync request = {0};
    TuU32 params[12] = {0};
    TuS64 status;

    if (!session || session->failed || !session->function ||
        operation > TU_TRANSFORMER_ARGMAX || !arguments ||
        words > 11U || !grid || grid > 16U ||
        (block != 32U && block != 128U) || shared > 4096U)
        return TU_UAPI_INVALID;
    params[0] = operation;
    for (TuU32 i = 0; i < words; ++i)
        params[i + 1U] = arguments[i];
    header(&request.header, sizeof(request));
    request.context = session->context;
    request.function = session->function;
    request.params_uva = (TuU64)(unsigned long)params;
    request.param_bytes = sizeof(params);
    request.grid = grid;
    request.block = block;
    request.shared_bytes = shared;
    status = call(TU_UAPI_LAUNCH_SYNC, &request, sizeof(request));
    if (status == TU_UAPI_EXECUTION || status == TU_UAPI_STALE)
        session->failed = 1U;
    return status;
}

TuS64 tu_transformer_step(TuTransformer *session, TuU32 position)
{
    if (!session || session->failed)
        return TU_UAPI_INVALID;
    if (position >= TU_TRANSFORMER_MAX_SEQ ||
        position != session->position) {
        session->failed = 1U;
        return TU_UAPI_INVALID;
    }
    ++session->position;
    return TU_UAPI_OK;
}

TuS64 tu_transformer_layer(TuTransformer *session, TuU32 layer,
                           TuU32 position)
{
    TuU32 base = TU_T_LAYER_BASE + layer * TU_T_LAYER_STRIDE;
    TuU32 kc = TU_T_KV(layer, TU_T_KCACHE);
    TuU32 vc = TU_T_KV(layer, TU_T_VCACHE);
    TuU32 rope = TU_T_ROPE + position * 16U;
    TuS64 status;
    TuU32 norm1[8] = {TU_T_VA(TU_T_X), TU_T_VA(TU_T_GAMMA1),
                      TU_T_VA(TU_T_N1), TU_T_VA(TU_T_MIDDLE),
                      8U, 0x3727c5acU, 0x41000000U, 0x3f800000U};
    TuU32 q[7] = {TU_T_VA(base + TU_T_WQ), TU_T_VA(TU_T_N1),
                  TU_T_VA(base + TU_T_BQ), TU_T_VA(TU_T_Q), 8U, 8U, 1U};
    TuU32 k[7] = {TU_T_VA(base + TU_T_WK), TU_T_VA(TU_T_N1),
                  TU_T_VA(base + TU_T_BK), TU_T_VA(TU_T_K), 8U, 4U, 1U};
    TuU32 v[7] = {TU_T_VA(base + TU_T_WV), TU_T_VA(TU_T_N1),
                  TU_T_VA(base + TU_T_BV), TU_T_VA(TU_T_V), 8U, 4U, 1U};
    TuU32 rotate[6] = {TU_T_VA(TU_T_Q), TU_T_VA(TU_T_K),
                       TU_T_VA(rope), TU_T_VA(rope + 8U),
                       TU_T_VA(TU_T_QR), TU_T_VA(TU_T_KR)};
    TuU32 append[5] = {TU_T_VA(TU_T_KR), TU_T_VA(TU_T_V),
                        TU_T_VA(kc + position * 16U),
                        TU_T_VA(vc + position * 16U), 4U};
    TuU32 out[7] = {TU_T_VA(base + TU_T_WO),
                    TU_T_VA(TU_T_ATTENTION), 0U,
                    TU_T_VA(TU_T_O), 8U, 8U, 0U};
    TuU32 residual1[4] = {TU_T_VA(TU_T_O), TU_T_VA(TU_T_X),
                           TU_T_VA(TU_T_RESID1), 8U};
    TuU32 norm2[8] = {TU_T_VA(TU_T_RESID1), TU_T_VA(TU_T_GAMMA2),
                      TU_T_VA(TU_T_N2), TU_T_VA(TU_T_MIDDLE),
                      8U, 0x3727c5acU, 0x41000000U, 0x3f800000U};
    TuU32 gate[7] = {TU_T_VA(base + TU_T_WG), TU_T_VA(TU_T_N2),
                     TU_T_VA(base + TU_T_BG), TU_T_VA(TU_T_GATE),
                     8U, 12U, 1U};
    TuU32 up[7] = {TU_T_VA(base + TU_T_WU), TU_T_VA(TU_T_N2),
                   TU_T_VA(base + TU_T_BU), TU_T_VA(TU_T_UP),
                   8U, 12U, 1U};
    TuU32 swiglu[5] = {TU_T_VA(TU_T_GATE), TU_T_VA(TU_T_UP),
                       TU_T_VA(TU_T_SWIGLU), 12U, 0x3f800000U};
    TuU32 down[7] = {TU_T_VA(base + TU_T_WD), TU_T_VA(TU_T_SWIGLU),
                     0U, TU_T_VA(TU_T_DOWN), 12U, 8U, 0U};
    TuU32 residual2[4] = {TU_T_VA(TU_T_DOWN), TU_T_VA(TU_T_RESID1),
                           TU_T_VA(TU_T_FINAL), 8U};

    if (!session || session->failed || !session->function || layer >= 6U ||
        position >= TU_TRANSFORMER_MAX_SEQ || position != session->position) {
        if (session)
            session->failed = 1U;
        return TU_UAPI_INVALID;
    }
#define RUN(op, args, grid, block, shared) \
    do { \
        status = tu_transformer_launch(session, op, args, \
                                      sizeof(args) / sizeof(args[0]), \
                                      grid, block, shared); \
        if (status != TU_UAPI_OK) goto failed; \
    } while (0)
    RUN(TU_TRANSFORMER_RMSNORM, norm1, 1U, 128U, 512U);
    RUN(TU_TRANSFORMER_GEMV, q, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_GEMV, k, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_GEMV, v, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_ROPE, rotate, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_APPEND, append, 1U, 32U, 0U);
    for (TuU32 head = 0; head < 2U; ++head) {
        TuU32 qk[6] = {TU_T_VA(TU_T_QR + head * 16U), TU_T_VA(kc),
                       TU_T_VA(TU_T_SCORES + head * 32U),
                       4U, position + 1U, 0x3f000000U};
        TuU32 softmax[4] = {TU_T_VA(TU_T_SCORES + head * 32U),
                            TU_T_VA(TU_T_PROBS + head * 32U),
                            TU_T_VA(TU_T_MIDDLE), position + 1U};
        TuU32 pv[5] = {TU_T_VA(TU_T_PROBS + head * 32U), TU_T_VA(vc),
                       TU_T_VA(TU_T_ATTENTION + head * 16U),
                       4U, position + 1U};
        RUN(TU_TRANSFORMER_QK, qk, 1U, 32U, 0U);
        RUN(TU_TRANSFORMER_SOFTMAX, softmax, 1U, 32U, 0U);
        RUN(TU_TRANSFORMER_PV, pv, 1U, 32U, 0U);
    }
    RUN(TU_TRANSFORMER_GEMV, out, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_RESIDUAL, residual1, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_RMSNORM, norm2, 1U, 128U, 512U);
    RUN(TU_TRANSFORMER_GEMV, gate, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_GEMV, up, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_SWIGLU, swiglu, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_GEMV, down, 1U, 32U, 0U);
    RUN(TU_TRANSFORMER_RESIDUAL, residual2, 1U, 32U, 0U);
#undef RUN
    return TU_UAPI_OK;
failed:
    session->failed = 1U;
    return status;
}

TuS64 tu_transformer_embed(TuTransformer *session, TuU32 token)
{
    TuU32 args[3] = {TU_T_VA(TU_T_EMBED), token, TU_T_VA(TU_T_X)};

    if (!session || session->failed || !session->function)
        return TU_UAPI_INVALID;
    if (token >= TU_TRANSFORMER_VOCAB ||
        session->position >= TU_TRANSFORMER_MAX_SEQ) {
        session->failed = 1U;
        return TU_UAPI_INVALID;
    }
    return tu_transformer_launch(session, TU_TRANSFORMER_EMBED,
                                 args, 3U, 1U, 32U, 0U);
}

TuS64 tu_transformer_head(TuTransformer *session)
{
    TuU32 norm[8] = {TU_T_VA(TU_T_FINAL), TU_T_VA(TU_T_GAMMA1),
                     TU_T_VA(TU_T_FINALNORM), TU_T_VA(TU_T_MIDDLE),
                     8U, 0x3727c5acU, 0x41000000U, 0x3f800000U};
    TuU32 lm[7] = {TU_T_VA(TU_T_HEAD), TU_T_VA(TU_T_FINALNORM), 0U,
                   TU_T_VA(TU_T_LOGITS), 8U, 8U, 0U};
    TuU32 argmax[3] = {TU_T_VA(TU_T_LOGITS), TU_T_VA(TU_T_TOKEN), 8U};
    TuS64 status;

    if (!session || session->failed || !session->function ||
        !session->position)
        return TU_UAPI_INVALID;
    status = tu_transformer_launch(session, TU_TRANSFORMER_RMSNORM,
                                   norm, 8U, 1U, 128U, 512U);
    if (status != TU_UAPI_OK)
        goto failed_head;
    status = tu_transformer_launch(session, TU_TRANSFORMER_GEMV,
                                   lm, 7U, 1U, 32U, 0U);
    if (status != TU_UAPI_OK)
        goto failed_head;
    status = tu_transformer_launch(session, TU_TRANSFORMER_ARGMAX,
                                   argmax, 3U, 1U, 32U, 0U);
    if (status != TU_UAPI_OK)
        goto failed_head;
    return TU_UAPI_OK;
failed_head:
    session->failed = 1U;
    return status;
}

TuS64 tu_transformer_close(TuTransformer *session)
{
    TuS64 result = TU_UAPI_OK;
    if (!session)
        return TU_UAPI_INVALID;
    if (session->module) {
        TuModuleUnload request = {0};
        header(&request.header, sizeof(request));
        request.module = session->module;
        if (call(TU_UAPI_MODULE_UNLOAD, &request, sizeof(request)) !=
            TU_UAPI_OK)
            result = TU_UAPI_EXECUTION;
        session->module = 0;
    }
    if (session->context && session->bo) {
        TuVmUnmap unmap = {0};
        TuVaRelease release = {0};
        TuBoDestroy bo = {0};
        header(&unmap.header, sizeof(unmap));
        unmap.context = session->context;
        unmap.address = TU_TRANSFORMER_VA;
        unmap.bytes = TU_TRANSFORMER_ARENA;
        /* The UAPI reports STALE if open failed before map publication. */
        if (session->mapped &&
            call(TU_UAPI_VM_UNMAP, &unmap, sizeof(unmap)) != TU_UAPI_OK)
            result = TU_UAPI_EXECUTION;
        header(&release.header, sizeof(release));
        release.context = session->context;
        release.address = TU_TRANSFORMER_VA;
        release.bytes = TU_TRANSFORMER_ARENA;
        if (session->reserved &&
            call(TU_UAPI_VA_RELEASE, &release, sizeof(release)) != TU_UAPI_OK)
            result = TU_UAPI_EXECUTION;
        header(&bo.header, sizeof(bo));
        bo.context = session->context;
        bo.handle = session->bo;
        if (call(TU_UAPI_BO_DESTROY, &bo, sizeof(bo)) != TU_UAPI_OK)
            result = TU_UAPI_EXECUTION;
    }
    /* Runtime Primary is Task-owned and reused by later prompt sessions. */
    *session = (TuTransformer){0};
    return result;
}

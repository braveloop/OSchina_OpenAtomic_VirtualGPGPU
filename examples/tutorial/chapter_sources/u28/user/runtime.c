#include "runtime.h"

static void tu_runtime_header(TuUapiHeader *header, TuU32 bytes)
{
    header->version = TU_UAPI_VERSION;
    header->size = bytes;
    header->reserved[0] = 0;
    header->reserved[1] = 0;
}

TuS64 tu_runtime_set_device(TuU32 device)
{
    TuPrimaryDevice request = {0};

    tu_runtime_header(&request.header, sizeof(request));
    request.device = device;
    return tu_gpu_request(TU_UAPI_RUNTIME_SET_DEVICE, &request,
                          sizeof(request));
}

TuS64 tu_runtime_resolve(TuRuntimeResolve *resolved)
{
    TuRuntimeResolve request = {0};
    TuS64 status;

    if (!resolved)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    status = tu_gpu_request(TU_UAPI_RUNTIME_RESOLVE, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        resolved->header.version = request.header.version;
        resolved->header.size = request.header.size;
        resolved->header.reserved[0] = request.header.reserved[0];
        resolved->header.reserved[1] = request.header.reserved[1];
        resolved->device = request.device;
        resolved->reserved = request.reserved;
        resolved->context = request.context;
        resolved->resource_epoch = request.resource_epoch;
    }
    return status;
}

static TuS64 tu_runtime_check(const TuRuntimeBuffer *buffer)
{
    TuRuntimeResolve resolved;
    TuS64 status;

    if (!buffer || !buffer->bo || !buffer->context ||
        !buffer->resource_epoch)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    return resolved.context == buffer->context &&
           resolved.resource_epoch == buffer->resource_epoch ?
           TU_UAPI_OK : TU_UAPI_STALE;
}

TuS64 tu_runtime_malloc(TuU64 bytes, TuRuntimeBuffer *buffer)
{
    TuRuntimeResolve resolved;
    TuBoCreate request = {0};
    TuS64 status;

    if (!buffer || !bytes)
        return TU_UAPI_INVALID;
    status = tu_runtime_resolve(&resolved);
    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = resolved.context;
    request.bytes = bytes;
    status = tu_gpu_request(TU_UAPI_BO_CREATE, &request,
                            sizeof(request));
    if (status != TU_UAPI_OK)
        return status;
    buffer->context = resolved.context;
    buffer->bo = request.handle;
    buffer->resource_epoch = resolved.resource_epoch;
    buffer->bytes = bytes;
    return TU_UAPI_OK;
}

TuS64 tu_runtime_copy(const TuRuntimeBuffer *buffer, TuU64 offset,
                      void *user, TuU64 bytes, TuU32 direction)
{
    TuBoCopy request = {0};
    TuS64 status = tu_runtime_check(buffer);

    if (status != TU_UAPI_OK)
        return status;
    if (!user || !bytes || offset > buffer->bytes ||
        bytes > buffer->bytes - offset)
        return TU_UAPI_INVALID;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    request.offset = offset;
    request.user_va = (TuU64)(unsigned long)user;
    request.bytes = bytes;
    request.direction = direction;
    return tu_gpu_request(TU_UAPI_BO_COPY, &request, sizeof(request));
}

TuS64 tu_runtime_free(TuRuntimeBuffer *buffer)
{
    TuBoDestroy request = {0};
    TuS64 status = tu_runtime_check(buffer);

    if (status != TU_UAPI_OK)
        return status;
    tu_runtime_header(&request.header, sizeof(request));
    request.context = buffer->context;
    request.handle = buffer->bo;
    status = tu_gpu_request(TU_UAPI_BO_DESTROY, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        buffer->context = 0;
        buffer->bo = 0;
        buffer->resource_epoch = 0;
        buffer->bytes = 0;
    }
    return status;
}


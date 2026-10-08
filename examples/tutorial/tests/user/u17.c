#include "tu_userlib.h"
#include "tu_device_abi.h"

#define PAGE64K 65536ULL
#define U17_VA 0x40000ULL

static const TuVmBindOp readonly_protect = {
    .operation = TU_VM_BIND_PROTECT,
    .permissions = TU_VM_ACCESS_R,
    .address = U17_VA,
    .bytes = PAGE64K,
};

/* Context 0 is intentionally invalid: this tests outer PTE_W precedence only. */
static const TuVmBindAsync readonly_outer = {
    .header = {.version = TU_UAPI_VERSION,
               .size = sizeof(TuVmBindAsync)},
    .count = 1U,
};

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = value->reserved[1] = 0;
}

static TuS64 submit(TuU64 context, TuU64 operations, TuU32 count,
                    TuU64 input, TuU64 *output)
{
    TuVmBindAsync request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.context = context;
    request.operations = operations;
    request.count = count;
    request.in_fence = input;
    status = tu_gpu_request(TU_UAPI_ASYNC_VM_BIND, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK)
        *output = request.out_fence;
    return status;
}

static TuS64 query(TuU64 handle, TuU32 *state, TuS64 *result)
{
    TuFenceQuery request = {0};
    TuS64 status;

    header(&request.header, sizeof(request));
    request.handle = handle;
    status = tu_gpu_request(TU_UAPI_FENCE_QUERY, &request,
                            sizeof(request));
    if (status == TU_UAPI_OK) {
        *state = request.state;
        *result = request.result;
    }
    return status;
}

static TuS64 destroy_fence(TuU64 handle)
{
    TuFenceDestroy request = {0};

    header(&request.header, sizeof(request));
    request.handle = handle;
    return tu_gpu_request(TU_UAPI_FENCE_DESTROY, &request,
                          sizeof(request));
}

int main(int slot)
{
    TuDeviceQuery device = {0};
    TuContextCreate context = {0};
    TuBoCreate bo = {0};
    TuVaReserve range = {0};
    TuVaRelease release = {0};
    TuVmBindOp operation = {0};
    TuU64 first = 0, second = 0, exiting = 0;
    TuU32 state;
    TuS64 result;

    header(&device.header, sizeof(device));
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &device,
                       sizeof(device)) != TU_UAPI_OK ||
        (device.count != 1U && device.count != 6U))
        return 1;
    header(&context.header, sizeof(context));
    context.device = (TuU32)slot % device.count;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &context,
                       sizeof(context)) != TU_UAPI_OK)
        return 2;
    header(&bo.header, sizeof(bo));
    bo.context = context.handle;
    bo.bytes = PAGE64K;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &bo,
                       sizeof(bo)) != TU_UAPI_OK)
        return 3;
    header(&range.header, sizeof(range));
    range.context = context.handle;
    range.address = U17_VA;
    range.bytes = PAGE64K;
    if (tu_gpu_request(TU_UAPI_VA_RESERVE, &range,
                       sizeof(range)) != TU_UAPI_OK)
        return 4;
    if (tu_gpu_request(TU_UAPI_ASYNC_VM_BIND,
                       (void *)(TuU64)&readonly_outer,
                       sizeof(readonly_outer)) != TU_UAPI_FAULT)
        return 12; /* Full live-handle RO request is in the kernel fixture. */
    operation.operation = TU_VM_BIND_MAP;
    operation.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    operation.address = U17_VA;
    operation.bytes = PAGE64K;
    operation.bo_handle = bo.handle;
    if (submit(context.handle, (TuU64)&operation, 0U, 0U,
               &first) != TU_UAPI_INVALID ||
        submit(context.handle, (TuU64)&operation,
               TU_VM_BIND_MAX_OPS + 1U, 0U,
               &first) != TU_UAPI_INVALID ||
        submit(context.handle, (TuU64)&operation, 1U,
               ~0ULL, &first) != TU_UAPI_STALE)
        return 5;
    if (submit(context.handle, (TuU64)&operation, 1U, 0U,
               &first) != TU_UAPI_OK || !first ||
        query(first, &state, &result) != TU_UAPI_OK ||
        state != TU_FENCE_PENDING || result != TU_UAPI_NOT_READY)
        return 6;
    if (destroy_fence(first) != TU_UAPI_BUSY ||
        submit(context.handle, (TuU64)&operation, 1U, 0U,
               &second) != TU_UAPI_BUSY)
        return 7;
    /* Accept copied the operation: these later bytes cannot alter commit. */
    operation.reserved = 1U;
    operation.bo_handle = ~0ULL;
    if (tu_user_yield() != TU_UAPI_OK ||
        query(first, &state, &result) != TU_UAPI_OK ||
        state != TU_FENCE_SUCCEEDED || result != TU_UAPI_OK)
        return 8;
    header(&release.header, sizeof(release));
    release.context = context.handle;
    release.address = U17_VA;
    release.bytes = PAGE64K;
    if (tu_gpu_request(TU_UAPI_VA_RELEASE, &release,
                       sizeof(release)) != TU_UAPI_BUSY ||
        destroy_fence(first) != TU_UAPI_OK ||
        query(first, &state, &result) != TU_UAPI_STALE)
        return 9;
    if (submit(context.handle, (TuU64)&readonly_protect, 1U,
               0U, &second) != TU_UAPI_OK ||
        query(second, &state, &result) != TU_UAPI_OK ||
        state != TU_FENCE_PENDING ||
        tu_user_yield() != TU_UAPI_OK ||
        query(second, &state, &result) != TU_UAPI_OK ||
        state != TU_FENCE_SUCCEEDED || result != TU_UAPI_OK ||
        destroy_fence(second) != TU_UAPI_OK)
        return 10;
    operation.operation = TU_VM_BIND_PROTECT;
    operation.permissions = TU_VM_ACCESS_R | TU_VM_ACCESS_W;
    operation.address = U17_VA;
    operation.bytes = PAGE64K;
    operation.bo_handle = 0;
    operation.bo_offset = 0;
    operation.reserved = 0;
    if (submit(context.handle, (TuU64)&operation, 1U, 0U,
               &exiting) != TU_UAPI_OK ||
        query(exiting, &state, &result) != TU_UAPI_OK ||
        state != TU_FENCE_PENDING)
        return 11;
    /* EXIT cancels this Task's still-WAIT_DEP bind before owner teardown. */
    return 0;
}

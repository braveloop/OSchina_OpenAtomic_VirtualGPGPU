#include "tu_userlib.h"

#define BO_BYTES 131072ULL
#define COPY_BYTES 8193U
#define COPY_OFFSET 65532ULL

static unsigned char source[COPY_BYTES];
static unsigned char target[COPY_BYTES];
static unsigned char zeros[4097];
static const unsigned char read_only_target[16] = {0x51};

static void header(TuUapiHeader *value, TuU32 bytes)
{
    value->version = TU_UAPI_VERSION;
    value->size = bytes;
    value->reserved[0] = 0;
    value->reserved[1] = 0;
}

static TuS64 copy(TuU64 context, TuU64 handle, TuU64 offset,
                  void *buffer, TuU64 bytes, TuU32 direction)
{
    TuBoCopy request = {0};

    header(&request.header, sizeof(request));
    request.context = context;
    request.handle = handle;
    request.offset = offset;
    request.user_va = (TuU64)(unsigned long)buffer;
    request.bytes = bytes;
    request.direction = direction;
    return tu_gpu_request(TU_UAPI_BO_COPY, &request, sizeof(request));
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    TuContextCreate context = {0}, other = {0};
    TuContextDestroy context_destroy = {0};
    TuBoCreate create = {0};
    TuBoDestroy destroy = {0};
    TuBoCopy bad_copy = {0};
    TuU64 first, second;
    TuU32 device;

    header(&query.header, sizeof(query));
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U))
        return 1;
    device = (TuU32)slot % query.count;
    header(&context.header, sizeof(context));
    context.device = device;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &context,
                       sizeof(context)) != TU_UAPI_OK)
        return 2;
    header(&create.header, sizeof(create));
    create.context = context.handle;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &create,
                       sizeof(create)) != TU_UAPI_INVALID || create.handle)
        return 3;
    create.bytes = 4096;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &create,
                       sizeof(create)) != TU_UAPI_INVALID || create.handle)
        return 3;
    create.bytes = BO_BYTES;
    create.header.version = 2;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &create,
                       sizeof(create)) != TU_UAPI_INVALID || create.handle)
        return 3;
    create.header.version = TU_UAPI_VERSION;
    create.header.reserved[1] = 1;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &create,
                       sizeof(create)) != TU_UAPI_INVALID || create.handle)
        return 3;
    create.header.reserved[1] = 0;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &create,
                       sizeof(create) - 1U) != TU_UAPI_INVALID ||
        create.handle)
        return 3;
    create.flags = 1;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &create,
                       sizeof(create)) != TU_UAPI_INVALID || create.handle)
        return 3;
    create.flags = 0;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &create,
                       sizeof(create)) != TU_UAPI_OK || !create.handle)
        return 3;
    first = create.handle;
    header(&context_destroy.header, sizeof(context_destroy));
    context_destroy.handle = context.handle;
    if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &context_destroy,
                       sizeof(context_destroy)) != TU_UAPI_BUSY)
        return 4;

    for (TuU32 i = 0; i < COPY_BYTES; ++i) {
        source[i] = (unsigned char)(i * 17U + (TuU32)slot * 29U + device);
        target[i] = 0xa5U;
    }
    for (TuU32 i = 0; i < sizeof(zeros); ++i)
        zeros[i] = 0xa5U;
    if (copy(context.handle, first, 0, zeros, sizeof(zeros),
             TU_BO_COPY_D2H) != TU_UAPI_OK)
        return 5;
    for (TuU32 i = 0; i < sizeof(zeros); ++i)
        if (zeros[i] != 0)
            return 6;
    if (copy(context.handle, first, COPY_OFFSET, source, COPY_BYTES,
             TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_user_yield() != TU_UAPI_OK ||
        copy(context.handle, first, COPY_OFFSET, target, COPY_BYTES,
             TU_BO_COPY_D2H) != TU_UAPI_OK)
        return 7;
    for (TuU32 i = 0; i < COPY_BYTES; ++i)
        if (target[i] != source[i])
            return 8;

    header(&bad_copy.header, sizeof(bad_copy));
    bad_copy.context = context.handle;
    bad_copy.handle = first;
    bad_copy.user_va = (TuU64)(unsigned long)target;
    bad_copy.bytes = 32;
    bad_copy.direction = TU_BO_COPY_D2H;
    bad_copy.offset = BO_BYTES - 16;
    if (tu_gpu_request(TU_UAPI_BO_COPY, &bad_copy,
                       sizeof(bad_copy)) != TU_UAPI_INVALID)
        return 9;
    bad_copy.offset = ~(TuU64)0;
    if (tu_gpu_request(TU_UAPI_BO_COPY, &bad_copy,
                       sizeof(bad_copy)) != TU_UAPI_INVALID)
        return 10;
    bad_copy.offset = 0;
    bad_copy.bytes = 0;
    if (tu_gpu_request(TU_UAPI_BO_COPY, &bad_copy,
                       sizeof(bad_copy)) != TU_UAPI_INVALID)
        return 11;
    bad_copy.bytes = 16;
    bad_copy.direction = 2;
    if (tu_gpu_request(TU_UAPI_BO_COPY, &bad_copy,
                       sizeof(bad_copy)) != TU_UAPI_INVALID)
        return 12;
    bad_copy.direction = TU_BO_COPY_H2D;
    bad_copy.user_va = ~(TuU64)0;
    if (tu_gpu_request(TU_UAPI_BO_COPY, &bad_copy,
                       sizeof(bad_copy)) != TU_UAPI_FAULT)
        return 13;
    bad_copy.user_va = 0x300000ULL;
    if (tu_gpu_request(TU_UAPI_BO_COPY, &bad_copy,
                       sizeof(bad_copy)) != TU_UAPI_FAULT)
        return 14;
    bad_copy.user_va = (TuU64)(unsigned long)read_only_target;
    bad_copy.direction = TU_BO_COPY_D2H;
    if (tu_gpu_request(TU_UAPI_BO_COPY, &bad_copy,
                       sizeof(bad_copy)) != TU_UAPI_FAULT ||
        *(volatile const unsigned char *)read_only_target != 0x51U)
        return 15;
    for (TuU32 i = 0; i < COPY_BYTES; ++i)
        if (target[i] != source[i])
            return 15;

    header(&other.header, sizeof(other));
    other.device = device;
    if (tu_gpu_request(TU_UAPI_CONTEXT_CREATE, &other,
                       sizeof(other)) != TU_UAPI_OK)
        return 16;
    header(&destroy.header, sizeof(destroy));
    destroy.context = other.handle;
    destroy.handle = first;
    if (tu_gpu_request(TU_UAPI_BO_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_STALE)
        return 17;
    context_destroy.handle = other.handle;
    if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &context_destroy,
                       sizeof(context_destroy)) != TU_UAPI_OK)
        return 18;

    destroy.context = context.handle;
    if (tu_gpu_request(TU_UAPI_BO_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_OK ||
        tu_gpu_request(TU_UAPI_BO_DESTROY, &destroy,
                       sizeof(destroy)) != TU_UAPI_STALE)
        return 19;
    create.handle = 0;
    if (tu_gpu_request(TU_UAPI_BO_CREATE, &create,
                       sizeof(create)) != TU_UAPI_OK ||
        !create.handle || create.handle == first)
        return 20;
    second = create.handle;
    for (TuU32 i = 0; i < sizeof(zeros); ++i)
        zeros[i] = 0xa5U;
    if (copy(context.handle, second, COPY_OFFSET, zeros, sizeof(zeros),
             TU_BO_COPY_D2H) != TU_UAPI_OK)
        return 21;
    for (TuU32 i = 0; i < sizeof(zeros); ++i)
        if (zeros[i] != 0)
            return 22;
    if (slot == 0) {
        destroy.handle = second;
        if (tu_gpu_request(TU_UAPI_BO_DESTROY, &destroy,
                           sizeof(destroy)) != TU_UAPI_OK)
            return 23;
        context_destroy.handle = context.handle;
        if (tu_gpu_request(TU_UAPI_CONTEXT_DESTROY, &context_destroy,
                           sizeof(context_destroy)) != TU_UAPI_OK)
            return 24;
    }
    return 0;
}

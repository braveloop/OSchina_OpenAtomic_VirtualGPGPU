#ifndef TOS_GPGPU_UAPI_H
#define TOS_GPGPU_UAPI_H

#include <timeros/types.h>

/*
 * Stable timeros user-mode runtime ABI.
 *
 * Handles are opaque and scoped to the calling task's context.  User mode
 * never receives a BAR address and cannot submit a raw command descriptor.
 */
#define TGPU_UAPI_VERSION          1U
#define TGPU_TIMEOUT_DEFAULT       100000000ULL
#define TGPU_STREAM_DEFAULT        0U

#define TGPU_SUCCESS               0
#define TGPU_ERROR_INVALID        -1
#define TGPU_ERROR_BUSY           -2
#define TGPU_ERROR_TIMEOUT        -3
#define TGPU_ERROR_STALE          -4
#define TGPU_ERROR_NO_MEMORY      -5
#define TGPU_ERROR_NOT_READY       1

typedef u32 TgpuContext;
typedef u32 TgpuMemory;
typedef u32 TgpuStream;
typedef u32 TgpuEvent;

typedef enum {
    TGPU_OP_DEVICE_GET = 0,
    TGPU_OP_CONTEXT_CREATE,
    TGPU_OP_CONTEXT_DESTROY,
    TGPU_OP_MEMORY_ALLOC,
    TGPU_OP_MEMORY_FREE,
    TGPU_OP_MEMCPY,
    TGPU_OP_STREAM_CREATE,
    TGPU_OP_STREAM_DESTROY,
    TGPU_OP_STREAM_QUERY,
    TGPU_OP_STREAM_SYNCHRONIZE,
    TGPU_OP_KERNEL_LAUNCH,
    TGPU_OP_EVENT_CREATE,
    TGPU_OP_EVENT_DESTROY,
    TGPU_OP_EVENT_RECORD,
    TGPU_OP_EVENT_QUERY,
    TGPU_OP_EVENT_SYNCHRONIZE,
} TgpuOperation;

typedef enum {
    TGPU_MEMCPY_HOST_TO_DEVICE = 1,
    TGPU_MEMCPY_DEVICE_TO_HOST = 2,
} TgpuMemcpyKind;

typedef struct {
    u32 version;
    u32 abi_version;
    u64 vram_size;
    u32 max_threads_per_block;
    u32 max_grid_blocks;
    u32 max_shared_memory;
    u32 ring_entries;
    u32 async_engine;
    u32 reserved[5];
} TgpuDeviceProperties;

typedef struct {
    u32 version;
    TgpuContext context;
} TgpuContextRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    u64 size;
    u64 device_ptr;
    TgpuMemory memory;
    u32 reserved;
} TgpuMemoryRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuMemory memory;
    u32 kind;
    u64 memory_offset;
    u64 user_ptr;
    u64 size;
} TgpuMemcpyRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuStream stream;
    u32 reserved;
} TgpuStreamRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuStream stream;
    u32 kernel_id;
    TgpuMemory args_memory;
    u32 shared_memory;
    u64 args_offset;
    u32 grid[3];
    u32 block[3];
} TgpuLaunchRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuEvent event;
    TgpuStream stream;
} TgpuEventRequest;

_Static_assert(sizeof(TgpuDeviceProperties) == 56,
               "TgpuDeviceProperties UAPI size changed");
_Static_assert(sizeof(TgpuContextRequest) == 8,
               "TgpuContextRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemoryRequest) == 32,
               "TgpuMemoryRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemcpyRequest) == 40,
               "TgpuMemcpyRequest UAPI size changed");
_Static_assert(sizeof(TgpuStreamRequest) == 16,
               "TgpuStreamRequest UAPI size changed");
_Static_assert(sizeof(TgpuLaunchRequest) == 56,
               "TgpuLaunchRequest UAPI size changed");
_Static_assert(sizeof(TgpuEventRequest) == 16,
               "TgpuEventRequest UAPI size changed");

#endif

#ifndef RVOS_GPGPU_UAPI_H
#define RVOS_GPGPU_UAPI_H

#include <rvos/types.h>

/*
 * Stable RVOS user-mode runtime ABI.
 *
 * Handles are opaque and scoped to the calling task's context.  User mode
 * never receives a BAR address and cannot submit a raw command descriptor.
 */
#define TGPU_UAPI_VERSION          17U
#define TGPU_CONTEXT_STACK_DEPTH   16U
#define TGPU_TIMEOUT_DEFAULT       100000000ULL
#define TGPU_STREAM_DEFAULT        0U

#define TGPU_SUCCESS               0
#define TGPU_ERROR_INVALID        -1
#define TGPU_ERROR_BUSY           -2
#define TGPU_ERROR_TIMEOUT        -3
#define TGPU_ERROR_STALE          -4
#define TGPU_ERROR_NO_MEMORY      -5
#define TGPU_ERROR_EXECUTION      -6
#define TGPU_ERROR_NOT_SUPPORTED  -7
#define TGPU_ERROR_NOT_READY       1

typedef u32 TgpuContext;
typedef u32 TgpuMemory;
typedef u32 TgpuStream;
typedef u32 TgpuEvent;
typedef u32 TgpuVaReservation;
typedef u32 TgpuHostMemory;
typedef u32 TgpuGraphExecutable;
typedef u32 TgpuMemPool;
typedef u64 TgpuVmFence;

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
    TGPU_OP_VA_RESERVE,
    TGPU_OP_VA_FREE,
    TGPU_OP_MEM_CREATE,
    TGPU_OP_MEM_DESTROY,
    TGPU_OP_VM_BIND,
    TGPU_OP_VM_BIND_QUERY,
    TGPU_OP_VM_BIND_WAIT,
    TGPU_OP_VM_STATS,
    TGPU_OP_DEVICE_SYNCHRONIZE,
    TGPU_OP_MEMCPY_ASYNC,
    TGPU_OP_STREAM_CREATE_CONFIG,
    TGPU_OP_STREAM_GET_FLAGS,
    TGPU_OP_STREAM_GET_PRIORITY,
    TGPU_OP_STREAM_WAIT_EVENT,
    TGPU_OP_STREAM_PRIORITY_RANGE,
    TGPU_OP_MEMCPY_2D_ASYNC,
    TGPU_OP_HOST_ALLOC,
    TGPU_OP_HOST_FREE,
    TGPU_OP_HOST_REGISTER,
    TGPU_OP_HOST_UNREGISTER,
    TGPU_OP_EVENT_CREATE_FLAGS,
    TGPU_OP_EVENT_ELAPSED_TIME,
    TGPU_OP_GRAPH_LAUNCH,
    TGPU_OP_PRELOAD_IMPORT,
    TGPU_OP_GRAPH_INSTANTIATE,
    TGPU_OP_GRAPH_EXEC_DESTROY,
    TGPU_OP_MANAGED_ALLOC,
    TGPU_OP_MANAGED_QUERY,
    TGPU_OP_MEMORY_ALLOC_ASYNC,
    TGPU_OP_MEMORY_FREE_ASYNC,
    TGPU_OP_MEM_POOL_CREATE,
    TGPU_OP_MEM_POOL_DESTROY,
    TGPU_OP_MEM_POOL_SET_ATTRIBUTE,
    TGPU_OP_MEM_POOL_GET_ATTRIBUTE,
    TGPU_OP_DEVICE_SET_MEM_POOL,
    TGPU_OP_DEVICE_GET_MEM_POOL,
    TGPU_OP_DEVICE_GET_DEFAULT_MEM_POOL,
    TGPU_OP_CONTEXT_GET_CURRENT,
    TGPU_OP_CONTEXT_SET_CURRENT,
    TGPU_OP_CONTEXT_PUSH_CURRENT,
    TGPU_OP_CONTEXT_POP_CURRENT,
    TGPU_OP_CONTEXT_GET_INFO,
    TGPU_OP_PRIMARY_CONTEXT_RETAIN,
    TGPU_OP_PRIMARY_CONTEXT_RELEASE,
    TGPU_OP_PRIMARY_CONTEXT_RESET,
    TGPU_OP_PRIMARY_CONTEXT_GET_STATE,
    TGPU_OP_TRACE_BEGIN,
    TGPU_OP_MEMCPY_D2D_ASYNC,
    TGPU_OP_TRANSPORT_ENDPOINT,
    TGPU_OP_TRANSPORT_WINDOW,
    TGPU_OP_COUNT,
} TgpuOperation;

#define TGPU_CAP_GPUVA             (1U << 0)
#define TGPU_CAP_ASYNC_VM_BIND     (1U << 1)
#define TGPU_CAP_RANGE_TLB_INV     (1U << 2)
#define TGPU_CAP_VM_PROTECT        (1U << 3)
#define TGPU_CAP_DEVICE_SYNC       (1U << 4)
#define TGPU_CAP_ASYNC_MEMCPY      (1U << 5)
#define TGPU_CAP_STREAM_CONFIG     (1U << 6)
#define TGPU_CAP_STREAM_WAIT_EVENT (1U << 7)
#define TGPU_CAP_STREAM_DEFERRED_DESTROY (1U << 8)
#define TGPU_CAP_MEMCPY_2D_ASYNC   (1U << 9)
#define TGPU_CAP_HOST_PINNED       (1U << 10)
#define TGPU_CAP_EVENT_MARKER      (1U << 11)
#define TGPU_CAP_EVENT_TIMING      (1U << 12)
#define TGPU_CAP_GRAPH             (1U << 13)
#define TGPU_CAP_PRELOAD_IMPORT    (1U << 14)
#define TGPU_CAP_MANAGED_MEMORY    (1U << 15)
#define TGPU_CAP_MEMORY_POOLS      (1U << 16)
#define TGPU_CAP_TRACE_MARKER      (1U << 17)
#define TGPU_CAP_CONTEXT_CURRENT   (1U << 18)
#define TGPU_CAP_PRIMARY_CONTEXT   (1U << 19)
#define TGPU_CAP_D2D_COPY          (1U << 20)
#define TGPU_CAP_HOST_STAGED       (1U << 21)
#define TGPU_CONTEXT_KIND_REGULAR  1U
#define TGPU_CONTEXT_KIND_PRIMARY  2U
#define TGPU_MANAGED_VA_START      0xc0000000ULL
#define TGPU_MANAGED_VA_END        0xd0000000ULL
#define TGPU_MANAGED_BLOCK_SIZE    (64U * 1024U)
#define TGPU_STREAM_NON_BLOCKING   (1U << 0)
#define TGPU_STREAM_FLAG_MASK      TGPU_STREAM_NON_BLOCKING
#define TGPU_STREAM_PRIORITY_GREATEST (-1)
#define TGPU_STREAM_PRIORITY_LEAST     0
#define TGPU_EVENT_DEFAULT         0U
#define TGPU_EVENT_BLOCKING_SYNC   (1U << 0)
#define TGPU_EVENT_DISABLE_TIMING  (1U << 1)
#define TGPU_EVENT_FLAG_MASK       (TGPU_EVENT_BLOCKING_SYNC | \
                                    TGPU_EVENT_DISABLE_TIMING)
#define TGPU_VA_FIXED              (1U << 0)
#define TGPU_VM_BIND_ASYNC         (1U << 0)
#define TGPU_VM_READ               (1U << 0)
#define TGPU_VM_WRITE              (1U << 1)
#define TGPU_VM_EXEC               (1U << 2)
#define TGPU_VM_PERMISSION_MASK    (TGPU_VM_READ | TGPU_VM_WRITE | \
                                    TGPU_VM_EXEC)
#define TGPU_VM_BIND_MAX_OPS       32U
#define TGPU_GRAPH_MAX_NODES       256U

#define TGPU_MEM_ALLOCATION_TYPE_PINNED 1U
#define TGPU_MEM_HANDLE_TYPE_NONE       0U
#define TGPU_MEM_LOCATION_TYPE_DEVICE   1U

typedef enum {
    TGPU_MEM_POOL_REUSE_FOLLOW_EVENT_DEPENDENCIES = 1,
    TGPU_MEM_POOL_REUSE_ALLOW_OPPORTUNISTIC,
    TGPU_MEM_POOL_REUSE_ALLOW_INTERNAL_DEPENDENCIES,
    TGPU_MEM_POOL_RELEASE_THRESHOLD,
    TGPU_MEM_POOL_RESERVED_MEM_CURRENT,
    TGPU_MEM_POOL_RESERVED_MEM_HIGH,
    TGPU_MEM_POOL_USED_MEM_CURRENT,
    TGPU_MEM_POOL_USED_MEM_HIGH,
} TgpuMemPoolAttribute;

typedef enum {
    TGPU_VM_BIND_MAP = 1,
    TGPU_VM_BIND_UNMAP,
    TGPU_VM_BIND_PROTECT,
} TgpuVmBindOpcode;

typedef enum {
    TGPU_MEMCPY_HOST_TO_DEVICE = 1,
    TGPU_MEMCPY_DEVICE_TO_HOST = 2,
    TGPU_MEMCPY_DEVICE_TO_DEVICE = 3,
} TgpuMemcpyKind;

typedef enum {
    TGPU_GRAPH_NODE_KERNEL = 1,
    TGPU_GRAPH_NODE_MEMCPY = 2,
    TGPU_GRAPH_NODE_EVENT_RECORD = 3,
} TgpuGraphNodeType;

typedef enum {
    TGPU_PRELOAD_WEIGHTS = 1,
    TGPU_PRELOAD_SINCOS = 2,
} TgpuPreloadKind;

typedef struct {
    u32 version;
    u32 device;
    u32 abi_version;
    u32 device_count;
    u64 vram_size;
    u32 max_threads_per_block;
    u32 max_grid_blocks;
    u32 max_shared_memory;
    u32 ring_entries;
    u32 async_engine;
    u32 vm_bind_max_ops;
    u32 gpu_page_size;
    u32 gpu_va_bits;
    u32 capabilities;
    u32 pci_bdf;
    u32 plic_irq;
    u32 reserved;
    u64 bar0;
    u64 bar2;
    u64 bar4;
} TgpuDeviceProperties;

typedef struct {
    u32 version;
    u32 device;
    TgpuContext context;
    u32 reserved;
} TgpuContextRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    u32 device;
    u32 kind;
    u32 resources_active;
    u32 resource_epoch;
    u32 flags;
    u32 retain_count;
} TgpuContextInfoRequest;

typedef struct {
    u32 version;
    u32 device;
    TgpuContext context;
    u32 flags;
    u32 active;
    u32 resource_epoch;
    u32 retain_count;
    u32 reserved;
} TgpuPrimaryContextRequest;

/*
 * DEVICE_SYNCHRONIZE captures these values at syscall entry.  The output
 * fields are diagnostic: correctness depends on the KMD-owned snapshot, not
 * on user memory remaining unchanged while the wait sleeps.
 */
typedef struct {
    u32 version;
    TgpuContext context;
    u32 stream_fence_count;
    u32 reset_generation;
    TgpuVmFence vm_fence;
} TgpuDeviceSynchronizeRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    u64 size;
    u64 device_ptr;
    TgpuMemory memory;
    u32 reserved;
} TgpuMemoryRequest;

/* Pool control uses one fixed scalar request.  CREATE consumes the allocation
 * and location fields; attribute operations consume attribute/value; device
 * operations consume device/pool.  Reserved fields must stay zero. */
typedef struct {
    u32 version;
    TgpuContext context;
    TgpuMemPool pool;
    u32 device;
    u32 attribute;
    u32 flags;
    u32 allocation_type;
    u32 handle_types;
    u32 location_type;
    int location_id;
    u64 value;
    u64 reserved;
} TgpuMemPoolRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuStream stream;
    TgpuMemPool pool;
    u32 flags;
    TgpuMemory memory;
    u64 size;
    u64 device_ptr;
} TgpuMemoryAllocAsyncRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuStream stream;
    TgpuMemory memory;
    u32 flags;
    u32 reserved;
    u64 device_ptr;
} TgpuMemoryFreeAsyncRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuMemory memory;
    u32 flags;
    u64 size;
    u64 device_ptr;
    u64 gpu_faults;
    u64 cpu_faults;
    u64 h2d_migrations;
    u64 d2h_migrations;
    u64 migration_failures;
    u64 resumes;
    u32 cpu_resident_blocks;
    u32 gpu_resident_blocks;
    u32 poisoned_blocks;
    u32 residency_generation;
} TgpuManagedRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuMemory memory;
    u32 kind;
    u64 memory_offset;
    u64 user_ptr;
    u64 size;
} TgpuMemcpyRequest;

/* MEMCPY_ASYNC is stream ordered.  fence_seqno is written by the KMD for
 * diagnostics; completion and deferred D2H errors are consumed through
 * stream/event/device synchronization rather than by trusting this value. */
typedef struct {
    u32 version;
    TgpuContext context;
    TgpuMemory memory;
    u32 kind;
    TgpuStream stream;
    u32 reserved;
    u64 memory_offset;
    u64 user_ptr;
    u64 size;
    u64 fence_seqno;
} TgpuMemcpyAsyncRequest;

/* Both VAs are interpreted in context; the handles pin their BOs until the
 * Copy Engine fence retires.  Cross-device copies use transport instead. */
typedef struct {
    u32 version;
    TgpuContext context;
    TgpuMemory source_memory;
    TgpuMemory target_memory;
    TgpuStream stream;
    u32 reserved;
    u64 source_va;
    u64 target_va;
    u64 size;
    u64 fence_seqno;
} TgpuMemcpyD2DAsyncRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    u32 device;
    u32 reset_generation;
    u32 resource_epoch;
    u32 resources_active;
} TgpuTransportEndpointRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuMemory memory;
    u32 permissions;
    u64 gpu_va;
    u64 size;
    u64 memory_offset;
} TgpuTransportWindowRequest;

/* One stream ticket describes the complete rectangle.  The device side is
 * selected by memory+memory_offset; user_ptr always names the host side. */
typedef struct {
    u32 version;
    TgpuContext context;
    TgpuMemory memory;
    u32 kind;
    TgpuStream stream;
    u32 reserved;
    u64 memory_offset;
    u64 user_ptr;
    u64 memory_pitch;
    u64 host_pitch;
    u64 width;
    u64 height;
    u64 fence_seqno;
} TgpuMemcpy2DAsyncRequest;

/* HOST_ALLOC returns a KMD-created, page-locked user mapping.  REGISTER pins
 * an existing mapping in the no-swap RVOS address space.  A same-task
 * registration wholly contained in an existing contiguous physical backing
 * joins that backing across contexts/devices.  Partially overlapping or
 * page-overlapping noncontiguous registrations are unsupported.  GPU copy
 * ordering is automatic for joined backings.  Before a CPU read, callers
 * wait for GPU writes; before a CPU write, they wait for all prior GPU reads
 * and writes, then exclude conflicting submissions during CPU access.  The
 * backing/completion tables and each backing's reader frontier are bounded;
 * exhausted capacity returns BUSY without publishing the new copy.
 * The opaque handle remains private to the explicit UMD/facade registries. */
typedef struct {
    u32 version;
    TgpuContext context;
    TgpuHostMemory host_memory;
    u32 flags;
    u64 user_ptr;
    u64 size;
} TgpuHostMemoryRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuStream stream;
    u32 reserved;
} TgpuStreamRequest;

/* STREAM_CREATE_CONFIG, GET_FLAGS, GET_PRIORITY and PRIORITY_RANGE share a
 * fixed request so new stream attributes can remain append-only UAPI ops. */
typedef struct {
    u32 version;
    TgpuContext context;
    TgpuStream stream;
    u32 flags;
    int priority;
    int least_priority;
    int greatest_priority;
    u32 reserved;
} TgpuStreamConfigRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuStream stream;
    TgpuEvent event;
    u32 flags;
    u32 reserved;
} TgpuStreamWaitEventRequest;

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

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuEvent event;
    u32 flags;
} TgpuEventCreateRequest;

/* The KMD returns the native device-model timestamp delta.  The CUDA-style
 * UMD facade converts elapsed_ns to IEEE-754 milliseconds without requiring
 * floating-point instructions in the RV64IMAC user ABI. */
typedef struct {
    u32 version;
    TgpuContext context;
    TgpuEvent start;
    TgpuEvent stop;
    u64 elapsed_ns;
} TgpuEventElapsedTimeRequest;

/* Instantiation transfers the topologically sorted template once.  KMD owns
 * the resulting executable until GRAPH_EXEC_DESTROY or context teardown. */
typedef struct {
    u32 type;
    u32 flags;
    union {
        struct {
            u32 kernel_id;
            TgpuMemory args_memory;
            u64 args_offset;
            u32 grid[3];
            u32 block[3];
            u32 shared_memory;
            u32 reserved;
        } kernel;
        struct {
            TgpuMemory memory;
            u32 kind;
            u64 memory_offset;
            u64 user_ptr;
            u64 size;
            u64 reserved[2];
        } memcpy;
        struct {
            TgpuEvent event;
            u32 reserved0;
            u64 reserved[5];
        } event;
    } payload;
} TgpuGraphNode;

typedef struct {
    u32 version;
    TgpuContext context;
    u32 node_count;
    u32 flags;
    u64 nodes;
    TgpuGraphExecutable graph_exec;
    u32 reserved;
} TgpuGraphInstantiateRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuGraphExecutable graph_exec;
    u32 flags;
} TgpuGraphExecRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuStream stream;
    TgpuGraphExecutable graph_exec;
} TgpuGraphLaunchRequest;

typedef struct {
    u32 version;
    u32 operation;
    u64 request;
    u64 request_size;
    u64 user_tick;
} TgpuTraceBeginRequest;

/* Import one immutable resource that the virtual device preloaded into
 * VRAM.  The KMD selects the physical range from kind; user mode never gets
 * to choose a BAR2 offset.  The returned BO is mapped read-only into the
 * calling context's GPUVA and is released with the normal tgpuFree path. */
typedef struct {
    u32 version;
    TgpuContext context;
    u32 kind;
    u32 flags;
    TgpuMemory memory;
    u32 reserved;
    u64 device_ptr;
    u64 size;
} TgpuPreloadImportRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuVaReservation reservation;
    u32 flags;
    u64 size;
    u64 alignment;
    u64 address;
} TgpuVaRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuMemory memory;
    u32 flags;
    u64 size;
} TgpuMemoryCreateRequest;

typedef struct {
    u32 opcode;
    u32 flags;
    TgpuMemory memory;
    u32 permissions;
    u64 va;
    u64 size;
    u64 memory_offset;
} TgpuVmBindOp;

typedef struct {
    u32 version;
    TgpuContext context;
    u32 operation_count;
    u32 flags;
    u64 operations;
    TgpuVmFence input_fence;
    TgpuVmFence output_fence;
} TgpuVmBindRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    TgpuVmFence fence;
} TgpuVmFenceRequest;

typedef struct {
    u32 version;
    TgpuContext context;
    u32 vma_count;
    u32 bo_count;
    u32 page_table_pages;
    u32 pending_binds;
    u64 bind_submitted;
    u64 bind_completed;
    u64 page_table_publishes;
    u64 range_invalidates;
    u64 reserved;
} TgpuVmStats;

_Static_assert(sizeof(TgpuDeviceProperties) == 96,
               "TgpuDeviceProperties UAPI size changed");
_Static_assert(sizeof(TgpuContextRequest) == 16,
               "TgpuContextRequest UAPI size changed");
_Static_assert(sizeof(TgpuContextInfoRequest) == 32,
               "TgpuContextInfoRequest UAPI size changed");
_Static_assert(sizeof(TgpuPrimaryContextRequest) == 32,
               "TgpuPrimaryContextRequest UAPI size changed");
_Static_assert(sizeof(TgpuDeviceSynchronizeRequest) == 24,
               "TgpuDeviceSynchronizeRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemoryRequest) == 32,
               "TgpuMemoryRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemPoolRequest) == 56,
               "TgpuMemPoolRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemoryAllocAsyncRequest) == 40,
               "TgpuMemoryAllocAsyncRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemoryFreeAsyncRequest) == 32,
               "TgpuMemoryFreeAsyncRequest UAPI size changed");
_Static_assert(sizeof(TgpuManagedRequest) == 96,
               "TgpuManagedRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemcpyRequest) == 40,
               "TgpuMemcpyRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemcpyAsyncRequest) == 56,
               "TgpuMemcpyAsyncRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemcpyD2DAsyncRequest) == 56,
               "TgpuMemcpyD2DAsyncRequest UAPI size changed");
_Static_assert(sizeof(TgpuTransportEndpointRequest) == 24,
               "TgpuTransportEndpointRequest UAPI size changed");
_Static_assert(sizeof(TgpuTransportWindowRequest) == 40,
               "TgpuTransportWindowRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemcpy2DAsyncRequest) == 80,
               "TgpuMemcpy2DAsyncRequest UAPI size changed");
_Static_assert(sizeof(TgpuHostMemoryRequest) == 32,
               "TgpuHostMemoryRequest UAPI size changed");
_Static_assert(sizeof(TgpuStreamRequest) == 16,
               "TgpuStreamRequest UAPI size changed");
_Static_assert(sizeof(TgpuStreamConfigRequest) == 32,
               "TgpuStreamConfigRequest UAPI size changed");
_Static_assert(sizeof(TgpuStreamWaitEventRequest) == 24,
               "TgpuStreamWaitEventRequest UAPI size changed");
_Static_assert(sizeof(TgpuLaunchRequest) == 56,
               "TgpuLaunchRequest UAPI size changed");
_Static_assert(sizeof(TgpuEventRequest) == 16,
               "TgpuEventRequest UAPI size changed");
_Static_assert(sizeof(TgpuEventCreateRequest) == 16,
               "TgpuEventCreateRequest UAPI size changed");
_Static_assert(sizeof(TgpuEventElapsedTimeRequest) == 24,
               "TgpuEventElapsedTimeRequest UAPI size changed");
_Static_assert(sizeof(TgpuGraphNode) == 56,
               "TgpuGraphNode UAPI size changed");
_Static_assert(sizeof(TgpuGraphInstantiateRequest) == 32,
               "TgpuGraphInstantiateRequest UAPI size changed");
_Static_assert(sizeof(TgpuGraphExecRequest) == 16,
               "TgpuGraphExecRequest UAPI size changed");
_Static_assert(sizeof(TgpuGraphLaunchRequest) == 16,
               "TgpuGraphLaunchRequest UAPI size changed");
_Static_assert(sizeof(TgpuTraceBeginRequest) == 32,
               "TgpuTraceBeginRequest UAPI size changed");
_Static_assert(sizeof(TgpuPreloadImportRequest) == 40,
               "TgpuPreloadImportRequest UAPI size changed");
_Static_assert(sizeof(TgpuVaRequest) == 40,
               "TgpuVaRequest UAPI size changed");
_Static_assert(sizeof(TgpuMemoryCreateRequest) == 24,
               "TgpuMemoryCreateRequest UAPI size changed");
_Static_assert(sizeof(TgpuVmBindOp) == 40,
               "TgpuVmBindOp UAPI size changed");
_Static_assert(sizeof(TgpuVmBindRequest) == 40,
               "TgpuVmBindRequest UAPI size changed");
_Static_assert(sizeof(TgpuVmFenceRequest) == 16,
               "TgpuVmFenceRequest UAPI size changed");
_Static_assert(sizeof(TgpuVmStats) == 64,
               "TgpuVmStats UAPI size changed");

#endif

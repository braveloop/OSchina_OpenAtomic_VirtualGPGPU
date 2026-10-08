#ifndef RVOS_TUTORIAL_UAPI_H
#define RVOS_TUTORIAL_UAPI_H

/* Private development ABI.  These scalar declarations do not include the
 * production GPU UAPI or hosted stdint.h in the freestanding RVOS guest. */
typedef unsigned int TuU32;
typedef unsigned long long TuU64;
typedef signed long long TuS64;

#define TU_UAPI_SYSCALL          0x5455U
#define TU_UAPI_VERSION          1U
#define TU_UAPI_DEVICE_QUERY     1U
#define TU_UAPI_CONTEXT_CREATE   2U
#define TU_UAPI_CONTEXT_DESTROY  3U
#define TU_UAPI_CONTEXT_INFO     4U
#define TU_UAPI_BO_CREATE        5U
#define TU_UAPI_BO_DESTROY       6U
#define TU_UAPI_BO_COPY          7U
#define TU_UAPI_VA_RESERVE       8U
#define TU_UAPI_VA_RELEASE       9U
#define TU_UAPI_VM_MAP          10U
#define TU_UAPI_VM_UNMAP        11U
#define TU_UAPI_VM_BIND         12U
#define TU_UAPI_ASYNC_VM_BIND   13U
#define TU_UAPI_FENCE_QUERY     14U
#define TU_UAPI_FENCE_DESTROY   15U
#define TU_UAPI_DRIVER_CONTEXT_CREATE 16U
#define TU_UAPI_CONTEXT_PUSH    17U
#define TU_UAPI_CONTEXT_POP     18U
#define TU_UAPI_CONTEXT_GET     19U
#define TU_UAPI_CONTEXT_SET     20U
#define TU_UAPI_PRIMARY_RETAIN  21U
#define TU_UAPI_PRIMARY_RELEASE 22U
#define TU_UAPI_PRIMARY_RESET   23U
#define TU_UAPI_PRIMARY_STATE   24U
#define TU_UAPI_RUNTIME_SET_DEVICE 25U
#define TU_UAPI_RUNTIME_RESOLVE 26U
#define TU_UAPI_MODULE_LOAD     27U
#define TU_UAPI_MODULE_UNLOAD   28U
#define TU_UAPI_FUNCTION_GET    29U
#define TU_UAPI_LAUNCH_SYNC     30U
#define TU_UAPI_STREAM_CREATE   31U
#define TU_UAPI_STREAM_DESTROY  32U
#define TU_UAPI_STREAM_QUERY    33U
#define TU_UAPI_STREAM_SYNC     34U
#define TU_UAPI_LAUNCH_ASYNC    35U
#define TU_UAPI_EVENT_CREATE    36U
#define TU_UAPI_EVENT_DESTROY   37U
#define TU_UAPI_EVENT_RECORD    38U
#define TU_UAPI_EVENT_QUERY     39U
#define TU_UAPI_EVENT_SYNC      40U
#define TU_UAPI_STREAM_WAIT_EVENT 41U
#define TU_UAPI_STREAM_CANCEL_QUEUED 42U
#define TU_UAPI_HOST_REGISTER 43U
#define TU_UAPI_HOST_UNREGISTER 44U
#define TU_UAPI_COPY_ASYNC 45U
#define TU_UAPI_COPY_2D_ASYNC 46U
#define TU_UAPI_COPY_D2D_ASYNC 47U
#define TU_UAPI_POOL_CREATE 48U
#define TU_UAPI_POOL_DESTROY 49U
#define TU_UAPI_POOL_ALLOC 50U
#define TU_UAPI_POOL_FREE 51U
#define TU_UAPI_POOL_FREE_ASYNC 52U
#define TU_UAPI_GRAPH_BEGIN 53U
#define TU_UAPI_GRAPH_END 54U
#define TU_UAPI_GRAPH_DESTROY 55U
#define TU_UAPI_GRAPH_INSTANTIATE 56U
#define TU_UAPI_GRAPH_LAUNCH 57U
#define TU_UAPI_GRAPH_EXEC_UPDATE 58U
#define TU_UAPI_GRAPH_EXEC_DESTROY 59U
#define TU_UAPI_GRAPH_LAUNCH_EXIT_TEST 60U
#define TU_HOST_ACCESS_READ 1U
#define TU_HOST_ACCESS_WRITE 2U
#define TU_MODULE_IMAGE_MAX 65536U
#define TU_MODULE_PARAMS_MAX 256U
#define TU_VM_BIND_MAP           1U
#define TU_VM_BIND_UNMAP         2U
#define TU_VM_BIND_PROTECT       3U
#define TU_VM_BIND_MAX_OPS       8U
#define TU_FENCE_PENDING         1U
#define TU_FENCE_SUCCEEDED       2U
#define TU_FENCE_FAILED          3U
#define TU_UAPI_YIELD            124U
#define TU_UAPI_EXIT             93U

#define TU_UAPI_OK                0LL
#define TU_UAPI_NOT_READY         1LL
#define TU_UAPI_INVALID         -1LL
#define TU_UAPI_BUSY            -2LL
#define TU_UAPI_TIMEOUT         -3LL
#define TU_UAPI_STALE           -4LL
#define TU_UAPI_NO_MEMORY       -5LL
#define TU_UAPI_EXECUTION       -6LL
#define TU_UAPI_NOT_SUPPORTED   -7LL
#define TU_UAPI_FAULT           -8LL
#define TU_UAPI_CANCELLED       -9LL
#define TU_CONTEXT_ACTIVE        1U
#define TU_BO_COPY_H2D           0U
#define TU_BO_COPY_D2H           1U

typedef struct TuUapiHeader {
    TuU32 version;
    TuU32 size;
    TuU32 reserved[2];
} TuUapiHeader;

typedef struct TuDeviceQuery {
    TuUapiHeader header;
    TuU32 ordinal;
    TuU32 count;
    TuU32 device_version;
    TuU32 caps;
    TuU64 vram_bytes;
} TuDeviceQuery;

typedef struct TuContextCreate {
    TuUapiHeader header;
    TuU32 device;
    TuU32 flags;
    TuU64 handle;
} TuContextCreate;

typedef struct TuContextDestroy {
    TuUapiHeader header;
    TuU64 handle;
} TuContextDestroy;

typedef struct TuContextInfo {
    TuUapiHeader header;
    TuU64 handle;
    TuU32 device;
    TuU32 state;
    TuU64 device_generation;
} TuContextInfo;

typedef struct TuBoCreate {
    TuUapiHeader header;
    TuU64 context;
    TuU64 bytes;
    TuU64 handle;
    TuU32 flags;
    TuU32 reserved;
} TuBoCreate;

typedef struct TuBoDestroy {
    TuUapiHeader header;
    TuU64 context;
    TuU64 handle;
} TuBoDestroy;

typedef struct TuBoCopy {
    TuUapiHeader header;
    TuU64 context;
    TuU64 handle;
    TuU64 offset;
    TuU64 user_va;
    TuU64 bytes;
    TuU32 direction;
    TuU32 reserved;
} TuBoCopy;

typedef struct TuVaReserve {
    TuUapiHeader header;
    TuU64 context;
    TuU64 address;
    TuU64 bytes;
    TuU32 flags;
    TuU32 reserved;
} TuVaReserve;

typedef struct TuVaRelease {
    TuUapiHeader header;
    TuU64 context;
    TuU64 address;
    TuU64 bytes;
} TuVaRelease;

typedef struct TuVmMap {
    TuUapiHeader header;
    TuU64 context;
    TuU64 address;
    TuU64 bo_handle;
    TuU64 bo_offset;
    TuU64 bytes;
    TuU32 permissions;
    TuU32 reserved;
} TuVmMap;

typedef struct TuVmUnmap {
    TuUapiHeader header;
    TuU64 context;
    TuU64 address;
    TuU64 bytes;
} TuVmUnmap;

typedef struct TuVmBind {
    TuUapiHeader header;
    TuU64 context;
    TuU64 operations;
    TuU32 count;
    TuU32 flags;
} TuVmBind;

typedef struct TuVmBindOp {
    TuU32 operation;
    TuU32 permissions;
    TuU64 address;
    TuU64 bytes;
    TuU64 bo_handle;
    TuU64 bo_offset;
    TuU64 reserved;
} TuVmBindOp;

typedef struct TuVmBindAsync {
    TuUapiHeader header;
    TuU64 context;
    TuU64 operations;
    TuU32 count;
    TuU32 flags;
    TuU64 in_fence;
    TuU64 out_fence;
} TuVmBindAsync;

typedef struct TuFenceQuery {
    TuUapiHeader header;
    TuU64 handle;
    TuU32 state;
    TuU32 reserved;
    TuS64 result;
} TuFenceQuery;

typedef struct TuFenceDestroy {
    TuUapiHeader header;
    TuU64 handle;
} TuFenceDestroy;

typedef struct TuCurrent {
    TuUapiHeader header;
    TuU64 handle;
} TuCurrent;

typedef struct TuPrimaryRetain {
    TuUapiHeader header;
    TuU32 device;
    TuU32 flags;
    TuU64 handle;
} TuPrimaryRetain;

typedef struct TuPrimaryDevice {
    TuUapiHeader header;
    TuU32 device;
    TuU32 reserved;
} TuPrimaryDevice;

typedef struct TuPrimaryState {
    TuUapiHeader header;
    TuU32 device;
    TuU32 flags;
    TuU32 active;
    TuU32 retain_count;
    TuU64 handle;
    TuU64 resource_epoch;
} TuPrimaryState;

typedef struct TuRuntimeResolve {
    TuUapiHeader header;
    TuU32 device;
    TuU32 reserved;
    TuU64 context;
    TuU64 resource_epoch;
} TuRuntimeResolve;

typedef struct TuModuleLoad {
    TuUapiHeader header;
    TuU64 context;
    TuU64 image_uva;
    TuU32 image_bytes;
    TuU32 param_bytes;
    TuU32 entry_offset;
    TuU32 reserved;
    TuU64 module;
} TuModuleLoad;

typedef struct TuModuleUnload {
    TuUapiHeader header;
    TuU64 module;
} TuModuleUnload;

typedef struct TuFunctionGet {
    TuUapiHeader header;
    TuU64 module;
    char name[8];
    TuU64 function;
} TuFunctionGet;

typedef struct TuLaunchSync {
    TuUapiHeader header;
    TuU64 context;
    TuU64 function;
    TuU64 params_uva;
    TuU32 param_bytes;
    TuU32 grid;
    TuU32 block;
    TuU32 shared_bytes;
} TuLaunchSync;

typedef struct TuStreamCreate {
    TuUapiHeader header;
    TuU64 context;
    TuU32 flags;
    TuU32 reserved;
    TuU64 stream;
} TuStreamCreate;

typedef struct TuStreamHandle {
    TuUapiHeader header;
    TuU64 stream;
} TuStreamHandle;

typedef struct TuLaunchAsync {
    TuUapiHeader header;
    TuU64 context;
    TuU64 stream;
    TuU64 function;
    TuU64 params_uva;
    TuU32 param_bytes;
    TuU32 grid;
    TuU32 block;
    TuU32 shared_bytes;
} TuLaunchAsync;

typedef struct TuEventCreate {
    TuUapiHeader header;
    TuU64 context;
    TuU32 flags;
    TuU32 reserved;
    TuU64 event;
} TuEventCreate;

typedef struct TuEventHandle {
    TuUapiHeader header;
    TuU64 event;
} TuEventHandle;

typedef struct TuEventStreamOp {
    TuUapiHeader header;
    TuU64 event;
    TuU64 stream;
} TuEventStreamOp;

typedef struct TuHostRegister {
    TuUapiHeader header;
    TuU64 user_va;
    TuU64 bytes;
    TuU32 access;
    TuU32 reserved;
    TuU64 pin;
} TuHostRegister;

typedef struct TuHostUnregister {
    TuUapiHeader header;
    TuU64 pin;
} TuHostUnregister;

typedef struct TuCopyAsync {
    TuUapiHeader header;
    TuU64 context;
    TuU64 stream;
    TuU64 pin;
    TuU64 host_offset;
    TuU64 bo;
    TuU64 bo_offset;
    TuU64 bytes;
    TuU32 direction;
    TuU32 reserved;
} TuCopyAsync;

/* A Graph is a mutable captured template; an Exec is a separate compiled
 * handle.  Every pointer-bearing request is copied before kernel mutation. */
typedef struct TuGraphBegin {
    TuUapiHeader header;
    TuU64 context;
    TuU64 stream;
    TuU32 flags;
    TuU32 reserved;
} TuGraphBegin;

typedef struct TuGraphEnd {
    TuUapiHeader header;
    TuU64 stream;
    TuU64 graph;
} TuGraphEnd;

typedef struct TuGraphHandle {
    TuUapiHeader header;
    TuU64 graph;
} TuGraphHandle;

typedef struct TuGraphInstantiate {
    TuUapiHeader header;
    TuU64 graph;
    TuU64 exec;
} TuGraphInstantiate;

typedef struct TuGraphLaunch {
    TuUapiHeader header;
    TuU64 exec;
    TuU64 stream;
} TuGraphLaunch;

typedef struct TuGraphExecUpdate {
    TuUapiHeader header;
    TuU64 exec;
    TuU64 graph;
} TuGraphExecUpdate;

typedef struct TuGraphExecDestroy {
    TuUapiHeader header;
    TuU64 exec;
} TuGraphExecDestroy;

typedef struct TuCopy2DAsync {
    TuUapiHeader header;
    TuU64 context;
    TuU64 stream;
    TuU64 pin;
    TuU64 host_offset;
    TuU64 bo;
    TuU64 bo_offset;
    TuU64 width_bytes;
    TuU64 height;
    TuU64 host_pitch;
    TuU64 bo_pitch;
    TuU32 direction;
    TuU32 reserved;
} TuCopy2DAsync;

typedef struct TuCopyD2DAsync {
    TuUapiHeader header;
    TuU64 context;
    TuU64 stream;
    TuU64 src_va;
    TuU64 dst_va;
    TuU64 bytes;
    TuU32 flags;
    TuU32 reserved;
} TuCopyD2DAsync;

typedef struct TuPoolCreate {
    TuUapiHeader header;
    TuU64 context;
    TuU64 capacity_bytes;
    TuU32 flags;
    TuU32 reserved;
    TuU64 pool;
} TuPoolCreate;

typedef struct TuPoolDestroy {
    TuUapiHeader header;
    TuU64 pool;
} TuPoolDestroy;

typedef struct TuPoolAlloc {
    TuUapiHeader header;
    TuU64 pool;
    TuU64 bytes;
    TuU32 flags;
    TuU32 reserved;
    TuU64 block;
    TuU64 bo;
    TuU64 bo_offset;
    TuU64 gpu_va;
} TuPoolAlloc;

typedef struct TuPoolFree {
    TuUapiHeader header;
    TuU64 pool;
    TuU64 block;
} TuPoolFree;

typedef struct TuPoolFreeAsync {
    TuUapiHeader header;
    TuU64 context;
    TuU64 stream;
    TuU64 pool;
    TuU64 block;
} TuPoolFreeAsync;

_Static_assert(sizeof(TuU32) == 4 && sizeof(TuU64) == 8 &&
               sizeof(TuS64) == 8, "UAPI scalar widths");
_Static_assert(_Alignof(TuU32) == 4 && _Alignof(TuU64) == 8 &&
               _Alignof(TuS64) == 8, "UAPI scalar alignment");
_Static_assert(sizeof(TuUapiHeader) == 16 &&
               _Alignof(TuUapiHeader) == 4 &&
               __builtin_offsetof(TuUapiHeader, reserved) == 8,
               "UAPI header layout");
_Static_assert(sizeof(TuDeviceQuery) == 40 &&
               _Alignof(TuDeviceQuery) == 8 &&
               __builtin_offsetof(TuDeviceQuery, ordinal) == 16 &&
               __builtin_offsetof(TuDeviceQuery, count) == 20 &&
               __builtin_offsetof(TuDeviceQuery, device_version) == 24 &&
               __builtin_offsetof(TuDeviceQuery, caps) == 28 &&
               __builtin_offsetof(TuDeviceQuery, vram_bytes) == 32,
               "device query layout");
_Static_assert(sizeof(TuContextCreate) == 32 &&
               _Alignof(TuContextCreate) == 8 &&
               __builtin_offsetof(TuContextCreate, device) == 16 &&
               __builtin_offsetof(TuContextCreate, flags) == 20 &&
               __builtin_offsetof(TuContextCreate, handle) == 24,
               "context create layout");
_Static_assert(sizeof(TuContextDestroy) == 24 &&
               _Alignof(TuContextDestroy) == 8 &&
               __builtin_offsetof(TuContextDestroy, handle) == 16,
               "context destroy layout");
_Static_assert(sizeof(TuContextInfo) == 40 &&
               _Alignof(TuContextInfo) == 8 &&
               __builtin_offsetof(TuContextInfo, handle) == 16 &&
               __builtin_offsetof(TuContextInfo, device) == 24 &&
               __builtin_offsetof(TuContextInfo, state) == 28 &&
               __builtin_offsetof(TuContextInfo, device_generation) == 32,
               "context info layout");
_Static_assert(sizeof(TuBoCreate) == 48 &&
               _Alignof(TuBoCreate) == 8 &&
               __builtin_offsetof(TuBoCreate, context) == 16 &&
               __builtin_offsetof(TuBoCreate, bytes) == 24 &&
               __builtin_offsetof(TuBoCreate, handle) == 32 &&
               __builtin_offsetof(TuBoCreate, flags) == 40 &&
               __builtin_offsetof(TuBoCreate, reserved) == 44,
               "BO create layout");
_Static_assert(sizeof(TuBoDestroy) == 32 &&
               _Alignof(TuBoDestroy) == 8 &&
               __builtin_offsetof(TuBoDestroy, context) == 16 &&
               __builtin_offsetof(TuBoDestroy, handle) == 24,
               "BO destroy layout");
_Static_assert(sizeof(TuBoCopy) == 64 &&
               _Alignof(TuBoCopy) == 8 &&
               __builtin_offsetof(TuBoCopy, context) == 16 &&
               __builtin_offsetof(TuBoCopy, handle) == 24 &&
               __builtin_offsetof(TuBoCopy, offset) == 32 &&
               __builtin_offsetof(TuBoCopy, user_va) == 40 &&
               __builtin_offsetof(TuBoCopy, bytes) == 48 &&
               __builtin_offsetof(TuBoCopy, direction) == 56 &&
               __builtin_offsetof(TuBoCopy, reserved) == 60,
               "BO copy layout");
_Static_assert(sizeof(TuVaReserve) == 48 &&
               _Alignof(TuVaReserve) == 8 &&
               __builtin_offsetof(TuVaReserve, context) == 16 &&
               __builtin_offsetof(TuVaReserve, address) == 24 &&
               __builtin_offsetof(TuVaReserve, bytes) == 32 &&
               __builtin_offsetof(TuVaReserve, flags) == 40 &&
               __builtin_offsetof(TuVaReserve, reserved) == 44,
               "VA reserve layout");
_Static_assert(sizeof(TuVaRelease) == 40 &&
               _Alignof(TuVaRelease) == 8 &&
               __builtin_offsetof(TuVaRelease, context) == 16 &&
               __builtin_offsetof(TuVaRelease, address) == 24 &&
               __builtin_offsetof(TuVaRelease, bytes) == 32,
               "VA release layout");
_Static_assert(sizeof(TuVmMap) == 64 && _Alignof(TuVmMap) == 8 &&
               __builtin_offsetof(TuVmMap, context) == 16 &&
               __builtin_offsetof(TuVmMap, address) == 24 &&
               __builtin_offsetof(TuVmMap, bo_handle) == 32 &&
               __builtin_offsetof(TuVmMap, bo_offset) == 40 &&
               __builtin_offsetof(TuVmMap, bytes) == 48 &&
               __builtin_offsetof(TuVmMap, permissions) == 56 &&
               __builtin_offsetof(TuVmMap, reserved) == 60,
               "VM map layout");
_Static_assert(sizeof(TuVmUnmap) == 40 && _Alignof(TuVmUnmap) == 8 &&
               __builtin_offsetof(TuVmUnmap, context) == 16 &&
               __builtin_offsetof(TuVmUnmap, address) == 24 &&
               __builtin_offsetof(TuVmUnmap, bytes) == 32,
               "VM unmap layout");
_Static_assert(sizeof(TuVmBind) == 40 && _Alignof(TuVmBind) == 8 &&
               __builtin_offsetof(TuVmBind, context) == 16 &&
               __builtin_offsetof(TuVmBind, operations) == 24 &&
               __builtin_offsetof(TuVmBind, count) == 32 &&
               __builtin_offsetof(TuVmBind, flags) == 36,
               "VM bind layout");
_Static_assert(sizeof(TuVmBindOp) == 48 && _Alignof(TuVmBindOp) == 8 &&
               __builtin_offsetof(TuVmBindOp, operation) == 0 &&
               __builtin_offsetof(TuVmBindOp, permissions) == 4 &&
               __builtin_offsetof(TuVmBindOp, address) == 8 &&
               __builtin_offsetof(TuVmBindOp, bytes) == 16 &&
               __builtin_offsetof(TuVmBindOp, bo_handle) == 24 &&
               __builtin_offsetof(TuVmBindOp, bo_offset) == 32 &&
               __builtin_offsetof(TuVmBindOp, reserved) == 40,
               "VM bind operation layout");
_Static_assert(sizeof(TuVmBindAsync) == 56 &&
               _Alignof(TuVmBindAsync) == 8 &&
               __builtin_offsetof(TuVmBindAsync, context) == 16 &&
               __builtin_offsetof(TuVmBindAsync, operations) == 24 &&
               __builtin_offsetof(TuVmBindAsync, count) == 32 &&
               __builtin_offsetof(TuVmBindAsync, flags) == 36 &&
               __builtin_offsetof(TuVmBindAsync, in_fence) == 40 &&
               __builtin_offsetof(TuVmBindAsync, out_fence) == 48,
               "async VM bind layout");
_Static_assert(sizeof(TuFenceQuery) == 40 &&
               _Alignof(TuFenceQuery) == 8 &&
               __builtin_offsetof(TuFenceQuery, handle) == 16 &&
               __builtin_offsetof(TuFenceQuery, state) == 24 &&
               __builtin_offsetof(TuFenceQuery, reserved) == 28 &&
               __builtin_offsetof(TuFenceQuery, result) == 32,
               "fence query layout");
_Static_assert(sizeof(TuFenceDestroy) == 24 &&
               _Alignof(TuFenceDestroy) == 8 &&
               __builtin_offsetof(TuFenceDestroy, handle) == 16,
               "fence destroy layout");
_Static_assert(sizeof(TuCurrent) == 24 &&
               _Alignof(TuCurrent) == 8 &&
               __builtin_offsetof(TuCurrent, handle) == 16,
               "current Context layout");
_Static_assert(sizeof(TuPrimaryRetain) == 32 &&
               _Alignof(TuPrimaryRetain) == 8 &&
               __builtin_offsetof(TuPrimaryRetain, device) == 16 &&
               __builtin_offsetof(TuPrimaryRetain, flags) == 20 &&
               __builtin_offsetof(TuPrimaryRetain, handle) == 24,
               "primary retain layout");
_Static_assert(sizeof(TuPrimaryDevice) == 24 &&
               _Alignof(TuPrimaryDevice) == 4 &&
               __builtin_offsetof(TuPrimaryDevice, device) == 16 &&
               __builtin_offsetof(TuPrimaryDevice, reserved) == 20,
               "primary device layout");
_Static_assert(sizeof(TuPrimaryState) == 48 &&
               _Alignof(TuPrimaryState) == 8 &&
               __builtin_offsetof(TuPrimaryState, device) == 16 &&
               __builtin_offsetof(TuPrimaryState, flags) == 20 &&
               __builtin_offsetof(TuPrimaryState, active) == 24 &&
               __builtin_offsetof(TuPrimaryState, retain_count) == 28 &&
               __builtin_offsetof(TuPrimaryState, handle) == 32 &&
               __builtin_offsetof(TuPrimaryState, resource_epoch) == 40,
               "primary state layout");
_Static_assert(sizeof(TuRuntimeResolve) == 40 &&
               _Alignof(TuRuntimeResolve) == 8 &&
               __builtin_offsetof(TuRuntimeResolve, device) == 16 &&
               __builtin_offsetof(TuRuntimeResolve, reserved) == 20 &&
               __builtin_offsetof(TuRuntimeResolve, context) == 24 &&
               __builtin_offsetof(TuRuntimeResolve, resource_epoch) == 32,
               "runtime resolve layout");
_Static_assert(sizeof(TuModuleLoad) == 56 &&
               _Alignof(TuModuleLoad) == 8 &&
               __builtin_offsetof(TuModuleLoad, context) == 16 &&
               __builtin_offsetof(TuModuleLoad, image_uva) == 24 &&
               __builtin_offsetof(TuModuleLoad, image_bytes) == 32 &&
               __builtin_offsetof(TuModuleLoad, param_bytes) == 36 &&
               __builtin_offsetof(TuModuleLoad, entry_offset) == 40 &&
               __builtin_offsetof(TuModuleLoad, reserved) == 44 &&
               __builtin_offsetof(TuModuleLoad, module) == 48,
               "module load layout");
_Static_assert(sizeof(TuModuleUnload) == 24 &&
               _Alignof(TuModuleUnload) == 8 &&
               __builtin_offsetof(TuModuleUnload, module) == 16,
               "module unload layout");
_Static_assert(sizeof(TuFunctionGet) == 40 &&
               _Alignof(TuFunctionGet) == 8 &&
               __builtin_offsetof(TuFunctionGet, module) == 16 &&
               __builtin_offsetof(TuFunctionGet, name) == 24 &&
               __builtin_offsetof(TuFunctionGet, function) == 32,
               "function get layout");
_Static_assert(sizeof(TuLaunchSync) == 56 &&
               _Alignof(TuLaunchSync) == 8 &&
               __builtin_offsetof(TuLaunchSync, context) == 16 &&
               __builtin_offsetof(TuLaunchSync, function) == 24 &&
               __builtin_offsetof(TuLaunchSync, params_uva) == 32 &&
               __builtin_offsetof(TuLaunchSync, param_bytes) == 40 &&
               __builtin_offsetof(TuLaunchSync, grid) == 44 &&
               __builtin_offsetof(TuLaunchSync, block) == 48 &&
               __builtin_offsetof(TuLaunchSync, shared_bytes) == 52,
               "sync launch layout");
_Static_assert(sizeof(TuStreamCreate) == 40 &&
               _Alignof(TuStreamCreate) == 8 &&
               __builtin_offsetof(TuStreamCreate, context) == 16 &&
               __builtin_offsetof(TuStreamCreate, flags) == 24 &&
               __builtin_offsetof(TuStreamCreate, reserved) == 28 &&
               __builtin_offsetof(TuStreamCreate, stream) == 32,
               "stream create layout");
_Static_assert(sizeof(TuStreamHandle) == 24 &&
               _Alignof(TuStreamHandle) == 8 &&
               __builtin_offsetof(TuStreamHandle, stream) == 16,
               "stream handle layout");
_Static_assert(sizeof(TuLaunchAsync) == 64 &&
               _Alignof(TuLaunchAsync) == 8 &&
               __builtin_offsetof(TuLaunchAsync, context) == 16 &&
               __builtin_offsetof(TuLaunchAsync, stream) == 24 &&
               __builtin_offsetof(TuLaunchAsync, function) == 32 &&
               __builtin_offsetof(TuLaunchAsync, params_uva) == 40 &&
               __builtin_offsetof(TuLaunchAsync, param_bytes) == 48 &&
               __builtin_offsetof(TuLaunchAsync, grid) == 52 &&
               __builtin_offsetof(TuLaunchAsync, block) == 56 &&
               __builtin_offsetof(TuLaunchAsync, shared_bytes) == 60,
               "async launch layout");
_Static_assert(sizeof(TuEventCreate) == 40 &&
               _Alignof(TuEventCreate) == 8 &&
               __builtin_offsetof(TuEventCreate, context) == 16 &&
               __builtin_offsetof(TuEventCreate, flags) == 24 &&
               __builtin_offsetof(TuEventCreate, reserved) == 28 &&
               __builtin_offsetof(TuEventCreate, event) == 32,
               "event create layout");
_Static_assert(sizeof(TuEventHandle) == 24 &&
               _Alignof(TuEventHandle) == 8 &&
               __builtin_offsetof(TuEventHandle, event) == 16,
               "event handle layout");
_Static_assert(sizeof(TuEventStreamOp) == 32 &&
               _Alignof(TuEventStreamOp) == 8 &&
               __builtin_offsetof(TuEventStreamOp, event) == 16 &&
               __builtin_offsetof(TuEventStreamOp, stream) == 24,
               "event stream layout");
_Static_assert(sizeof(TuHostRegister) == 48 &&
               _Alignof(TuHostRegister) == 8 &&
               __builtin_offsetof(TuHostRegister, user_va) == 16 &&
               __builtin_offsetof(TuHostRegister, bytes) == 24 &&
               __builtin_offsetof(TuHostRegister, access) == 32 &&
               __builtin_offsetof(TuHostRegister, reserved) == 36 &&
               __builtin_offsetof(TuHostRegister, pin) == 40,
               "host register layout");
_Static_assert(sizeof(TuHostUnregister) == 24 &&
               _Alignof(TuHostUnregister) == 8 &&
               __builtin_offsetof(TuHostUnregister, pin) == 16,
               "host unregister layout");
_Static_assert(sizeof(TuCopyAsync) == 80 &&
               _Alignof(TuCopyAsync) == 8 &&
               __builtin_offsetof(TuCopyAsync, context) == 16 &&
               __builtin_offsetof(TuCopyAsync, stream) == 24 &&
               __builtin_offsetof(TuCopyAsync, pin) == 32 &&
               __builtin_offsetof(TuCopyAsync, host_offset) == 40 &&
               __builtin_offsetof(TuCopyAsync, bo) == 48 &&
               __builtin_offsetof(TuCopyAsync, bo_offset) == 56 &&
               __builtin_offsetof(TuCopyAsync, bytes) == 64 &&
               __builtin_offsetof(TuCopyAsync, direction) == 72 &&
               __builtin_offsetof(TuCopyAsync, reserved) == 76,
               "async copy layout");
_Static_assert(sizeof(TuGraphBegin) == 40 &&
               __builtin_offsetof(TuGraphBegin, context) == 16 &&
               __builtin_offsetof(TuGraphBegin, stream) == 24 &&
               __builtin_offsetof(TuGraphBegin, flags) == 32,
               "graph begin layout");
_Static_assert(sizeof(TuGraphEnd) == 32 &&
               __builtin_offsetof(TuGraphEnd, graph) == 24,
               "graph end layout");
_Static_assert(sizeof(TuGraphHandle) == 24 &&
               sizeof(TuGraphInstantiate) == 32 &&
               sizeof(TuGraphLaunch) == 32 &&
               sizeof(TuGraphExecUpdate) == 32 &&
               sizeof(TuGraphExecDestroy) == 24,
               "graph handle layouts");
_Static_assert(sizeof(TuCopy2DAsync) == 104 &&
               _Alignof(TuCopy2DAsync) == 8 &&
               __builtin_offsetof(TuCopy2DAsync, context) == 16 &&
               __builtin_offsetof(TuCopy2DAsync, stream) == 24 &&
               __builtin_offsetof(TuCopy2DAsync, pin) == 32 &&
               __builtin_offsetof(TuCopy2DAsync, host_offset) == 40 &&
               __builtin_offsetof(TuCopy2DAsync, bo) == 48 &&
               __builtin_offsetof(TuCopy2DAsync, bo_offset) == 56 &&
               __builtin_offsetof(TuCopy2DAsync, width_bytes) == 64 &&
               __builtin_offsetof(TuCopy2DAsync, height) == 72 &&
               __builtin_offsetof(TuCopy2DAsync, host_pitch) == 80 &&
               __builtin_offsetof(TuCopy2DAsync, bo_pitch) == 88 &&
               __builtin_offsetof(TuCopy2DAsync, direction) == 96 &&
               __builtin_offsetof(TuCopy2DAsync, reserved) == 100,
               "2D async copy layout");
_Static_assert(sizeof(TuCopyD2DAsync) == 64 &&
               _Alignof(TuCopyD2DAsync) == 8 &&
               __builtin_offsetof(TuCopyD2DAsync, context) == 16 &&
               __builtin_offsetof(TuCopyD2DAsync, stream) == 24 &&
               __builtin_offsetof(TuCopyD2DAsync, src_va) == 32 &&
               __builtin_offsetof(TuCopyD2DAsync, dst_va) == 40 &&
               __builtin_offsetof(TuCopyD2DAsync, bytes) == 48 &&
               __builtin_offsetof(TuCopyD2DAsync, flags) == 56 &&
               __builtin_offsetof(TuCopyD2DAsync, reserved) == 60,
               "D2D async copy layout");
_Static_assert(sizeof(TuPoolCreate) == 48 &&
               _Alignof(TuPoolCreate) == 8 &&
               __builtin_offsetof(TuPoolCreate, context) == 16 &&
               __builtin_offsetof(TuPoolCreate, capacity_bytes) == 24 &&
               __builtin_offsetof(TuPoolCreate, flags) == 32 &&
               __builtin_offsetof(TuPoolCreate, reserved) == 36 &&
               __builtin_offsetof(TuPoolCreate, pool) == 40,
               "pool create layout");
_Static_assert(sizeof(TuPoolDestroy) == 24 &&
               _Alignof(TuPoolDestroy) == 8 &&
               __builtin_offsetof(TuPoolDestroy, pool) == 16,
               "pool destroy layout");
_Static_assert(sizeof(TuPoolAlloc) == 72 &&
               _Alignof(TuPoolAlloc) == 8 &&
               __builtin_offsetof(TuPoolAlloc, pool) == 16 &&
               __builtin_offsetof(TuPoolAlloc, bytes) == 24 &&
               __builtin_offsetof(TuPoolAlloc, flags) == 32 &&
               __builtin_offsetof(TuPoolAlloc, reserved) == 36 &&
               __builtin_offsetof(TuPoolAlloc, block) == 40 &&
               __builtin_offsetof(TuPoolAlloc, bo) == 48 &&
               __builtin_offsetof(TuPoolAlloc, bo_offset) == 56 &&
               __builtin_offsetof(TuPoolAlloc, gpu_va) == 64,
               "pool alloc layout");
_Static_assert(sizeof(TuPoolFree) == 32 &&
               _Alignof(TuPoolFree) == 8 &&
               __builtin_offsetof(TuPoolFree, pool) == 16 &&
               __builtin_offsetof(TuPoolFree, block) == 24,
               "pool free layout");
_Static_assert(sizeof(TuPoolFreeAsync) == 48 &&
               _Alignof(TuPoolFreeAsync) == 8 &&
               __builtin_offsetof(TuPoolFreeAsync, context) == 16 &&
               __builtin_offsetof(TuPoolFreeAsync, stream) == 24 &&
               __builtin_offsetof(TuPoolFreeAsync, pool) == 32 &&
               __builtin_offsetof(TuPoolFreeAsync, block) == 40,
               "async pool free layout");

#endif

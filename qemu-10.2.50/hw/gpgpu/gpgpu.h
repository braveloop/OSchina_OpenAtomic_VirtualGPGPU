/*
 * QEMU Educational GPGPU Device
 *
 * Copyright (c) 2024-2025
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_GPGPU_H
#define HW_GPGPU_H

#include "hw/pci/pci_device.h"
#include "hw/pci/pci_ids.h"
#include "qom/object.h"
#include "../../../userspace/include/abi/gpgpu_abi.h"
#include "../../../userspace/include/abi/gpgpu_trace.h"
#include "gpgpu_core.h"
#include "gpgpu_trace.h"

/*
 * ============================================================================
 * 设备类型定义
 * ============================================================================
 * TYPE_GPGPU: QOM (QEMU Object Model) 类型名称，用于设备注册和查找
 * GPGPU() 宏: 类型安全的类型转换宏，将 Object* 转换为 GPGPUState*
 */
#define TYPE_GPGPU "gpgpu"
OBJECT_DECLARE_SIMPLE_TYPE(GPGPUState, GPGPU)

/* PCI IDs and wire formats are defined in gpgpu_abi.h. */
#define GPGPU_REVISION          0x01        /* 硬件版本号 */
#define GPGPU_CLASS_CODE        PCI_CLASS_DISPLAY_3D  /* 0x0302: 3D Controller */

/*
 * ============================================================================
 * BAR 空间大小配置
 * ============================================================================
 * BAR (Base Address Register) 定义了设备的地址空间
 * 操作系统会为每个 BAR 分配物理地址，驱动通过这些地址访问设备
 */
#define GPGPU_CTRL_BAR_SIZE     (1 * 1024 * 1024)   /* BAR0: 控制寄存器 1MB */
#define GPGPU_VRAM_BAR_SIZE     (64 * 1024 * 1024)  /* BAR2: 显存 64MB (默认) */
#define GPGPU_DOORBELL_BAR_SIZE (64 * 1024)         /* BAR4: 门铃寄存器 64KB */

/*
 * ============================================================================
 * 设备默认配置
 * ============================================================================
 * 这些值可以通过 QEMU 命令行参数覆盖
 * 例如: -device gpgpu,num_cus=8,warps_per_cu=8
 */
#define GPGPU_DEFAULT_NUM_CUS       4       /* 默认计算单元数量 */
#define GPGPU_DEFAULT_WARPS_PER_CU  4       /* 每个 CU 的 warp 数量 */
#define GPGPU_DEFAULT_WARP_SIZE     32      /* 每个 warp 的线程数 */
#define GPGPU_DEFAULT_VRAM_SIZE     (64ULL * 1024 * 1024)  /* 64MB */

/*
 * ============================================================================
 * MSI-X 配置
 * ============================================================================
 */
#define GPGPU_MSIX_VECTORS          4           /* MSI-X 向量数量 */
#define GPGPU_MSIX_VEC_KERNEL       0           /* 内核完成中断向量 */
#define GPGPU_MSIX_VEC_DMA          1           /* DMA 完成中断向量 */
#define GPGPU_MSIX_VEC_ERROR        2           /* 错误中断向量 */

/*
 * ============================================================================
 * 内核分发参数结构
 * ============================================================================
 * 用于记录当前配置的内核执行参数
 */
typedef struct GPGPUKernelParams {
    uint64_t kernel_addr;       /* 内核代码在 VRAM 中的地址 */
    uint64_t kernel_args;       /* 内核参数在 VRAM 中的地址 */
    uint32_t grid_dim[3];       /* Grid 维度 [X, Y, Z] */
    uint32_t block_dim[3];      /* Block 维度 [X, Y, Z] */
    uint32_t shared_mem_size;   /* 每个 Block 的共享内存大小 */
    uint32_t context_id;        /* GPU VM address-space tag */
} GPGPUKernelParams;

#define GPGPU_TLB_ENTRIES 16U
#define GPGPU_WARP_POOL_SIZE GPGPU_WARP_WORKERS_MAX
#define GPGPU_FAST_MAPPING_ENTRIES 1024U
#define GPGPU_FAST_ASYNC_RANGES 32U

typedef struct GPGPUVMContext {
    uint64_t root;
    uint32_t generation;
    uint32_t control;
} GPGPUVMContext;

typedef struct GPGPUTLBEntry {
    bool valid;
    uint8_t context_id;
    uint32_t generation;
    uint32_t vpn;
    uint64_t physical_page;
    uint32_t permissions;
    uint64_t age;
} GPGPUTLBEntry;

typedef struct GPGPUFastOpPerf {
    uint64_t calls;
    uint64_t exec_ns;
    uint64_t vm_check_ns;
    uint64_t pool_wait_ns;
    uint64_t weight_read_bytes;
    uint64_t intermediate_write_bytes;
} GPGPUFastOpPerf;

typedef struct GPGPUFastMapping {
    bool valid;
    uint32_t context_id;
    uint64_t gpu_va;
    uint64_t length;
    uint32_t permissions;
    uint32_t vm_generation;
    uint32_t reset_generation;
    uint8_t *host_pointer;
    uint64_t age;
} GPGPUFastMapping;

typedef struct GPGPUFastRange {
    uint64_t offset;
    uint64_t length;
} GPGPUFastRange;

typedef struct GPGPUFastAsync {
    GMutex lock;
    GCond work_cond;
    GCond idle_cond;
    GThread *thread;
    GPGPUState *device;
    GPGPUState *shadow;
    bool initialized;
    bool stopping;
    bool pending;
    bool running;
    bool done;
    uint32_t reset_generation;
    int result;
    int64_t started_ns;
    GPGPUFastRange ranges[GPGPU_FAST_ASYNC_RANGES];
    uint32_t range_count;
    uint8_t consecutive_inline;
} GPGPUFastAsync;

/*
 * ============================================================================
 * DMA 状态结构
 * ============================================================================
 */
typedef struct GPGPUDMAState {
    uint64_t src_addr;          /* 源地址 */
    uint64_t dst_addr;          /* 目标地址 */
    uint32_t size;              /* 传输大小 */
    uint32_t ctrl;              /* 控制寄存器值 */
    uint32_t status;            /* 状态寄存器值 */
} GPGPUDMAState;

typedef struct GPGPURingState {
    uint64_t base;
    uint32_t size;
    uint32_t head;
    uint32_t tail;
    uint32_t ctrl;
    uint64_t completed_seq;
    uint64_t fault_seq;
    uint64_t last_seq;
} GPGPURingState;

typedef struct GPGPUPerfState {
    uint64_t commands;
    uint64_t fast_commands;
    uint64_t rv32_commands;
    uint64_t dma_to_vram_bytes;
    uint64_t dma_from_vram_bytes;
    uint64_t doorbells;
    uint64_t errors;
    uint64_t exec_ns;
    uint64_t mlp_fused;
    uint64_t vram_bytes_saved;
    uint64_t tlb_hits;
    uint64_t tlb_misses;
    uint64_t page_walks;
    uint64_t vm_faults;
    uint64_t tlb_context_invalidates;
    uint64_t tlb_range_invalidates;
    uint64_t warp_batches;
    uint64_t warp_jobs;
    uint64_t simt_instructions;
    uint64_t lane_instructions;
    uint64_t warp_worker_busy_ns;
    uint32_t max_parallel_workers;
    uint64_t dispatch_sim_cycles;
    uint64_t sm_cycles_sum;
    uint64_t idle_cycles_sum;
    uint64_t scoreboard_stall_warp_cycles;
    uint64_t load_issues;
    uint64_t load_completions;
    uint64_t warp_switches;
    uint64_t resident_warps_peak;
    uint64_t pending_loads_peak;
    uint64_t fault_wait_warp_cycles;
    GPGPUFastOpPerf fast_ops[GPGPU_FAST_OP_COUNT];
    uint64_t fast_mapping_hits;
    uint64_t fast_mapping_misses;
    uint64_t fast_mapping_invalidates;
} GPGPUPerfState;

/* A worker has a private TLB and fault accumulator.  Ring, fence and IRQ
 * state intentionally stay outside this structure so only the device thread
 * can publish command completion. */
typedef struct GPGPUWorkerVMState {
    GPGPUTLBEntry tlb[GPGPU_TLB_ENTRIES];
    uint64_t tlb_clock;
    uint64_t tlb_hits;
    uint64_t tlb_misses;
    uint64_t page_walks;
    uint64_t vm_faults;
    bool fault_valid;
    bool fault_replayable;
    uint32_t fault_addr;
    uint32_t fault_context;
    uint32_t fault_access;
    uint32_t error_bits;
} GPGPUWorkerVMState;

typedef struct GPGPUWarpWorker {
    GPGPUState *device;
    GThread *thread;
    uint32_t id;
    uint64_t seen_epoch;
    GPGPUWorkerVMState vm;
    uint64_t jobs;
    uint64_t simt_instructions;
    uint64_t lane_instructions;
    uint64_t busy_ns;
    GPGPUWarpSlot slots[GPGPU_MAX_RESIDENT_WARPS];
    uint32_t resident_slots;
    uint32_t rr_cursor;
    uint32_t next_linear_warp;
    int32_t last_issued_slot;
    uint64_t sim_cycle;
    uint64_t dispatch_epoch;
    uint32_t dispatch_reset_generation;
    uint64_t idle_cycles;
    uint64_t scoreboard_stall_warp_cycles;
    uint64_t load_issues;
    uint64_t load_completions;
    uint64_t warp_switches;
    uint64_t resident_warps_peak;
    uint64_t pending_loads_peak;
    uint64_t fault_wait_warp_cycles;
    GMutex vm_access_lock;
} GPGPUWarpWorker;

#define GPGPU_MAX_FAULT_GROUPS \
    (GPGPU_WARP_POOL_SIZE * GPGPU_MAX_RESIDENT_WARPS)

typedef struct GPGPUFaultGroup {
    bool active;
    bool published;
    uint64_t sequence;
    uint64_t dispatch_epoch;
    uint32_t context_id;
    uint32_t page_va;
    uint32_t access;
    uint32_t slot_masks[GPGPU_WARP_POOL_SIZE];
} GPGPUFaultGroup;

typedef struct GPGPUWarpScheduler {
    GMutex lock;
    GCond start_cond;
    GCond done_cond;
    GCond work_cond;
    bool initialized;
    bool stopping;
    bool active;
    uint64_t epoch;
    uint32_t active_workers;
    uint32_t pending_workers;
    uint32_t total_warps;
    uint32_t warps_per_block;
    uint32_t block_threads;
    uint32_t dispatch_reset_generation;
    int cancelled;
    int result;
    int running_workers;
    int max_running_workers;
    uint32_t error_bits;
    bool fatal_valid;
    uint32_t fatal_addr;
    uint32_t fatal_context;
    uint32_t fatal_access;
    bool accounted;
    uint64_t dispatch_started_ns;
    uint64_t next_fault_sequence;
    uint32_t waiting_warps;
    uint32_t pending_fault_groups;
    GPGPUFaultGroup fault_groups[GPGPU_MAX_FAULT_GROUPS];
    GPGPUKernelParams dispatch;
    GPGPUWarpWorker workers[GPGPU_WARP_POOL_SIZE];
} GPGPUWarpScheduler;

typedef struct GPGPUManagedFault {
    bool valid;
    uint64_t token;
    uint32_t context_id;
    uint32_t va;
    uint32_t access;
    uint32_t reset_generation;
    uint64_t dispatch_id;
    uint64_t action_token;
    uint16_t group;
} GPGPUManagedFault;

typedef struct GPGPURingContinuation {
    bool active;
    bool indirect;
    bool abort;
    bool used_dma;
    uint32_t ib_count;
    uint32_t ib_cursor;
    bool rv32_started;
    GPGPUCommand outer;
    bool trace_outer_valid;
    GPGPUTraceRecord trace_outer;
} GPGPURingContinuation;

typedef struct GPGPUCopyContinuation {
    bool active;
    uint32_t reset_generation;
    uint32_t row;
    uint32_t row_offset;
    GPGPUCommand command;
} GPGPUCopyContinuation;

/*
 * ============================================================================
 * SIMT 执行上下文 (CTRL 设备核心)
 * ============================================================================
 * 用于跟踪当前执行线程的上下文信息
 * GPU 核心通过 MMIO 读取这些信息来获取自己的 thread_id 等
 *
 * 使用方式:
 * 1. Host 驱动在 dispatch 前设置 grid/block 维度
 * 2. 模拟执行时，设置当前的 thread_id/block_id
 * 3. GPU 线程通过读取 0x1000-0x1FFF 获取自己的 ID
 * 4. 写入 0x2000 触发 barrier 同步
 */
typedef struct GPGPUSIMTContext {
    /* 当前执行的线程位置 */
    uint32_t thread_id[3];      /* threadIdx.x/y/z */
    uint32_t block_id[3];       /* blockIdx.x/y/z */
    uint32_t warp_id;           /* 当前 warp ID */
    uint32_t lane_id;           /* 线程在 warp 中的位置 (0-31) */

    /* Barrier 同步状态 */
    uint32_t barrier_count;     /* 到达 barrier 的线程数 */
    uint32_t barrier_target;    /* 需要到达的线程总数 */
    bool barrier_active;        /* barrier 是否激活 */

    /* 活跃线程掩码 (用于分支分歧) */
    uint32_t thread_mask;       /* 32 位掩码，每位代表一个线程 */
} GPGPUSIMTContext;

/*
 * ============================================================================
 * 设备主状态结构
 * ============================================================================
 * 这是设备的核心数据结构，包含所有设备状态
 * 每个 GPGPU 设备实例都有一个独立的 GPGPUState
 */
struct GPGPUState {
    /*-- 父类 --*/
    PCIDevice parent_obj;           /* 必须是第一个成员，PCI 设备基类 */

    /*-- 内存区域 (对应 BAR 空间) --*/
    MemoryRegion ctrl_mmio;         /* BAR0: 控制寄存器 MMIO 区域 */
    MemoryRegion vram;              /* BAR2: 显存区域 */
    MemoryRegion doorbell_mmio;     /* BAR4: 门铃寄存器区域 */

    /*-- 设备配置 (可通过命令行参数设置) --*/
    uint32_t num_cus;               /* 计算单元数量 */
    uint32_t warps_per_cu;          /* 每个 CU 的 warp 数量 */
    uint32_t warp_size;             /* 每个 warp 的线程数 */
    uint32_t trace_device_id;      /* Optional topology-independent trace ID */
    uint64_t vram_size;             /* 显存大小 (字节) */
    char *preload_file;
    uint64_t preload_offset;
    uint64_t preload_size;
    char *sincos_file;
    uint64_t sincos_offset;
    uint64_t sincos_size;
    uint32_t fast_threads;
    uint32_t warp_workers;
    uint32_t resident_warps_per_sm;
    uint32_t global_mem_latency_cycles;
    uint32_t model_clock_hz;

    /*-- 显存后端存储 --*/
    uint8_t *vram_ptr;              /* 显存数据指针 */
    bool vram_is_mmap;              /* 稀疏地址空间/文件后备权重 */
    GThreadPool *fast_pool;         /* 持久化host算子工作线程 */
    float *fast_scratch;            /* 串行Fast命令共享的64字节对齐scratch */
    uint64_t fast_scratch_floats;
    GPGPUFastMapping fast_mappings[GPGPU_FAST_MAPPING_ENTRIES];
    uint64_t fast_mapping_clock;
    uint32_t fast_mapping_entries;
    uint32_t fast_perf_select;
    uint32_t fast_active_op;
    uint64_t fast_pending_vm_check_ns;
    bool fast_prepare_active;
    bool fast_worker_only;
    GPGPUFastAsync fast_async;

    /*-- 全局控制寄存器状态 --*/
    uint32_t global_ctrl;           /* GLOBAL_CTRL 寄存器值 */
    uint32_t global_status;         /* GLOBAL_STATUS 寄存器值 */
    uint32_t error_status;          /* ERROR_STATUS 寄存器值 */

    /*-- 中断状态 --*/
    uint32_t irq_enable;            /* IRQ_ENABLE 寄存器值 */
    uint32_t irq_notified;          /* pending bits already sent by MSI(-X) */
    uint32_t irq_status;            /* IRQ_STATUS 寄存器值 */

    /*-- 内核分发参数 --*/
    GPGPUKernelParams kernel;       /* 当前内核配置 */

    /*-- DMA 引擎状态 --*/
    GPGPUDMAState dma;              /* DMA 状态 */

    /*-- 内核执行状态 (用于模拟) --*/
    bool kernel_failed;
    bool direct_dispatch_active;

    /*-- GPGPU command ring (VRAM descriptors + BAR4 doorbell) --*/
    GPGPURingState ring;
    GPGPURingState copy_ring;
    GPGPUCopyContinuation copy_continuation;
    uint8_t *copy_buffer;
    GPGPUCommand ib_commands[GPGPU_IB_MAX_COMMANDS];
    GPGPURingContinuation continuation;
    GPGPUManagedFault managed_fault;
    uint64_t next_fault_token;
    QEMUTimer *ring_timer;
    QEMUBH *ring_bh;
    QEMUBH *copy_ring_bh;
    uint32_t reset_generation;
    uint32_t fault_inject;
    uint32_t async_delay_once_ns;

    /* Opt-in bounded capture.  Reset preserves collected records. */
    GPGPUTraceState trace;

    /* Explicitly reset performance/traffic attribution counters. */
    GPGPUPerfState perf;

    /* Persistent host threads used only by the RV32 SIMT interpreter. */
    GPGPUWarpScheduler warp_scheduler;

    /* Two-level GPU MMU and a context-tagged fully associative TLB. */
    GPGPUVMContext vm_contexts[GPGPU_VM_MAX_CONTEXTS];
    GPGPUTLBEntry tlb[GPGPU_TLB_ENTRIES];
    uint32_t vm_context_select;
    uint64_t vm_fault_addr;
    uint32_t vm_fault_context;
    uint32_t vm_fault_access;
    uint32_t vm_invalidate_start;
    uint32_t vm_invalidate_pages;
    uint64_t tlb_clock;

    /*-- SIMT 执行上下文 (CTRL 设备) --*/
    GPGPUSIMTContext simt;          /* 当前线程的执行上下文 */
};

int gpgpu_fast_exec_kernel(GPGPUState *s);
int gpgpu_fast_start_kernel(GPGPUState *s);
int gpgpu_fast_poll_kernel(GPGPUState *s);
void gpgpu_fast_async_reset(GPGPUState *s);
bool gpgpu_fast_copy_conflict(GPGPUState *s, uint64_t offset,
                              uint64_t length);
bool gpgpu_fast_init(GPGPUState *s);
void gpgpu_fast_cleanup(GPGPUState *s);
void gpgpu_fast_mapping_reset(GPGPUState *s);
void gpgpu_fast_mapping_invalidate_context(GPGPUState *s,
                                           uint32_t context_id);
void gpgpu_fast_mapping_invalidate_range(GPGPUState *s,
                                         uint32_t context_id,
                                         uint32_t va_start,
                                         uint32_t page_count);
bool gpgpu_vm_read(GPGPUState *s, uint32_t address, void *destination,
                   size_t size, uint32_t access);
bool gpgpu_vm_write(GPGPUState *s, uint32_t address, const void *source,
                    size_t size);
bool gpgpu_vm_probe(GPGPUState *s, uint32_t address, size_t size,
                    uint32_t access);
bool gpgpu_vm_copy_chunk(GPGPUState *s, uint32_t context_id,
                         uint32_t source, uint32_t target, size_t size);
void *gpgpu_vm_span(GPGPUState *s, uint32_t address, uint64_t size,
                    uint32_t access);
void gpgpu_vm_invalidate(GPGPUState *s, uint32_t context_id);
void gpgpu_vm_invalidate_range(GPGPUState *s, uint32_t context_id,
                               uint32_t va_start, uint32_t page_count);
void gpgpu_vm_access_lock_all(GPGPUState *s);
void gpgpu_vm_access_unlock_all(GPGPUState *s);
void gpgpu_vm_worker_enter(GPGPUWarpWorker *worker);
void gpgpu_vm_worker_leave(void);
GPGPUWarpWorker *gpgpu_vm_current_worker(GPGPUState *s);

#endif /* HW_GPGPU_H */

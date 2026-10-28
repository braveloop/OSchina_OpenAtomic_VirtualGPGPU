/*
 * RVOS <-> QEMU GPGPU wire ABI.
 *
 * Keep this header freestanding: it is consumed by both the device model and
 * RVOS.  No QEMU or RVOS private types belong here.
 */
#ifndef SHARED_GPGPU_ABI_H
#define SHARED_GPGPU_ABI_H

#define GPGPU_ABI_VERSION           14U

#define GPGPU_VENDOR_ID             0x1234
#define GPGPU_DEVICE_ID             0x1337

#define GPGPU_REG_DEV_ID            0x0000
#define GPGPU_REG_DEV_VERSION       0x0004
#define GPGPU_REG_DEV_CAPS          0x0008
#define GPGPU_REG_VRAM_SIZE_LO      0x000c
#define GPGPU_REG_VRAM_SIZE_HI      0x0010
#define GPGPU_REG_PRELOAD_BASE_LO   0x0014
#define GPGPU_REG_PRELOAD_BASE_HI   0x0018
#define GPGPU_REG_PRELOAD_SIZE_LO   0x001c
#define GPGPU_REG_PRELOAD_SIZE_HI   0x0020
#define GPGPU_REG_SINCOS_BASE_LO    0x0024
#define GPGPU_REG_SINCOS_SIZE_LO    0x0028

#define GPGPU_REG_GLOBAL_CTRL       0x0100
#define GPGPU_REG_GLOBAL_STATUS     0x0104
#define GPGPU_REG_ERROR_STATUS      0x0108

#define GPGPU_REG_IRQ_ENABLE        0x0200
#define GPGPU_REG_IRQ_STATUS        0x0204
#define GPGPU_REG_IRQ_ACK           0x0208

#define GPGPU_REG_KERNEL_ADDR_LO    0x0300
#define GPGPU_REG_KERNEL_ADDR_HI    0x0304
#define GPGPU_REG_KERNEL_ARGS_LO    0x0308
#define GPGPU_REG_KERNEL_ARGS_HI    0x030c
#define GPGPU_REG_GRID_DIM_X        0x0310
#define GPGPU_REG_GRID_DIM_Y        0x0314
#define GPGPU_REG_GRID_DIM_Z        0x0318
#define GPGPU_REG_BLOCK_DIM_X       0x031c
#define GPGPU_REG_BLOCK_DIM_Y       0x0320
#define GPGPU_REG_BLOCK_DIM_Z       0x0324
#define GPGPU_REG_SHARED_MEM_SIZE   0x0328
#define GPGPU_REG_DISPATCH          0x0330
#define GPGPU_REG_WARP_WORKERS      0x0334

#define GPGPU_REG_DMA_SRC_LO        0x0400
#define GPGPU_REG_DMA_SRC_HI        0x0404
#define GPGPU_REG_DMA_DST_LO        0x0408
#define GPGPU_REG_DMA_DST_HI        0x040c
#define GPGPU_REG_DMA_SIZE          0x0410
#define GPGPU_REG_DMA_CTRL          0x0414
#define GPGPU_REG_DMA_STATUS        0x0418

/* VRAM command ring control. Head/tail are monotonically increasing u32. */
#define GPGPU_REG_RING_BASE_LO      0x0500
#define GPGPU_REG_RING_BASE_HI      0x0504
#define GPGPU_REG_RING_SIZE         0x0508
#define GPGPU_REG_RING_HEAD         0x050c
#define GPGPU_REG_RING_TAIL         0x0510
#define GPGPU_REG_COMPLETED_SEQ_LO  0x0514
#define GPGPU_REG_COMPLETED_SEQ_HI  0x0518
#define GPGPU_REG_FAULT_SEQ_LO      0x051c
#define GPGPU_REG_FAULT_SEQ_HI      0x0520
#define GPGPU_REG_RING_CTRL         0x0524
#define GPGPU_REG_RESET_GENERATION  0x0528
#define GPGPU_REG_FAULT_INJECT      0x052c
#define GPGPU_REG_ASYNC_DELAY_ONCE  0x0530
#define GPGPU_REG_COPY_RING_BASE_LO      0x0540
#define GPGPU_REG_COPY_RING_BASE_HI      0x0544
#define GPGPU_REG_COPY_RING_SIZE         0x0548
#define GPGPU_REG_COPY_RING_HEAD         0x054c
#define GPGPU_REG_COPY_RING_TAIL         0x0550
#define GPGPU_REG_COPY_COMPLETED_SEQ_LO  0x0554
#define GPGPU_REG_COPY_COMPLETED_SEQ_HI  0x0558
#define GPGPU_REG_COPY_FAULT_SEQ_LO      0x055c
#define GPGPU_REG_COPY_FAULT_SEQ_HI      0x0560
#define GPGPU_REG_COPY_RING_CTRL         0x0564

/* Monotonic observability counters.  Engine reset preserves them; software
 * clears the complete bank explicitly through PERF_CTRL. */
#define GPGPU_REG_PERF_CTRL             0x0600
#define GPGPU_REG_PERF_COMMANDS_LO      0x0604
#define GPGPU_REG_PERF_COMMANDS_HI      0x0608
#define GPGPU_REG_PERF_FAST_LO          0x060c
#define GPGPU_REG_PERF_FAST_HI          0x0610
#define GPGPU_REG_PERF_RV32_LO          0x0614
#define GPGPU_REG_PERF_RV32_HI          0x0618
#define GPGPU_REG_PERF_DMA_TO_VRAM_LO   0x061c
#define GPGPU_REG_PERF_DMA_TO_VRAM_HI   0x0620
#define GPGPU_REG_PERF_DMA_FROM_VRAM_LO 0x0624
#define GPGPU_REG_PERF_DMA_FROM_VRAM_HI 0x0628
#define GPGPU_REG_PERF_DOORBELLS_LO     0x062c
#define GPGPU_REG_PERF_DOORBELLS_HI     0x0630
#define GPGPU_REG_PERF_ERRORS_LO        0x0634
#define GPGPU_REG_PERF_ERRORS_HI        0x0638
#define GPGPU_REG_PERF_EXEC_NS_LO       0x063c
#define GPGPU_REG_PERF_EXEC_NS_HI       0x0640
#define GPGPU_REG_PERF_MLP_FUSED_LO     0x0644
#define GPGPU_REG_PERF_MLP_FUSED_HI     0x0648
#define GPGPU_REG_PERF_VRAM_SAVED_LO    0x064c
#define GPGPU_REG_PERF_VRAM_SAVED_HI    0x0650
#define GPGPU_REG_PERF_TLB_HIT_LO        0x0654
#define GPGPU_REG_PERF_TLB_HIT_HI        0x0658
#define GPGPU_REG_PERF_TLB_MISS_LO       0x065c
#define GPGPU_REG_PERF_TLB_MISS_HI       0x0660
#define GPGPU_REG_PERF_PAGE_WALK_LO      0x0664
#define GPGPU_REG_PERF_PAGE_WALK_HI      0x0668
#define GPGPU_REG_PERF_VM_FAULT_LO       0x066c
#define GPGPU_REG_PERF_VM_FAULT_HI       0x0670
#define GPGPU_REG_PERF_TLB_CTX_INV_LO    0x0674
#define GPGPU_REG_PERF_TLB_CTX_INV_HI    0x0678
#define GPGPU_REG_PERF_TLB_RANGE_INV_LO  0x067c
#define GPGPU_REG_PERF_TLB_RANGE_INV_HI  0x0680
#define GPGPU_REG_PERF_WARP_BATCHES_LO   0x0684
#define GPGPU_REG_PERF_WARP_BATCHES_HI   0x0688
#define GPGPU_REG_PERF_WARP_JOBS_LO      0x068c
#define GPGPU_REG_PERF_WARP_JOBS_HI      0x0690
#define GPGPU_REG_PERF_SIMT_INSNS_LO     0x0694
#define GPGPU_REG_PERF_SIMT_INSNS_HI     0x0698
#define GPGPU_REG_PERF_LANE_INSNS_LO     0x069c
#define GPGPU_REG_PERF_LANE_INSNS_HI     0x06a0
#define GPGPU_REG_PERF_WORKER_BUSY_NS_LO 0x06a4
#define GPGPU_REG_PERF_WORKER_BUSY_NS_HI 0x06a8
#define GPGPU_REG_PERF_MAX_PARALLEL      0x06ac

/* Indexed per-fast-operator attribution window.  Software writes one
 * GPGPU_FAST_OP_* selector and reads a coherent bank of monotonic counters. */
#define GPGPU_REG_FAST_PERF_SELECT        0x06b0
#define GPGPU_REG_FAST_PERF_CALLS_LO      0x06b4
#define GPGPU_REG_FAST_PERF_CALLS_HI      0x06b8
#define GPGPU_REG_FAST_PERF_EXEC_NS_LO    0x06bc
#define GPGPU_REG_FAST_PERF_EXEC_NS_HI    0x06c0
#define GPGPU_REG_FAST_PERF_VM_CHECK_NS_LO 0x06c4
#define GPGPU_REG_FAST_PERF_VM_CHECK_NS_HI 0x06c8
#define GPGPU_REG_FAST_PERF_POOL_WAIT_NS_LO 0x06cc
#define GPGPU_REG_FAST_PERF_POOL_WAIT_NS_HI 0x06d0
#define GPGPU_REG_FAST_PERF_WEIGHT_BYTES_LO 0x06d4
#define GPGPU_REG_FAST_PERF_WEIGHT_BYTES_HI 0x06d8
#define GPGPU_REG_FAST_PERF_WRITE_BYTES_LO 0x06dc
#define GPGPU_REG_FAST_PERF_WRITE_BYTES_HI 0x06e0
#define GPGPU_REG_FAST_MAP_HIT_LO          0x06e4
#define GPGPU_REG_FAST_MAP_HIT_HI          0x06e8
#define GPGPU_REG_FAST_MAP_MISS_LO         0x06ec
#define GPGPU_REG_FAST_MAP_MISS_HI         0x06f0
#define GPGPU_REG_FAST_MAP_INVALIDATE_LO   0x06f4
#define GPGPU_REG_FAST_MAP_INVALIDATE_HI   0x06f8
#define GPGPU_REG_FAST_MAP_ENTRIES         0x06fc

/* GPU VM context programming window.  CONTEXT_SELECT chooses one of the
 * hardware slots before ROOT/GENERATION/CONTROL are accessed. */
#define GPGPU_REG_VM_CONTEXT_SELECT      0x0700
#define GPGPU_REG_VM_ROOT_LO             0x0704
#define GPGPU_REG_VM_ROOT_HI             0x0708
#define GPGPU_REG_VM_GENERATION          0x070c
#define GPGPU_REG_VM_CONTROL             0x0710
#define GPGPU_REG_VM_INVALIDATE          0x0714
#define GPGPU_REG_VM_FAULT_ADDR_LO       0x0718
#define GPGPU_REG_VM_FAULT_ADDR_HI       0x071c
#define GPGPU_REG_VM_FAULT_CONTEXT       0x0720
#define GPGPU_REG_VM_FAULT_ACCESS        0x0724
#define GPGPU_REG_VM_INVALIDATE_START    0x0728
#define GPGPU_REG_VM_INVALIDATE_PAGES    0x072c

/* Software-resident SIMT scheduling model.  Time-valued counters below are
 * model cycles, never host nanoseconds.  The configuration registers are
 * read-only device properties; the counter bank follows PERF_CTRL semantics. */
#define GPGPU_SIMT_MODEL_VERSION                    2U
#define GPGPU_REG_SIMT_MODEL_VERSION                0x0800
#define GPGPU_REG_RESIDENT_WARPS_PER_SM             0x0804
#define GPGPU_REG_GLOBAL_MEM_LATENCY_CYCLES         0x0808
#define GPGPU_REG_MODEL_CLOCK_HZ                     0x080c
#define GPGPU_MODEL_CLOCK_HZ_DEFAULT                 1000000000U
#define GPGPU_REG_DISPATCH_SIM_CYCLES_LO            0x0810
#define GPGPU_REG_DISPATCH_SIM_CYCLES_HI            0x0814
#define GPGPU_REG_SM_CYCLES_SUM_LO                   0x0818
#define GPGPU_REG_SM_CYCLES_SUM_HI                   0x081c
#define GPGPU_REG_IDLE_CYCLES_SUM_LO                 0x0820
#define GPGPU_REG_IDLE_CYCLES_SUM_HI                 0x0824
#define GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO    0x0828
#define GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_HI    0x082c
#define GPGPU_REG_LOAD_ISSUES_LO                     0x0830
#define GPGPU_REG_LOAD_ISSUES_HI                     0x0834
#define GPGPU_REG_LOAD_COMPLETIONS_LO                0x0838
#define GPGPU_REG_LOAD_COMPLETIONS_HI                0x083c
#define GPGPU_REG_WARP_SWITCHES_LO                   0x0840
#define GPGPU_REG_WARP_SWITCHES_HI                   0x0844
#define GPGPU_REG_RESIDENT_WARPS_PEAK_LO             0x0848
#define GPGPU_REG_RESIDENT_WARPS_PEAK_HI             0x084c
#define GPGPU_REG_PENDING_LOADS_PEAK_LO              0x0850
#define GPGPU_REG_PENDING_LOADS_PEAK_HI              0x0854
#define GPGPU_REG_WAITING_WARPS                      0x0858
#define GPGPU_REG_PENDING_FAULT_GROUPS                0x085c
#define GPGPU_REG_FAULT_WAIT_WARP_CYCLES_LO           0x0860
#define GPGPU_REG_FAULT_WAIT_WARP_CYCLES_HI           0x0864

/* Replayable managed-memory fault mailbox.  A fault waits only the affected
 * resident Warp; software services one coalesced group and resumes its exact
 * Slot set with the matching token. */
#define GPGPU_REG_MANAGED_FAULT_STATUS                0x0900
#define GPGPU_REG_MANAGED_FAULT_TOKEN_LO              0x0904
#define GPGPU_REG_MANAGED_FAULT_TOKEN_HI              0x0908
#define GPGPU_REG_MANAGED_FAULT_RECORD_SELECT         0x090c
#define GPGPU_REG_MANAGED_FAULT_RECORD_COUNT          0x0910
#define GPGPU_REG_MANAGED_FAULT_CONTEXT               0x0914
#define GPGPU_REG_MANAGED_FAULT_VA                    0x0918
#define GPGPU_REG_MANAGED_FAULT_ACCESS                0x091c
#define GPGPU_REG_MANAGED_FAULT_RESET_GENERATION      0x0920
#define GPGPU_REG_MANAGED_FAULT_DISPATCH_LO           0x0924
#define GPGPU_REG_MANAGED_FAULT_DISPATCH_HI           0x0928
#define GPGPU_REG_MANAGED_ACTION_TOKEN_LO             0x092c
#define GPGPU_REG_MANAGED_ACTION_TOKEN_HI             0x0930
#define GPGPU_REG_MANAGED_FAULT_ACTION                0x0934

/* Optional fixed-record trace mailbox lives in shared/gpgpu_trace.h. */

#define GPGPU_REG_THREAD_ID_X       0x1000
#define GPGPU_REG_THREAD_ID_Y       0x1004
#define GPGPU_REG_THREAD_ID_Z       0x1008
#define GPGPU_REG_BLOCK_ID_X        0x1010
#define GPGPU_REG_BLOCK_ID_Y        0x1014
#define GPGPU_REG_BLOCK_ID_Z        0x1018
#define GPGPU_REG_WARP_ID           0x1020
#define GPGPU_REG_LANE_ID           0x1024
#define GPGPU_REG_BARRIER           0x2000
#define GPGPU_REG_THREAD_MASK       0x2004

#define GPGPU_DOORBELL_SUBMIT       0x0000
#define GPGPU_DOORBELL_COPY_SUBMIT  0x0004
#define GPGPU_ENGINE_COMPUTE        0U
#define GPGPU_ENGINE_COPY           1U
#define GPGPU_ENGINE_COUNT          2U

#define GPGPU_CTRL_ENABLE           (1U << 0)
#define GPGPU_CTRL_RESET            (1U << 1)
#define GPGPU_STATUS_READY          (1U << 0)
#define GPGPU_STATUS_BUSY           (1U << 1)
#define GPGPU_STATUS_ERROR          (1U << 2)

#define GPGPU_ERR_INVALID_CMD       (1U << 0)
#define GPGPU_ERR_VRAM_FAULT        (1U << 1)
#define GPGPU_ERR_KERNEL_FAULT      (1U << 2)
#define GPGPU_ERR_DMA_FAULT         (1U << 3)
#define GPGPU_ERR_DISABLED          (1U << 4)
#define GPGPU_ERR_BUSY              (1U << 5)
#define GPGPU_ERR_BAD_ABI           (1U << 6)
#define GPGPU_ERR_RING_FAULT        (1U << 7)
#define GPGPU_ERR_ENGINE_HANG       (1U << 8)
#define GPGPU_ERR_PAGE_FAULT        (1U << 9)

#define GPGPU_IRQ_KERNEL_DONE       (1U << 0)
#define GPGPU_IRQ_DMA_DONE          (1U << 1)
#define GPGPU_IRQ_ERROR             (1U << 2)
#define GPGPU_IRQ_MANAGED_FAULT     (1U << 3)

#define GPGPU_MANAGED_FAULT_VALID   (1U << 0)
#define GPGPU_MANAGED_FAULT_WAITING (1U << 1)
#define GPGPU_MANAGED_ACTION_RESUME 1U
#define GPGPU_MANAGED_ACTION_ABORT  2U

#define GPGPU_DMA_START             (1U << 0)
#define GPGPU_DMA_DIR_TO_VRAM       (0U << 1)
#define GPGPU_DMA_DIR_FROM_VRAM     (1U << 1)
#define GPGPU_DMA_IRQ_ENABLE        (1U << 2)
#define GPGPU_DMA_BUSY              (1U << 0)
#define GPGPU_DMA_COMPLETE          (1U << 1)
#define GPGPU_DMA_ERROR             (1U << 2)
#define GPGPU_DMA_MAX_BYTES         (16U * 1024U * 1024U)

#define GPGPU_RING_ENABLE           (1U << 0)
#define GPGPU_RING_ASYNC            (1U << 1)
#define GPGPU_RING_MIN_ENTRIES      2U
#define GPGPU_RING_MAX_ENTRIES      1024U
#define GPGPU_FAULT_HANG_NEXT       (1U << 0)
#define GPGPU_PERF_RESET            (1U << 0)
#define GPGPU_CMD_VERSION           1U
#define GPGPU_CMD_DISPATCH          1U
#define GPGPU_CMD_DMA               2U
#define GPGPU_CMD_DMA_2D            3U
#define GPGPU_CMD_EVENT_RECORD      4U
#define GPGPU_CMD_INDIRECT          5U
#define GPGPU_CMD_D2D               6U
#define GPGPU_IB_MAX_COMMANDS       64U
#define GPGPU_CMD_SIZE              64U
#define GPGPU_CMD_FLAG_VM           (1U << 31)
#define GPGPU_CMD_FLAG_DMA_FROM_VRAM (1U << 30)
#define GPGPU_CMD_FLAG_NO_IRQ       (1U << 29)
#define GPGPU_CMD_CONTEXT_MASK      0xffU
#define GPGPU_CMD_FLAG_VALID_MASK   (GPGPU_CMD_FLAG_VM | \
                                     GPGPU_CMD_FLAG_DMA_FROM_VRAM | \
                                     GPGPU_CMD_FLAG_NO_IRQ | \
                                     GPGPU_CMD_CONTEXT_MASK)

/* Two-level 32-bit GPU VA: L1[31:24], L2[23:16], page offset[15:0].
 * Tables are 4 KiB aligned, contain 256 little-endian 64-bit entries, and
 * data pages are 64 KiB aligned. */
#define GPGPU_VM_MAX_CONTEXTS       9U
#define GPGPU_VM_USER_CONTEXTS      8U
#define GPGPU_VM_PAGE_SHIFT         16U
#define GPGPU_VM_PAGE_SIZE          (1ULL << GPGPU_VM_PAGE_SHIFT)
#define GPGPU_VM_PAGE_MASK          (GPGPU_VM_PAGE_SIZE - 1)
#define GPGPU_VM_TABLE_ENTRIES      256U
#define GPGPU_VM_TABLE_ALIGN        4096U
#define GPGPU_VM_PTE_VALID          (1ULL << 0)
#define GPGPU_VM_PTE_READ           (1ULL << 1)
#define GPGPU_VM_PTE_WRITE          (1ULL << 2)
#define GPGPU_VM_PTE_EXEC           (1ULL << 3)
#define GPGPU_VM_PTE_LEAF           (1ULL << 4)
#define GPGPU_VM_PTE_MANAGED        (1ULL << 63)
#define GPGPU_VM_PTE_ADDR_MASK      (~0xfffULL)
#define GPGPU_VM_CONTROL_ENABLE     (1U << 0)
#define GPGPU_VM_INVALIDATE_CONTEXT (1U << 0)
#define GPGPU_VM_INVALIDATE_RANGE   (1U << 1)
#define GPGPU_VM_ACCESS_READ        GPGPU_VM_PTE_READ
#define GPGPU_VM_ACCESS_WRITE       GPGPU_VM_PTE_WRITE
#define GPGPU_VM_ACCESS_EXEC        GPGPU_VM_PTE_EXEC
#define GPGPU_MAX_THREADS_PER_BLOCK 1024U
#define GPGPU_MAX_GRID_BLOCKS       (1024U * 1024U)
#define GPGPU_MAX_SHARED_MEM        (64U * 1024U)

/* The RV32 interpreter uses one fixed eight-thread host worker pool. */
#define GPGPU_WARP_WORKERS_MIN       8U
#define GPGPU_WARP_WORKERS_DEFAULT   8U
#define GPGPU_WARP_WORKERS_MAX       8U
#define GPGPU_WARP_WORKERS_VALID(n)  ((n) == 8U)
#define GPGPU_RESIDENT_WARPS_MIN      1U
#define GPGPU_RESIDENT_WARPS_DEFAULT  8U
#define GPGPU_RESIDENT_WARPS_MAX      32U
#define GPGPU_GLOBAL_MEM_LATENCY_DEFAULT 32U
#define GPGPU_GLOBAL_MEM_LATENCY_MAX  1000000U

#define GPGPU_FAST_KERNEL_MASK      0xffff0000U
#define GPGPU_FAST_KERNEL_MAGIC     0x47500000U
#define GPGPU_FAST_RMSNORM          1U
#define GPGPU_FAST_GEMM             2U
#define GPGPU_FAST_BROADCAST_ADD    3U
#define GPGPU_FAST_SILU             4U
#define GPGPU_FAST_VMUL             5U
#define GPGPU_FAST_ROPE             6U
#define GPGPU_FAST_EMBEDDING        7U
#define GPGPU_FAST_ARGMAX           8U
#define GPGPU_FAST_QKT_DECODE       9U
#define GPGPU_FAST_SOFTMAX_DECODE   10U
#define GPGPU_FAST_PV_DECODE        11U
#define GPGPU_FAST_MEMCPY           12U
#define GPGPU_FAST_SWIGLU           13U
#define GPGPU_FAST_GEMM_BIAS        14U
#define GPGPU_FAST_QKV_PROJ         15U
#define GPGPU_FAST_ATTN_DECODE      16U
#define GPGPU_FAST_KV_APPEND        17U
#define GPGPU_FAST_GATED_MLP        18U
#define GPGPU_FAST_LM_HEAD_ARGMAX    19U
#define GPGPU_FAST_MLP_DOWN_RESIDUAL 20U

/* Stable attribution classes exposed through FAST_PERF_SELECT. */
#define GPGPU_FAST_OP_RMSNORM        0U
#define GPGPU_FAST_OP_QKV            1U
#define GPGPU_FAST_OP_ROPE           2U
#define GPGPU_FAST_OP_ATTENTION      3U
#define GPGPU_FAST_OP_O_PROJ         4U
#define GPGPU_FAST_OP_GATED_MLP      5U
#define GPGPU_FAST_OP_DOWN_PROJ      6U
#define GPGPU_FAST_OP_LM_HEAD        7U
#define GPGPU_FAST_OP_ARGMAX         8U
#define GPGPU_FAST_OP_COUNT          9U
#define GPGPU_FAST_OP_NONE           0xffffffffU

/* args[7] role tag for generic GEMM/GEMM_BIAS fast IDs. */
#define GPGPU_FAST_ROLE_NONE         0U
#define GPGPU_FAST_ROLE_O_PROJ       1U
#define GPGPU_FAST_ROLE_DOWN_PROJ    2U
#define GPGPU_FAST_ROLE_LM_HEAD      3U

#define GPGPU_DEV_ID_VALUE          0x47505055U
#define GPGPU_DEV_VERSION_VALUE     0x00010000U

typedef struct GPGPUCommand {
    uint32_t version;
    uint32_t opcode;
    uint64_t seqno;
    uint64_t kernel_addr;
    uint64_t kernel_args;
    uint32_t grid_dim[3];
    uint32_t block_dim[3];
    uint32_t shared_mem_size;
    uint32_t flags;
} GPGPUCommand;

/* GPGPU_CMD_DMA reuses the fixed 64-byte descriptor without changing its
 * layout: kernel_addr is the guest-physical staging address, kernel_args is
 * the physical VRAM offset, grid_dim[0] is the byte count, and
 * DMA_FROM_VRAM selects D2H instead of H2D.  Only the KMD can manufacture
 * this descriptor, so user mode never supplies a guest physical address. */

/* D2D stays on the Copy Engine: kernel_addr/source and kernel_args/target
 * are GPU virtual addresses in the context selected by flags, and
 * grid_dim[0] is the byte count.  The device checks both page permissions. */

/* GPGPU_CMD_EVENT_RECORD is an in-order marker.  kernel_addr is a KMD-owned,
 * 8-byte-aligned guest-physical destination for the device virtual-clock
 * timestamp in nanoseconds.  Every other payload field must be zero. */

/* GPGPU_CMD_INDIRECT is the ring-level equivalent of an AMDGPU IB or NVIDIA
 * GPFIFO entry.  kernel_addr is the guest-physical address of a KMD-owned,
 * 64-byte-aligned array of GPGPUCommand records and grid_dim[0] is its count
 * (1..GPGPU_IB_MAX_COMMANDS).  The outer descriptor owns the hardware seqno;
 * embedded descriptors have seqno zero, cannot nest INDIRECT, and execute as
 * one fault/completion domain with one final fence and IRQ. */

typedef struct GPGPUQKVArgs {
    uint32_t input;
    uint32_t q_weight;
    uint32_t q_bias;
    uint32_t q_output;
    uint32_t k_weight;
    uint32_t k_bias;
    uint32_t k_output;
    uint32_t v_weight;
    uint32_t v_bias;
    uint32_t v_output;
    uint32_t inner_size;
    uint32_t q_columns;
    uint32_t kv_columns;
    uint32_t reserved[3];
} GPGPUQKVArgs;

typedef struct GPGPUAttentionArgs {
    uint32_t q;
    uint32_t key_cache;
    uint32_t value_cache;
    uint32_t scores;
    uint32_t output;
    uint32_t current_position;
    uint32_t max_sequence;
    uint32_t head_dimension;
    uint32_t q_per_kv;
    uint32_t scale_bits;
    uint32_t position_address;
    uint32_t reserved[5];
} GPGPUAttentionArgs;

typedef struct GPGPUKVAppendArgs {
    uint32_t key_input;
    uint32_t value_input;
    uint32_t key_cache;
    uint32_t value_cache;
    uint32_t current_position;
    uint32_t max_sequence;
    uint32_t kv_heads;
    uint32_t head_dimension;
    uint32_t position_address;
    uint32_t reserved[7];
} GPGPUKVAppendArgs;

typedef struct GPGPUGatedMLPArgs {
    uint32_t input;
    uint32_t gate_weight;
    uint32_t up_weight;
    uint32_t output;
    uint32_t rows;
    uint32_t inner_size;
    uint32_t columns;
    uint32_t reserved[9];
} GPGPUGatedMLPArgs;

typedef struct GPGPULMHeadArgmaxArgs {
    uint32_t input;
    uint32_t weight;
    uint32_t token_output;
    uint32_t inner_size;
    uint32_t columns;
    uint32_t reserved[11];
} GPGPULMHeadArgmaxArgs;

typedef struct GPGPUMLPDownResidualArgs {
    uint32_t input;
    uint32_t gate_weight;
    uint32_t up_weight;
    uint32_t down_weight;
    uint32_t residual;
    uint32_t output;
    uint32_t inner_size;
    uint32_t intermediate_size;
    uint32_t output_size;
    uint32_t reserved[7];
} GPGPUMLPDownResidualArgs;

_Static_assert(sizeof(GPGPUCommand) == GPGPU_CMD_SIZE,
               "GPGPUCommand wire size changed");
_Static_assert(sizeof(GPGPUQKVArgs) == 64,
               "GPGPUQKVArgs wire size changed");
_Static_assert(sizeof(GPGPUAttentionArgs) == 64,
               "GPGPUAttentionArgs wire size changed");
_Static_assert(sizeof(GPGPUKVAppendArgs) == 64,
               "GPGPUKVAppendArgs wire size changed");
_Static_assert(sizeof(GPGPUGatedMLPArgs) == 64,
               "GPGPUGatedMLPArgs wire size changed");
_Static_assert(sizeof(GPGPULMHeadArgmaxArgs) == 64,
               "GPGPULMHeadArgmaxArgs wire size changed");
_Static_assert(sizeof(GPGPUMLPDownResidualArgs) == 64,
               "GPGPUMLPDownResidualArgs wire size changed");
_Static_assert(__builtin_offsetof(GPGPUCommand, seqno) == 8,
               "GPGPUCommand seqno offset changed");
_Static_assert(__builtin_offsetof(GPGPUCommand, grid_dim) == 32,
               "GPGPUCommand grid offset changed");
_Static_assert(sizeof(GPGPUQKVArgs) == 64,
               "GPGPUQKVArgs wire size changed");
_Static_assert(__builtin_offsetof(GPGPUQKVArgs, inner_size) == 40,
               "GPGPUQKVArgs dimension offset changed");
_Static_assert(sizeof(GPGPUAttentionArgs) == 64,
               "GPGPUAttentionArgs wire size changed");
_Static_assert(__builtin_offsetof(GPGPUAttentionArgs, scale_bits) == 36,
               "GPGPUAttentionArgs scale offset changed");
_Static_assert(sizeof(GPGPUKVAppendArgs) == 64,
               "GPGPUKVAppendArgs wire size changed");
_Static_assert(__builtin_offsetof(GPGPUKVAppendArgs, current_position) == 16,
               "GPGPUKVAppendArgs position offset changed");
_Static_assert(sizeof(GPGPUGatedMLPArgs) == 64,
               "GPGPUGatedMLPArgs wire size changed");
_Static_assert(__builtin_offsetof(GPGPUGatedMLPArgs, rows) == 16,
               "GPGPUGatedMLPArgs dimension offset changed");

#endif

#ifndef RVOS_TU_DEVICE_ABI_H
#define RVOS_TU_DEVICE_ABI_H

/* QEMU selects device capabilities with TU_STAGE and does not define TU_UNIT. */
#ifndef TU_UNIT
#define TU_UNIT 0
#endif

/* Managed's early CPU/GPU overlap needs the existing striped VRAM lock.
 * The later dual-engine chapter uses that same storage core. */
#if TU_HAS_UNIT_19 || TU_HAS_UNIT_36
#define TU_HAS_LOCKED_VRAM 1
#else
#define TU_HAS_LOCKED_VRAM 0
#endif

/* U07 private MMIO counters in BAR0's existing 1 MiB window.
 * They are read-only u32 words, cleared for each dispatch and on reset.
 * These offsets do not advertise a production capability bit. */
#define TU_REG_SIMT_SPLITS                 0xF0000
#define TU_REG_SIMT_FULL_MASK_AFTER_SPLIT 0xF0004
#define TU_REG_SIMT_ISSUES                 0xF0008

/* U09 per-dispatch software load/scoreboard observations, read-only u34. */
#define TU_REG_LOAD_COMPLETIONS           0xF000C
#define TU_REG_SCOREBOARD_WAITS           0xF0010
#define TU_REG_OTHER_WARP_PROGRESS        0xF0014
#define TU_REG_MODEL_CYCLES               0xF0018

/* U10 per-dispatch IEEE-style exception bits in the private model. */
#define TU_REG_FP_FLAGS                   0xF001C

/* U11 CTA start/completion observations are per dispatch.  Reset-aborted
 * dispatches are counted over the device lifetime, including across reset. */
#define TU_REG_WORKER0_JOBS               0xF0020
#define TU_REG_WORKER1_JOBS               0xF0024
#define TU_REG_CTA_COMPLETIONS            0xF0028
#define TU_REG_RESET_ABORTED_DISPATCHES   0xF002C

/* U08 CTA-local custom-1 instruction subset.  Raw words in the fixed RV32
 * programs use this encoding; no production device capability is implied. */
#define TU_GPU_OPCODE_CUSTOM1             0x2b
#define TU_GPU_FUNCT3_BARRIER             0
#define TU_GPU_FUNCT3_LDS_W               1
#define TU_GPU_FUNCT3_STS_W               2
#define TU_GPU_CSR_MHARTID                0xf14
#define TU_GPU_WARP_LANES                 32
#define TU_GPU_CTA_BLOCK_SHIFT            13
#define TU_GPU_CTA_WARP_SHIFT             5
#define TU_GPU_CTA_LANE_MASK              31
#define TU_GPU_CTA_LOCAL_MASK             0x1fff

/* U56 private Host Fast image.  Only the bounded GEMV and residual shapes
 * are recognized; this is not a public kernel ABI or a Qwen capability. */
#define TU_FAST_MAGIC                     0x54534654U
#define TU_FAST_VERSION                   1U
#define TU_FAST_GEMV                      1U
#define TU_FAST_RESIDUAL                  2U

/* U16/15 private two-level GPU-VA wire subset.  U14 BO handles and U15
 * reservations do not by themselves enable this device translation path. */
#define TU_VM_PAGE_SHIFT                  16U
#define TU_VM_TABLE_ENTRIES               256U
#define TU_VM_TABLE_ALIGN                 4096U
#define TU_VM_MAX_CONTEXTS                32U
#define TU_VM_PTE_VALID                   (1ULL << 0)
#define TU_VM_PTE_R                       (1ULL << 1)
#define TU_VM_PTE_W                       (1ULL << 2)
#define TU_VM_PTE_X                       (1ULL << 3)
#define TU_VM_PTE_LEAF                    (1ULL << 4)
#if TU_HAS_UNIT_19 || TU_STAGE >= 18
/* Invalid leaf that preserves the backing offset while CPU owns the block. */
#define TU_VM_PTE_MANAGED                 (1ULL << 63)
#endif
#define TU_VM_L1_OFFSET_MASK              0xFFFFF000ULL
#define TU_VM_L2_OFFSET_MASK              0xFFFF0000ULL
#define TU_VM_ACCESS_R                    1U
#define TU_VM_ACCESS_W                    2U
#define TU_VM_ACCESS_X                    4U
#define TU_VM_REASON_MISSING              1U
#define TU_VM_REASON_PERMISSION           2U
#define TU_VM_REASON_BAD_PTE              3U
#define TU_VM_REASON_RANGE                4U
#if TU_HAS_UNIT_19 || TU_STAGE >= 18
#define TU_VM_REASON_MANAGED              5U
#endif

#define TU_REG_VM_SELECT                  0xF0100
#define TU_REG_VM_ROOT_LO                 0xF0104
#define TU_REG_VM_ROOT_HI                 0xF0108
#define TU_REG_VM_GENERATION              0xF010C
#define TU_REG_VM_CONTROL                 0xF0110
#define TU_REG_VM_INVALIDATE              0xF0114
#define TU_REG_VM_RANGE_START_VA          0xF0118
#define TU_REG_VM_RANGE_PAGES             0xF011C
#define TU_REG_VM_FAULT_VA                0xF0120
#define TU_REG_VM_FAULT_CONTEXT           0xF0124
#define TU_REG_VM_FAULT_ACCESS            0xF0128
#define TU_REG_VM_FAULT_REASON            0xF012C
#define TU_REG_VM_TLB_HITS                0xF0130
#define TU_REG_VM_TLB_MISSES              0xF0134
/* U57 observed Host Fast span cache, separate from the page TLB. */
#define TU_REG_FAST_CACHE_HITS            0xF0190
#define TU_REG_FAST_CACHE_MISSES          0xF0194
#define TU_REG_FAST_CACHE_INVALIDATIONS   0xF0198
#define TU_REG_FAST_CACHE_ENTRIES         0xF019C
#define TU_REG_FAST_CACHE_SELFTEST        0xF01A0
#define TU_FAST_CACHE_SELFTEST_ALL        0xFFU
#if TU_HAS_UNIT_22 || TU_STAGE >= 19
/* One reset/dispatch-scoped replay mailbox; writes require its token. */
#define TU_REG_VM_WAIT_STATE               0xF0140
#define TU_REG_VM_WAIT_TOKEN               0xF0144
#define TU_REG_VM_WAIT_SEQ_LO              0xF0148
#define TU_REG_VM_WAIT_SEQ_HI              0xF014C
#define TU_REG_VM_WAIT_GENERATION          0xF0150
#define TU_REG_VM_WAIT_CONTEXT             0xF0154
#define TU_REG_VM_WAIT_VA                  0xF0158
#define TU_REG_VM_WAIT_PAGE                0xF015C
#define TU_REG_VM_WAIT_ACCESS              0xF0160
#define TU_REG_VM_WAIT_RESUME              0xF0164
#define TU_REG_VM_WAIT_ABORT               0xF0168
#define TU_REG_VM_WAIT_INVALIDATE          0xF016C
#define TU_REG_VM_WAIT_DMA_GUEST_LO         0xF0170
#define TU_REG_VM_WAIT_DMA_GUEST_HI         0xF0174
#define TU_REG_VM_WAIT_DMA_OFFSET_LO        0xF0178
#define TU_REG_VM_WAIT_DMA_OFFSET_HI        0xF017C
#define TU_REG_VM_WAIT_DMA_BYTES            0xF0180
#define TU_REG_VM_WAIT_DMA_EXEC             0xF0184
#define TU_REG_VM_WAIT_DMA_STATUS           0xF0188
#define TU_VM_WAITING                      1U
#define TU_VM_WAIT_DMA_OK                  1U
#define TU_VM_WAIT_DMA_FAILED              2U
#endif
#define TU_VM_CONTROL_ENABLE              1U
#define TU_VM_INVALIDATE_CONTEXT          1U
#define TU_VM_INVALIDATE_RANGE            2U

#endif

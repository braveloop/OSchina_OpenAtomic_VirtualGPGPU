#ifndef RVOS_RISCV_IOMMU_ABI_H
#define RVOS_RISCV_IOMMU_ABI_H

/* RISC-V IOMMU 1.0, base 32-byte device contexts and 4 KiB Sv39 leaves. */
#define RV_IOMMU_BASE 0x03010000ULL
#define RV_IOMMU_IOVA_BASE 0x100000000ULL
#define RV_IOMMU_IOVA_SIZE 0x40000000ULL
#define RV_IOMMU_PAGE_SIZE 4096U
#define RV_IOMMU_REG_CAP 0x0000U
#define RV_IOMMU_REG_FCTL 0x0008U
#define RV_IOMMU_REG_DDTP 0x0010U
#define RV_IOMMU_REG_CQB 0x0018U
#define RV_IOMMU_REG_CQH 0x0020U
#define RV_IOMMU_REG_CQT 0x0024U
#define RV_IOMMU_REG_FQB 0x0028U
#define RV_IOMMU_REG_FQH 0x0030U
#define RV_IOMMU_REG_FQT 0x0034U
#define RV_IOMMU_REG_CQCSR 0x0048U
#define RV_IOMMU_REG_FQCSR 0x004cU
#define RV_IOMMU_DDTP_1LVL 2U
#define RV_IOMMU_CQEN 1U
#define RV_IOMMU_CQON (1U << 16)
#define RV_IOMMU_CQ_ERROR ((1U << 8) | (1U << 9) | (1U << 10))
#define RV_IOMMU_FQEN 1U
#define RV_IOMMU_FQON (1U << 16)
#define RV_IOMMU_FQ_ERROR ((1U << 8) | (1U << 9))
#define RV_IOMMU_CAP_SV39 (1ULL << 9)
#define RV_IOMMU_PTE_V (1ULL << 0)
#define RV_IOMMU_PTE_R (1ULL << 1)
#define RV_IOMMU_PTE_W (1ULL << 2)
#define RV_IOMMU_PTE_U (1ULL << 4)
#define RV_IOMMU_PTE_A (1ULL << 6)
#define RV_IOMMU_PTE_D (1ULL << 7)
#define RV_IOMMU_DC_VALID 1ULL
#define RV_IOMMU_FSC_SV39 (8ULL << 60)
#define RV_IOMMU_CMD_IOTINVAL_VMA 1ULL
#define RV_IOMMU_CMD_IOFENCE_C 2ULL
#define RV_IOMMU_CMD_IODIR_DDT 3ULL
#define RV_IOMMU_CMD_PSCV (1ULL << 32)
#define RV_IOMMU_CMD_DV (1ULL << 33)

typedef struct RvIommuDeviceContext {
    unsigned long long tc;
    unsigned long long iohgatp;
    unsigned long long ta;
    unsigned long long fsc;
} RvIommuDeviceContext;

typedef struct RvIommuCommand {
    unsigned long long word0;
    unsigned long long word1;
} RvIommuCommand;

typedef struct RvIommuFault {
    unsigned long long header;
    unsigned long long reserved;
    unsigned long long iova;
    unsigned long long other;
} RvIommuFault;

#endif

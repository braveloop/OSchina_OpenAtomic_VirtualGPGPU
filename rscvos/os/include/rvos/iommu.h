#ifndef RVOS_IOMMU_H
#define RVOS_IOMMU_H

#include <rvos/types.h>
#include <rvos/pci.h>
#include "../../../../shared/riscv_iommu_abi.h"

typedef struct RvosIommuMapping {
    u64 iova;
    u64 physical;
    u32 pages;
    u32 first_page;
    u8 domain;
    u8 write;
    u8 active;
} RvosIommuMapping;

int iommu_register_platform_driver(void);
int rvos_iommu_attach(const PciDevice *device, u32 ordinal);
void rvos_iommu_detach(u32 ordinal);
int rvos_iommu_map(u32 ordinal, u64 physical, u64 bytes, bool device_writes,
                   RvosIommuMapping **mapping, u64 *iova);
int rvos_iommu_unmap(RvosIommuMapping *mapping);
u32 rvos_iommu_drain_faults(void);
u32 rvos_iommu_fault_count(void);
#if RVOS_IOMMU_FIXTURE
typedef struct RvosIommuSnapshot {
    u32 occupied_pages;
    u32 active_maps;
    u32 retained_leaf_pages;
} RvosIommuSnapshot;
RvosIommuSnapshot rvos_iommu_snapshot(u32 ordinal);
#endif
#if RVOS_IOMMU_STRICT_MODE
void rvos_iommu_strict_fixture(void);
#endif

#endif

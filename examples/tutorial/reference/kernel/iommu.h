#ifndef TU_REFERENCE_IOMMU_H
#define TU_REFERENCE_IOMMU_H

#include <rvos/os.h>

/* CPU physical backing remains private. Only iova is written to a GPU ring. */
typedef struct TuIommuMap {
    u64 physical;
    u64 iova;
    u32 card;
    u32 first_page;
    u32 pages;
    bool device_writes;
    bool live;
} TuIommuMap;

typedef struct TuIommuFault {
    u64 iova;
    u32 rid;
    u32 access;
    u32 cause;
} TuIommuFault;

int tu_iommu_setup(void);
int tu_iommu_map(u32 card, u64 physical, u32 bytes, bool device_writes,
                 TuIommuMap **handle, u64 *iova);
int tu_iommu_unmap(TuIommuMap *handle);
u32 tu_iommu_faults(void);
TuIommuFault tu_iommu_last_fault(void);
u32 tu_iommu_live(u32 card);
__attribute__((noreturn)) void tu_iommu_failstop(const char *reason);
int tu_iommu_test_set_user_permission(TuIommuMap *handle, bool allowed);
#if TU_IOMMU_STRICT_MODE
void tu_iommu_strict_fixture(void);
#endif

#endif

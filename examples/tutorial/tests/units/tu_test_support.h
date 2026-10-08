#ifndef RVOS_TU_TEST_SUPPORT_H
#define RVOS_TU_TEST_SUPPORT_H

#include "tu_contract.h"
#include <rvos/os.h>

volatile u32 *tu_unit_reg(const TuRing *ring, u32 offset);
u64 tu_unit_read64(const TuRing *ring, u32 low, u32 high);
int tu_unit_copy(TuRing *ring, DmaBuffer *page, u64 vram_offset,
                 void *buffer, u32 bytes, bool from_vram);
int tu_unit_expect_fault(TuRing *ring, u64 seqno, u64 old_completed,
                         u32 error_bits);
int tu_unit_reset_all(TuRing *rings, u32 count, DmaBuffer *page);

#endif

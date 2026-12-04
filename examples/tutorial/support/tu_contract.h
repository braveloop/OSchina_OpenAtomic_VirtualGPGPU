#ifndef RVOS_TUTORIAL_TU_CONTRACT_H
#define RVOS_TUTORIAL_TU_CONTRACT_H

#include <rvos/pci.h>
#include "../../../shared/gpgpu_abi.h"
#include "tu_device_abi.h"

/* Fixed QEMU topology used only by the independent tutorial kernel. */
#define PCIE_ECAM_BASE       0x30000000UL
#define PCIE_ECAM_MAP_SIZE   0x00100000UL
#define PCIE_MMIO_BASE       0x40000000UL
#define PCIE_MMIO_SIZE       0x40000000UL
#define PCIE_MMIO_HIGH_BASE  0x400000000UL
#define PCIE_MMIO_HIGH_SIZE  0x800000000UL
#define PCIE_IRQ_BASE        14U
#define PLIC_BASE            0x0c000000UL
#define PLIC_SIZE            0x00210000UL
#define PLIC_HART0_S_CONTEXT 1U
#define TIMER_TIMEBASE_HZ    10000000ULL
#if TU_HAS_UNIT_36
#include "tu_engine_abi.h"
#endif

/* Each stage adds its tested device subset; U12 adds a separate private UAPI. */
/* Array capacity; the execution matrix uses either one or six cards. */
#define TU_CARD_COUNT 6U
#define TU_VRAM_SIZE (4ULL * 1024 * 1024 * 1024)
#define TU_MAPPED_VRAM_SIZE (16ULL * 1024 * 1024)
#define TU_VRAM_PAGE_SIZE 4096ULL
#define TU_VRAM_EXTENTS 64U
#define TU_DEVICE_VERSION_BASE 0x54550000U
#define TU_BOOT_NEXT_ARG1 0x82200000ULL
#define TU_RING_OFFSET 0x10000ULL
#if TU_HAS_UNIT_41
#define TU_RING_ENTRIES 16U
#else
#define TU_RING_ENTRIES 4U
#endif
#define TU_DMA_PAGE_BYTES 4096U

/* Tutorial discovery record; production PciDevice owns driver-core state. */
typedef struct {
    u8 bus;
    u8 dev;
    u8 func;
    u16 vendor_id;
    u16 device_id;
    u8 int_pin;
    PciBar bar[6];
} TuPciDevice;

typedef struct {
    u64 offset;
    u64 size;
} TuVramExtent;

typedef struct {
    u64 capacity;
    u32 free_count;
    TuVramExtent free_extents[TU_VRAM_EXTENTS];
    TuVramExtent allocated[TU_VRAM_EXTENTS];
} TuVram;

typedef struct {
    const TuPciDevice *card;
    u64 offset;
    u32 entries;
    u32 tail;
    u64 next_seq;
    u32 generation;
#if TU_HAS_UNIT_35
    u64 active_d2d_seq;
    u32 active_d2d_generation;
    bool sticky_d2d_fault;
#endif
#if TU_HAS_UNIT_36
    u64 published_engine[2];
    u64 retired_engine[2];
#endif
} TuRing;

#if TU_HAS_UNIT_36
typedef struct TuEngineTicket {
    u32 reset_generation;
    u32 engine;
    u64 engine_seq;
    u64 global_seq;
} TuEngineTicket;
#endif

extern TuPciDevice tu_devices[TU_CARD_COUNT];
extern u32 tu_device_count;

void tu_puts(const char *text);
void tu_print_hex(u64 value);
void tu_print_dec(u64 value);

int tu_boot_check(u64 hart, u64 next_arg1);
u32 tu_pci_discover(TuPciDevice *out, u32 capacity);
int tu_mmio_map(const TuPciDevice *devices, u32 count);
int tu_vram_init(TuVram *vram, u64 capacity);
int tu_vram_alloc(TuVram *vram, u64 size, u64 alignment, u64 *offset);
int tu_vram_free(TuVram *vram, u64 offset, u64 size);
int tu_ring_init(TuRing *ring, const TuPciDevice *card, u64 offset,
                 u32 entries);
int tu_ring_submit(TuRing *ring, const GPGPUCommand *command, u64 *seqno);
#if TU_HAS_UNIT_36
int tu_ring_submit_engine(TuRing *ring, const GPGPUCommand *command,
                          TuEngineTicket *ticket);
#if TU_HAS_UNIT_41
int tu_ring_submit_graph_batch(TuRing *ring,
                                const GPGPUCommand *commands, u32 count,
                                u64 *last_seq);
#endif
int tu_ring_poll_engine(TuRing *ring, const TuEngineTicket *ticket);
#endif
int tu_ring_wait(TuRing *ring, u64 seqno);
#if TU_HAS_UNIT_22
/* One observation: 0 retired, 1 pending, or a private UAPI error. */
int tu_ring_poll(TuRing *ring, u64 seqno);
#endif
int tu_ring_reset(TuRing *ring);
#if TU_IOMMU
int tu_iommu_setup(void);
u32 tu_iommu_faults(void);
u32 tu_iommu_live(u32 card);
#endif
#if TU_HAS_UNIT_35
int tu_ring_recover(TuRing *ring);
#if TU_HAS_UNIT_53
int tu_ring_rebase_if_idle(TuRing *ring);
int tu_bo_rebase_idle_card(u32 device);
#endif
#endif
int tu_dma_transfer(TuRing *ring, u64 guest_phys, u64 vram_offset,
                    u32 bytes, bool from_vram);
int tu_dispatch_upload(TuRing *ring, u64 offset, const u8 *code, u32 bytes);
int tu_dispatch_launch_geometry(TuRing *ring, u64 code_offset,
                                u64 args_offset, u32 grid, u32 block,
                                u32 shared, u64 *seqno);
int tu_dispatch_launch(TuRing *ring, u64 code_offset, u64 args_offset,
                       u64 *seqno);
int tu_irq_init(const TuPciDevice *cards, u32 count);
u64 tu_irq_count(u32 ordinal);
u64 tu_irq_shared_count(void);

int tu_test_stage00(u64 hart, u64 next_arg1);
int tu_test_stage01(void);
int tu_test_stage02(void);
int tu_test_stage03(void);
int tu_test_stage04(void);
int tu_test_stage05(void);
int tu_test_stage06(void);
int tu_test_unit07(void);
int tu_test_unit08(void);
int tu_test_unit09(void);
int tu_test_unit10(void);
int tu_test_unit11(void);
int tu_test_unit12(void);
int tu_test_unit13(void);
int tu_test_unit14(void);
int tu_test_unit15(void);
int tu_test_unit16(void);
int tu_test_unit17(void);
int tu_test_unit18(void);
int tu_test_unit19(void);
int tu_test_unit20(void);
int tu_test_unit21(void);
int tu_test_unit22(void);
int tu_test_unit23(void);
int tu_test_unit24(void);
int tu_test_unit25(void);
int tu_test_unit26(void);
int tu_test_unit27(void);
int tu_test_unit28(void);
int tu_test_unit29(void);
int tu_test_unit30(void);
int tu_test_pool_base(void);
int tu_test_free_base(void);
int tu_test_unit31(void);
int tu_test_unit32(void);
int tu_test_unit33(void);
int tu_test_unit34(void);
int tu_test_unit35(void);
int tu_test_unit36(void);
int tu_test_unit37(void);
int tu_test_unit38(void);
int tu_test_unit39(void);
int tu_test_unit40(void);
int tu_test_unit41(void);
int tu_test_unit42(void);
int tu_test_unit43(void);
int tu_test_unit44(void);
int tu_test_unit45(void);
int tu_test_unit46(void);
int tu_test_unit47(void);
int tu_test_unit48(void);
int tu_test_unit49(void);
int tu_test_unit50(void);
int tu_test_unit51(void);
int tu_test_unit52(void);
int tu_test_unit53(void);
int tu_test_unit54(void);
int tu_test_unit55(void);
int tu_test_unit56(void);
int tu_test_unit57(void);
int tu_test_unit58(void);
int tu_test_unit59(void);
int tu_test_unit60(void);
int tu_test_device_stage01(void);
int tu_test_device_stage02(void);
int tu_test_device_stage03(TuRing *rings, u32 count);
int tu_test_device_stage06(TuRing *ring);

#endif

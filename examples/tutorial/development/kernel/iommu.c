#include "iommu.h"
#include "tu_contract.h"
#include "../../../../shared/riscv_iommu_abi.h"
#include <rvos/mmio.h>

#define TU_CQ_ENTRIES 256U
#define TU_FQ_ENTRIES 128U
#define TU_IOVA_PAGES (RV_IOMMU_IOVA_SIZE / RV_IOMMU_PAGE_SIZE)
#define TU_MAP_SLOTS 128U
#define TU_IOMMU_SPINS 1000000U

typedef struct {
    u64 root_pa;
    u64 l1_pa;
    u64 l0_pa[512];
    u64 occupied[TU_IOVA_PAGES / 64];
    TuIommuMap maps[TU_MAP_SLOTS];
    u16 rid;
    bool attached;
    bool quarantined;
} TuIommuDomain;

static TuIommuDomain domains[TU_CARD_COUNT];
static RvIommuDeviceContext *ddt;
static RvIommuCommand *cq;
static RvIommuFault *fq;
static u32 cq_tail;
static u32 fq_head;
static u32 fault_total;
static TuIommuFault last_fault;
static bool ready;

__attribute__((noreturn))
void tu_iommu_failstop(const char *reason)
{
    __asm__ volatile("csrci sstatus, 2" ::: "memory");
    tu_puts("TU IOMMU FAILSTOP ");
    tu_puts(reason);
    tu_puts("\n");
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}

static u64 page_alloc(void)
{
    PhysPageNum page = kalloc();
    return page.value << 12;
}

static u64 reg64(u32 offset)
{
    return *(volatile u64 *)(RV_IOMMU_BASE + offset);
}

static int queue(u64 word0, u64 word1)
{
    u32 next = (cq_tail + 1U) & (TU_CQ_ENTRIES - 1U);

    if (next == mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQH) ||
        (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) & RV_IOMMU_CQ_ERROR))
        return -1;
    cq[cq_tail].word0 = word0;
    cq[cq_tail].word1 = word1;
    mmio_release();
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_CQT, next);
    cq_tail = next;
    for (u32 spin = 0; spin < TU_IOMMU_SPINS; spin++) {
        if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) & RV_IOMMU_CQ_ERROR)
            return -1;
        if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQH) == next) {
            mmio_acquire();
            return 0;
        }
    }
    return -1;
}

static int invalidate(u32 card, bool ddt_changed)
{
    TuIommuDomain *domain = &domains[card];

    if (ddt_changed && queue(RV_IOMMU_CMD_IODIR_DDT | RV_IOMMU_CMD_DV |
                             ((u64)domain->rid << 40), 0))
        return -1;
    if (queue(RV_IOMMU_CMD_IOTINVAL_VMA | RV_IOMMU_CMD_PSCV |
              ((u64)(card + 1U) << 12), 0))
        return -1;
    return queue(RV_IOMMU_CMD_IOFENCE_C, 0);
}

static bool used(const TuIommuDomain *domain, u32 page)
{
    return (domain->occupied[page / 64U] >> (page % 64U)) & 1ULL;
}

static void set_used(TuIommuDomain *domain, u32 page, bool present)
{
    u64 mask = 1ULL << (page % 64U);
    if (present)
        domain->occupied[page / 64U] |= mask;
    else
        domain->occupied[page / 64U] &= ~mask;
}

int tu_iommu_setup(void)
{
    u64 ddt_pa, cq_pa, fq_pa, cap = reg64(RV_IOMMU_REG_CAP);

    if (ready || !(cap & RV_IOMMU_CAP_SV39) ||
        (cap & (1ULL << 23)) || ((cap >> 32) & 63U) < 34U ||
        !tu_device_count || tu_device_count > TU_CARD_COUNT)
        return -1;
    ddt_pa = page_alloc();
    cq_pa = page_alloc();
    fq_pa = page_alloc();
    if (!ddt_pa || !cq_pa || !fq_pa)
        return -1;
    ddt = (RvIommuDeviceContext *)ddt_pa;
    cq = (RvIommuCommand *)cq_pa;
    fq = (RvIommuFault *)fq_pa;
    mmio_write64(RV_IOMMU_BASE + RV_IOMMU_REG_CQB, (cq_pa >> 2) | 7U);
    mmio_write64(RV_IOMMU_BASE + RV_IOMMU_REG_FQB, (fq_pa >> 2) | 6U);
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR, RV_IOMMU_CQEN);
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR, RV_IOMMU_FQEN);
    for (u32 spin = 0; spin < TU_IOMMU_SPINS; spin++) {
        if ((mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) &
             RV_IOMMU_CQON) &&
            (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
             RV_IOMMU_FQON))
            break;
        if (spin == TU_IOMMU_SPINS - 1U)
            return -1;
    }
    mmio_write64(RV_IOMMU_BASE + RV_IOMMU_REG_DDTP,
                 (ddt_pa >> 2) | RV_IOMMU_DDTP_1LVL);
    for (u32 spin = 0; spin < TU_IOMMU_SPINS; spin++) {
        u64 value = reg64(RV_IOMMU_REG_DDTP);
        if (!(value & (1ULL << 4))) {
            if ((value & 15U) != RV_IOMMU_DDTP_1LVL)
                return -1;
            break;
        }
        if (spin == TU_IOMMU_SPINS - 1U)
            return -1;
    }
    for (u32 card = 0; card < tu_device_count; card++) {
        TuIommuDomain *domain = &domains[card];
        const TuPciDevice *device = &tu_devices[card];

        if (device->bus || device->func || device->dev >= 16U)
            return -1;
        domain->root_pa = page_alloc();
        domain->l1_pa = page_alloc();
        if (!domain->root_pa || !domain->l1_pa)
            return -1;
        ((u64 *)domain->root_pa)[RV_IOMMU_IOVA_BASE >> 30] =
            (domain->l1_pa >> 2) | RV_IOMMU_PTE_V;
        domain->rid = ((u16)device->dev << 3) | device->func;
        ddt[domain->rid].iohgatp = 0;
        ddt[domain->rid].ta = (u64)(card + 1U) << 12;
        ddt[domain->rid].fsc = RV_IOMMU_FSC_SV39 |
                                (domain->root_pa >> 12);
        mmio_release();
        ddt[domain->rid].tc = RV_IOMMU_DC_VALID;
        mmio_release();
        if (invalidate(card, true)) {
            domain->quarantined = true;
            tu_iommu_failstop("directory fence");
        }
        domain->attached = true;
    }
    ready = true;
    return 0;
}

int tu_iommu_map(u32 card, u64 physical, u32 bytes, bool device_writes,
                 TuIommuMap **handle, u64 *iova)
{
    TuIommuDomain *domain;
    TuIommuMap *record = 0;
    u64 base = physical & ~(u64)(RV_IOMMU_PAGE_SIZE - 1U);
    u64 offset = physical - base;
    u64 page_count = (offset + bytes + RV_IOMMU_PAGE_SIZE - 1U) /
                     RV_IOMMU_PAGE_SIZE;
    u32 first = TU_IOVA_PAGES;

    if (!ready || card >= tu_device_count || !handle || !iova || !bytes ||
        physical < KERNBASE || physical >= PHYSTOP ||
        bytes > PHYSTOP - physical || !page_count ||
        page_count > TU_IOVA_PAGES)
        return -1;
    domain = &domains[card];
    if (!domain->attached || domain->quarantined)
        return -1;
    for (u32 slot = 0; slot < TU_MAP_SLOTS; slot++) {
        if (!domain->maps[slot].live) {
            record = &domain->maps[slot];
            break;
        }
    }
    for (u32 start = 0; record && start <= TU_IOVA_PAGES - page_count;) {
        u32 at = 0;
        while (at < page_count && !used(domain, start + at))
            at++;
        if (at == page_count) {
            first = start;
            break;
        }
        start += at + 1U;
    }
    if (first == TU_IOVA_PAGES)
        return -1;
    for (u32 page = first; page < first + page_count; page++) {
        u32 table = page / 512U;
        if (!domain->l0_pa[table]) {
            domain->l0_pa[table] = page_alloc();
            if (!domain->l0_pa[table])
                return -1;
            ((u64 *)domain->l1_pa)[table] =
                (domain->l0_pa[table] >> 2) | RV_IOMMU_PTE_V;
        }
    }
    for (u32 page = first; page < first + page_count; page++) {
        u32 table = page / 512U;
        u32 entry = page % 512U;
        u64 pa = base + ((u64)(page - first) << 12);
        u64 perm = RV_IOMMU_PTE_V | RV_IOMMU_PTE_R | RV_IOMMU_PTE_U |
                   RV_IOMMU_PTE_A | RV_IOMMU_PTE_D;
        if (device_writes)
            perm |= RV_IOMMU_PTE_W;
        ((u64 *)domain->l0_pa[table])[entry] = (pa >> 2) | perm;
        set_used(domain, page, true);
    }
    mmio_release();
    if (invalidate(card, false)) {
        domain->quarantined = true;
        tu_iommu_failstop("map publication fence");
    }
    *record = (TuIommuMap){.physical = physical,
                           .iova = RV_IOMMU_IOVA_BASE +
                                   ((u64)first << 12) + offset,
                           .card = card, .first_page = first,
                           .pages = (u32)page_count,
                           .device_writes = device_writes,
                           .live = true};
    *handle = record;
    *iova = record->iova;
    return 0;
}

int tu_iommu_unmap(TuIommuMap *record)
{
    TuIommuDomain *domain;

    if (!record || !record->live || record->card >= tu_device_count)
        return -1;
    domain = &domains[record->card];
    if (domain->quarantined)
        return -1;
    for (u32 page = record->first_page;
         page < record->first_page + record->pages; page++)
        ((u64 *)domain->l0_pa[page / 512U])[page % 512U] = 0;
    mmio_release();
    if (invalidate(record->card, false)) {
        domain->quarantined = true;
        tu_iommu_failstop("unmap invalidation fence");
    }
    for (u32 page = record->first_page;
         page < record->first_page + record->pages; page++)
        set_used(domain, page, false);
    record->live = false;
    return 0;
}

u32 tu_iommu_faults(void)
{
    u32 tail;

    if (!ready)
        return 0;
    if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
        RV_IOMMU_FQ_ERROR)
        tu_iommu_failstop("fault queue overflow");
    tail = mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQT);
    mmio_acquire();
    while (fq_head != tail) {
        const RvIommuFault *fault = &fq[fq_head];
        last_fault = (TuIommuFault){.rid = (fault->header >> 40) & 0xffffffU,
                                    .access = (fault->header >> 34) & 0x3fU,
                                    .cause = fault->header & 0xfffU,
                                    .iova = fault->iova};
        tu_puts("TU IOMMU FAULT rid=");
        tu_print_hex(last_fault.rid);
        tu_puts(" iova=");
        tu_print_hex(last_fault.iova);
        tu_puts(" access=");
        tu_print_hex(last_fault.access);
        tu_puts(" cause=");
        tu_print_hex(last_fault.cause);
        tu_puts("\n");
        fault_total++;
        fq_head = (fq_head + 1U) & (TU_FQ_ENTRIES - 1U);
    }
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_FQH, fq_head);
    if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
        RV_IOMMU_FQ_ERROR)
        tu_iommu_failstop("fault queue overflow after drain");
    return fault_total;
}

u32 tu_iommu_live(u32 card)
{
    u32 count = 0;

    if (card >= tu_device_count)
        return 0;
    for (u32 slot = 0; slot < TU_MAP_SLOTS; slot++)
        count += domains[card].maps[slot].live;
    return count;
}

TuIommuFault tu_iommu_last_fault(void)
{
    return last_fault;
}

/* Test-only caller has completed or quiesced DMA before changing a live map. */
int tu_iommu_test_set_user_permission(TuIommuMap *record, bool allowed)
{
    TuIommuDomain *domain;

    if (!ready || !record || !record->live ||
        record->card >= tu_device_count)
        return -1;
    domain = &domains[record->card];
    if (!domain->attached || domain->quarantined ||
        record->first_page >= TU_IOVA_PAGES ||
        !record->pages ||
        record->pages > TU_IOVA_PAGES - record->first_page)
        return -1;
    for (u32 page = record->first_page;
         page < record->first_page + record->pages; page++) {
        u64 table = domain->l0_pa[page / 512U];

        if (!table || !(((u64 *)table)[page % 512U] & RV_IOMMU_PTE_V))
            return -1;
    }
    for (u32 page = record->first_page;
         page < record->first_page + record->pages; page++) {
        u64 *pte = &((u64 *)domain->l0_pa[page / 512U])[page % 512U];

        if (allowed)
            *pte |= RV_IOMMU_PTE_U;
        else
            *pte &= ~RV_IOMMU_PTE_U;
    }
    mmio_release();
    if (invalidate(record->card, false)) {
        domain->quarantined = true;
        tu_iommu_failstop("permission invalidation fence");
    }
    return 0;
}

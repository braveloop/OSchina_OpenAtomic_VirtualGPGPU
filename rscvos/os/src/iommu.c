#include <rvos/os.h>
#include <rvos/address.h>
#include <rvos/mmio.h>
#include <rvos/iommu.h>
#include <rvos/spinlock.h>

#define IOMMU_CQ_ENTRIES 256U
#define IOMMU_FQ_ENTRIES 128U
#define IOMMU_APERTURE_PAGES (RV_IOMMU_IOVA_SIZE / RV_IOMMU_PAGE_SIZE)
#define IOMMU_MAPPING_SLOTS 512U
#define IOMMU_SPINS 1000000U
#ifndef RVOS_IOMMU_STRICT_MODE
#define RVOS_IOMMU_STRICT_MODE 0
#endif

typedef struct IommuDomain {
    u64 root_pa;
    u64 second_pa;
    u64 leaf_pa[512];
    u64 occupied[IOMMU_APERTURE_PAGES / 64];
    RvosIommuMapping mappings[IOMMU_MAPPING_SLOTS];
    u16 rid;
    bool attached;
    bool quarantined;
} IommuDomain;

static IommuDomain domains[GPU_MAX_DEVICES];
static RvIommuDeviceContext *directory;
static RvIommuCommand *commands;
static RvIommuFault *faults;
static u64 directory_pa;
static u64 command_pa;
static u64 fault_pa;
static u32 command_tail;
static u32 fault_head;
static u32 fault_count;
static bool ready;
static RvosSpinLock iommu_lock = RVOS_SPINLOCK_INITIALIZER;

#if RVOS_IOMMU_STRICT_MODE
static bool strict_armed;
static bool strict_fired;
__attribute__((noreturn)) static void iommu_failstop(const char *reason);
static int iommu_queue(u64 word0, u64 word1);

static u32 strict_occupied(const IommuDomain *domain)
{
    u32 pages = 0;
    for (u32 i = 0; i < IOMMU_APERTURE_PAGES / 64; i++) {
        u64 bits = domain->occupied[i];
        while (bits) {
            pages += bits & 1U;
            bits >>= 1;
        }
    }
    return pages;
}

static u32 strict_active(const IommuDomain *domain)
{
    u32 active = 0;
    for (u32 i = 0; i < IOMMU_MAPPING_SLOTS; i++)
        active += domain->mappings[i].active;
    return active;
}

/* Submit a real unsupported CQ opcode; the following normal invalidate
 * observes CMD_ILL and enters the ordinary quarantine/fail-stop path. */
static void strict_inject(IommuDomain *domain, u32 ordinal, u64 physical,
                          u64 iova, u32 first, bool pte_present,
                          bool record_active)
{
    u32 before = mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR);
    u64 pte = ((u64 *)domain->leaf_pa[first / 512])[first % 512];

    if (!strict_armed || strict_fired)
        return;
    strict_fired = true;
    strict_armed = false;
    printk("IOMMU STRICT PRE mode=%d card=%d rid=%x pa=%lx iova=%lx "
           "quarantine=%d occupied=%d active=%d pte=%lx expect_pte=%d "
           "expect_active=%d cqcsr=%x\n",
           RVOS_IOMMU_STRICT_MODE, ordinal, domain->rid, physical, iova,
           domain->quarantined,
           strict_occupied(domain), strict_active(domain), pte,
           pte_present, record_active, before);
    if (!!(pte & RV_IOMMU_PTE_V) != pte_present ||
        !!record_active != (RVOS_IOMMU_STRICT_MODE == 2) ||
        (before & RV_IOMMU_CQ_ERROR))
        iommu_failstop("strict precondition");
    if (iommu_queue(0xffU, 0) == 0)
        iommu_failstop("strict illegal command returned success");
    printk("IOMMU STRICT INJECT mode=%d cqcsr=%x cmd_ill=%d\n",
           RVOS_IOMMU_STRICT_MODE,
           mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR),
           !!(mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) & (1U << 10)));
}
#endif

/* A failed CQ fence leaves publication unknown. No caller may reclaim the
 * backing page or reuse its IOVA; stop the guest before returning to one. */
__attribute__((noreturn)) static void iommu_failstop(const char *reason)
{
    __asm__ volatile("csrci sstatus, 2" ::: "memory");
    printk("IOMMU FAILSTOP %s cqcsr=%x fqcsr=%x cqh=%d cqt=%d\n",
           reason, mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR),
           mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR),
           mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQH),
           mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQT));
    for (;;)
        __asm__ volatile("wfi" ::: "memory");
}

static u64 iommu_reg64(u32 offset)
{
    return *(volatile u64 *)(RV_IOMMU_BASE + offset);
}

static u64 iommu_page(void)
{
    PhysPageNum page = kalloc();
    return page.value << 12;
}

static bool iommu_used(const IommuDomain *domain, u32 page)
{
    return (domain->occupied[page / 64] >> (page % 64)) & 1ULL;
}

static void iommu_set_used(IommuDomain *domain, u32 page, bool used)
{
    u64 mask = 1ULL << (page % 64);
    if (used)
        domain->occupied[page / 64] |= mask;
    else
        domain->occupied[page / 64] &= ~mask;
}

static int iommu_queue(u64 word0, u64 word1)
{
    u32 next = (command_tail + 1) & (IOMMU_CQ_ENTRIES - 1);

    if (next == mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQH) ||
        (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) & RV_IOMMU_CQ_ERROR))
        return -1;
    commands[command_tail].word0 = word0;
    commands[command_tail].word1 = word1;
    mmio_release();
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_CQT, next);
    command_tail = next;
    for (u32 spin = 0; spin < IOMMU_SPINS; spin++) {
        if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) &
            RV_IOMMU_CQ_ERROR)
            return -1;
        if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQH) == next) {
            mmio_acquire();
            return 0;
        }
    }
    return -1;
}

static int iommu_invalidate(u32 ordinal, bool directory_changed)
{
    IommuDomain *domain = &domains[ordinal];
    if (directory_changed &&
        iommu_queue(RV_IOMMU_CMD_IODIR_DDT | RV_IOMMU_CMD_DV |
                    ((u64)domain->rid << 40), 0))
        return -1;
    if (iommu_queue(RV_IOMMU_CMD_IOTINVAL_VMA | RV_IOMMU_CMD_PSCV |
                    ((u64)(ordinal + 1) << 12), 0))
        return -1;
    return iommu_queue(RV_IOMMU_CMD_IOFENCE_C, 0);
}

int rvos_iommu_init(void)
{
    u64 cap = iommu_reg64(RV_IOMMU_REG_CAP);

    if (ready || !(cap & RV_IOMMU_CAP_SV39) ||
        (cap & (1ULL << 23)) || ((cap >> 32) & 63) < 34)
        return -1;
    directory_pa = iommu_page();
    command_pa = iommu_page();
    fault_pa = iommu_page();
    if (!directory_pa || !command_pa || !fault_pa)
        return -1;
    directory = (RvIommuDeviceContext *)directory_pa;
    commands = (RvIommuCommand *)command_pa;
    faults = (RvIommuFault *)fault_pa;
    /* Queue capacity is 2 << LOG2SZ, not 1 << LOG2SZ. */
    mmio_write64(RV_IOMMU_BASE + RV_IOMMU_REG_CQB,
                 (command_pa >> 2) | 7U);
    mmio_write64(RV_IOMMU_BASE + RV_IOMMU_REG_FQB,
                 (fault_pa >> 2) | 6U);
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR, RV_IOMMU_CQEN);
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR, RV_IOMMU_FQEN);
    for (u32 spin = 0; spin < IOMMU_SPINS; spin++) {
        if ((mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR) &
             RV_IOMMU_CQON) &&
            (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
             RV_IOMMU_FQON))
            break;
        if (spin == IOMMU_SPINS - 1)
            return -1;
    }
    mmio_write64(RV_IOMMU_BASE + RV_IOMMU_REG_DDTP,
                 (directory_pa >> 2) | RV_IOMMU_DDTP_1LVL);
    for (u32 spin = 0; spin < IOMMU_SPINS; spin++) {
        u64 value = iommu_reg64(RV_IOMMU_REG_DDTP);
        if (!(value & (1ULL << 4))) {
            if ((value & 15) != RV_IOMMU_DDTP_1LVL)
                return -1;
            ready = true;
            return 0;
        }
    }
    return -1;
}

int rvos_iommu_attach(const PciDevice *device)
{
    u32 ordinal = device - gpu_pci_devices;
    IommuDomain *domain;
    u64 *root;
    u64 *second;
    reg_t flags;
    int result;

    if (!ready || ordinal >= gpu_pci_device_count || device->bus ||
        device->func || device->dev >= 16)
        return -1;
    flags = spin_lock_irqsave(&iommu_lock);
    domain = &domains[ordinal];
    if (domain->attached) {
        spin_unlock_irqrestore(&iommu_lock, flags);
        return -1;
    }
    domain->root_pa = iommu_page();
    domain->second_pa = iommu_page();
    if (!domain->root_pa || !domain->second_pa) {
        spin_unlock_irqrestore(&iommu_lock, flags);
        return -1;
    }
    root = (u64 *)domain->root_pa;
    second = (u64 *)domain->second_pa;
    root[RV_IOMMU_IOVA_BASE >> 30] = (domain->second_pa >> 2) |
                                         RV_IOMMU_PTE_V;
    (void)second;
    domain->rid = ((u16)device->dev << 3) | device->func;
    directory[domain->rid].iohgatp = 0;
    directory[domain->rid].ta = (u64)(ordinal + 1) << 12;
    directory[domain->rid].fsc = RV_IOMMU_FSC_SV39 |
                                 (domain->root_pa >> 12);
    mmio_release();
    directory[domain->rid].tc = RV_IOMMU_DC_VALID;
    mmio_release();
    result = iommu_invalidate(ordinal, true);
    if (result)
        iommu_failstop("attach directory fence");
    domain->attached = true;
    spin_unlock_irqrestore(&iommu_lock, flags);
    return result;
}

int rvos_iommu_map(u32 ordinal, u64 physical, u64 bytes, bool device_writes,
                   RvosIommuMapping **mapping, u64 *iova)
{
    IommuDomain *domain;
    RvosIommuMapping *record = NULL;
    u64 base = physical & ~(u64)(RV_IOMMU_PAGE_SIZE - 1);
    u64 offset = physical - base;
    u64 pages64 = (offset + bytes + RV_IOMMU_PAGE_SIZE - 1) /
                  RV_IOMMU_PAGE_SIZE;
    u32 pages, first = IOMMU_APERTURE_PAGES;
    reg_t flags;

    if (!mapping || !iova || !bytes || ordinal >= gpu_pci_device_count ||
        physical < KERNBASE || physical >= PHYSTOP ||
        bytes > PHYSTOP - physical || pages64 > IOMMU_APERTURE_PAGES)
        return -1;
    flags = spin_lock_irqsave(&iommu_lock);
    domain = &domains[ordinal];
    if (!domain->attached || domain->quarantined) {
        spin_unlock_irqrestore(&iommu_lock, flags);
        return -1;
    }
    for (u32 slot = 0; slot < IOMMU_MAPPING_SLOTS; slot++) {
        if (!domain->mappings[slot].active) {
            record = &domain->mappings[slot];
            break;
        }
    }
    pages = (u32)pages64;
    for (u32 start = 0; record && start <= IOMMU_APERTURE_PAGES - pages;) {
        u32 at = 0;
        while (at < pages && !iommu_used(domain, start + at))
            at++;
        if (at == pages) {
            first = start;
            break;
        }
        start += at + 1;
    }
    if (first == IOMMU_APERTURE_PAGES) {
        spin_unlock_irqrestore(&iommu_lock, flags);
        return -1;
    }
    /* A 1 GiB aperture needs one L1 and at most 512 L0 table pages. */
    for (u32 page = first; page < first + pages; page++) {
        u32 table = page / 512;
        if (!domain->leaf_pa[table]) {
            domain->leaf_pa[table] = iommu_page();
            if (!domain->leaf_pa[table]) {
                spin_unlock_irqrestore(&iommu_lock, flags);
                return -1;
            }
            ((u64 *)domain->second_pa)[table] =
                (domain->leaf_pa[table] >> 2) | RV_IOMMU_PTE_V;
        }
    }
    for (u32 page = first; page < first + pages; page++) {
        u32 table = page / 512;
        u32 entry = page % 512;
        u64 pa = base + ((u64)(page - first) << 12);
        u64 perm = RV_IOMMU_PTE_V | RV_IOMMU_PTE_R | RV_IOMMU_PTE_U |
                   RV_IOMMU_PTE_A | RV_IOMMU_PTE_D;
        if (device_writes)
            perm |= RV_IOMMU_PTE_W;
        ((u64 *)domain->leaf_pa[table])[entry] = (pa >> 2) | perm;
        iommu_set_used(domain, page, true);
    }
    mmio_release();
#if RVOS_IOMMU_STRICT_MODE == 1
    strict_inject(domain, ordinal, physical,
                  RV_IOMMU_IOVA_BASE + ((u64)first << 12) + offset,
                  first, true, record->active);
#endif
    if (iommu_invalidate(ordinal, false)) {
        domain->quarantined = true;
#if RVOS_IOMMU_STRICT_MODE == 1
        if (strict_fired)
            printk("IOMMU STRICT RETAIN mode=1 quarantine=%d occupied=%d "
                   "active=%d backing=%lx iova=%lx pte=%lx cqcsr=%x\n",
                   domain->quarantined, strict_occupied(domain),
                   strict_active(domain), physical,
                   RV_IOMMU_IOVA_BASE + ((u64)first << 12) + offset,
                   ((u64 *)domain->leaf_pa[first / 512])[first % 512],
                   mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR));
#endif
        iommu_failstop("map publication fence");
    }
    record->iova = RV_IOMMU_IOVA_BASE + ((u64)first << 12) + offset;
    record->physical = physical;
    record->pages = pages;
    record->first_page = first;
    record->domain = ordinal;
    record->write = device_writes;
    record->active = true;
    *mapping = record;
    *iova = record->iova;
    spin_unlock_irqrestore(&iommu_lock, flags);
    return 0;
}

int rvos_iommu_unmap(RvosIommuMapping *record)
{
    IommuDomain *domain;
    reg_t flags;

    if (!record || !record->active || record->domain >= gpu_pci_device_count)
        return -1;
    flags = spin_lock_irqsave(&iommu_lock);
    domain = &domains[record->domain];
    if (domain->quarantined) {
        spin_unlock_irqrestore(&iommu_lock, flags);
        return -1;
    }
    for (u32 page = record->first_page;
         page < record->first_page + record->pages; page++)
        ((u64 *)domain->leaf_pa[page / 512])[page % 512] = 0;
    mmio_release();
#if RVOS_IOMMU_STRICT_MODE == 2
    strict_inject(domain, record->domain, record->physical, record->iova,
                  record->first_page, false, record->active);
#endif
    if (iommu_invalidate(record->domain, false)) {
        domain->quarantined = true;
#if RVOS_IOMMU_STRICT_MODE == 2
        if (strict_fired)
            printk("IOMMU STRICT RETAIN mode=2 quarantine=%d occupied=%d "
                   "active=%d backing=%lx iova=%lx pte=%lx cqcsr=%x\n",
                   domain->quarantined, strict_occupied(domain),
                   strict_active(domain), record->physical, record->iova,
                   ((u64 *)domain->leaf_pa[record->first_page / 512])
                        [record->first_page % 512],
                   mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_CQCSR));
#endif
        iommu_failstop("unmap invalidation fence");
    }
    for (u32 page = record->first_page;
         page < record->first_page + record->pages; page++)
        iommu_set_used(domain, page, false);
    record->active = false;
    spin_unlock_irqrestore(&iommu_lock, flags);
    return 0;
}

u32 rvos_iommu_drain_faults(void)
{
    u32 tail;
    reg_t flags = spin_lock_irqsave(&iommu_lock);

    if (!ready) {
        spin_unlock_irqrestore(&iommu_lock, flags);
        return 0;
    }
    if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
        RV_IOMMU_FQ_ERROR)
        iommu_failstop("fault queue overflow");
    tail = mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQT);
    mmio_acquire();
    while (fault_head != tail) {
        const RvIommuFault *fault = &faults[fault_head];
        u32 rid = (fault->header >> 40) & 0xffffffU;
        u32 cause = fault->header & 0xfffU;
        u32 access = (fault->header >> 34) & 0x3fU;

        printk("IOMMU FAULT rid=%x iova=%lx access=%d cause=%d\n",
               rid, fault->iova, access, cause);
        fault_count++;
        fault_head = (fault_head + 1) & (IOMMU_FQ_ENTRIES - 1);
    }
    mmio_write32(RV_IOMMU_BASE + RV_IOMMU_REG_FQH, fault_head);
    if (mmio_read32(RV_IOMMU_BASE + RV_IOMMU_REG_FQCSR) &
        RV_IOMMU_FQ_ERROR)
        iommu_failstop("fault queue overflow after drain");
    spin_unlock_irqrestore(&iommu_lock, flags);
    return fault_count;
}

u32 rvos_iommu_fault_count(void)
{
    return fault_count;
}

#if RVOS_IOMMU_FIXTURE
RvosIommuSnapshot rvos_iommu_snapshot(u32 ordinal)
{
    RvosIommuSnapshot snapshot = {0};
    reg_t flags = spin_lock_irqsave(&iommu_lock);

    if (ordinal < gpu_pci_device_count) {
        IommuDomain *domain = &domains[ordinal];
        for (u32 page = 0; page < IOMMU_APERTURE_PAGES; page++)
            snapshot.occupied_pages += iommu_used(domain, page);
        for (u32 slot = 0; slot < IOMMU_MAPPING_SLOTS; slot++)
            snapshot.active_maps += domain->mappings[slot].active;
        for (u32 table = 0; table < 512; table++)
            snapshot.retained_leaf_pages += !!domain->leaf_pa[table];
    }
    spin_unlock_irqrestore(&iommu_lock, flags);
    return snapshot;
}
#endif

#if RVOS_IOMMU_STRICT_MODE
void rvos_iommu_strict_fixture(void)
{
    u64 physical = iommu_page(), iova = 0;
    RvosIommuMapping *mapping = NULL;

    if (!physical)
        iommu_failstop("strict backing allocation");
#if RVOS_IOMMU_STRICT_MODE == 1
    strict_armed = true;
#endif
    if (rvos_iommu_map(0, physical, RV_IOMMU_PAGE_SIZE, false,
                       &mapping, &iova)) {
        printk("IOMMU STRICT UNEXPECTED_RETURN mode=%d operation=map\n",
               RVOS_IOMMU_STRICT_MODE);
        iommu_failstop("strict map returned");
    }
#if RVOS_IOMMU_STRICT_MODE == 2
    strict_armed = true;
#endif
    if (rvos_iommu_unmap(mapping)) {
        printk("IOMMU STRICT UNEXPECTED_RETURN mode=%d operation=unmap\n",
               RVOS_IOMMU_STRICT_MODE);
        iommu_failstop("strict unmap returned");
    }
    printk("IOMMU STRICT UNEXPECTED_RETURN mode=%d operation=complete\n",
           RVOS_IOMMU_STRICT_MODE);
    iommu_failstop("strict fixture completed");
}
#endif

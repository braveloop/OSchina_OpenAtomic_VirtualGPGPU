#include <rvos/os.h>
#include <rvos/mmio.h>
#include <rvos/pci.h>
#include <rvos/platform.h>
#include <rvos/plic.h>
#include <rvos/spinlock.h>

#define PLIC_IRQ_HANDLERS 16U
#define PLIC_DT_CELLS 128U

typedef struct {
    u32 irq;
    void (*handler)(void *);
    void *cookie;
} PlicIrqHandler;

static PlicIrqHandler handlers[PLIC_IRQ_HANDLERS];
static u32 handler_count;
static u64 plic_base;
static u32 plic_ndev;
static u32 plic_context;
static u64 plic_hartid;
static bool plic_ready;
static volatile u64 external_events;
static volatile u64 spurious_events;
static RvosSpinLock plic_lock = RVOS_SPINLOCK_INITIALIZER;

static u64 plic_enable_addr(u32 irq)
{
    return plic_base + PLIC_ENABLE_BASE +
           (u64)plic_context * PLIC_ENABLE_STRIDE + (irq / 32U) * 4U;
}

static u64 plic_context_addr(void)
{
    return plic_base + PLIC_CONTEXT_BASE +
           (u64)plic_context * PLIC_CONTEXT_STRIDE;
}

static int plic_probe(const PlatformDevice *device)
{
    u32 cells[PLIC_DT_CELLS];
    u32 ndev;
    unsigned long base, size;
    int count;
    bool found = false;

    if (plic_ready || !of_phandle(&device->of_node) ||
        of_get_u32(&device->of_node, "riscv,ndev", &ndev) ||
        !ndev || ndev > 127U ||
        platform_ioremap(device, &base, &size))
        return -1;
    count = of_get_cells(&device->of_node, "interrupts-extended", cells,
                         PLIC_DT_CELLS);
    if (count <= 0 || (count & 1)) {
        platform_iounmap(base, size);
        return -1;
    }
    /* Tuple position is the PLIC context, including disabled M-mode slots. */
    for (int i = 0; i < count; i += 2) {
        DeviceNode intc, cpu;
        u32 hart;
        if (cells[i + 1] != 9U ||
            of_find_phandle(&device->of_node, cells[i], &intc) ||
            of_parent(&intc, &cpu) ||
            of_get_u32(&cpu, "reg", &hart))
            continue;
        if (hart == plic_hartid) {
            plic_context = (u32)i / 2U;
            found = true;
            break;
        }
    }
    if (!found || size < PLIC_CONTEXT_BASE +
                          (u64)plic_context * PLIC_CONTEXT_STRIDE + 8U ||
        size < PLIC_ENABLE_BASE +
               (u64)plic_context * PLIC_ENABLE_STRIDE +
               ((u64)ndev / 32U) * 4U + 4U ||
        size < PLIC_PRIORITY_BASE + (u64)ndev * 4U + 4U) {
        platform_iounmap(base, size);
        return -1;
    }
    plic_base = base;
    plic_ndev = ndev;
    mmio_write32(plic_context_addr(), 0U);
    mmio_mb();
    plic_ready = true;
    w_sie(r_sie() | SIE_SEIE);
    w_sstatus(r_sstatus() | (1UL << 1));
    return 0;
}

static const PlatformId plic_ids[] = {{"riscv,plic0"}, {0}};
static const PlatformDriver plic_driver = {
    .driver = {.name = "riscv-plic"},
    .of_match_table = plic_ids,
    .probe = plic_probe,
};

int plic_register_driver(u64 hartid)
{
    plic_hartid = hartid;
    return platform_driver_register(&plic_driver);
}

int plic_register_irq(u32 irq, void (*handler)(void *), void *cookie)
{
    reg_t flags;
    if (!plic_ready || !irq || irq > plic_ndev || !handler)
        return -1;
    flags = spin_lock_irqsave(&plic_lock);
    if (handler_count == PLIC_IRQ_HANDLERS) {
        spin_unlock_irqrestore(&plic_lock, flags);
        return -1;
    }
    handlers[handler_count].irq = irq;
    handlers[handler_count].handler = handler;
    handlers[handler_count].cookie = cookie;
    mmio_mb();
    handler_count++;
    spin_unlock_irqrestore(&plic_lock, flags);
    return 0;
}

void plic_unregister_irq(u32 irq, void (*handler)(void *), void *cookie)
{
    reg_t flags = spin_lock_irqsave(&plic_lock);
    for (u32 i = 0; i < handler_count; i++) {
        if (handlers[i].irq != irq || handlers[i].handler != handler ||
            handlers[i].cookie != cookie)
            continue;
        for (u32 j = i + 1; j < handler_count; j++)
            handlers[j - 1] = handlers[j];
        handler_count--;
        break;
    }
    spin_unlock_irqrestore(&plic_lock, flags);
}

int plic_enable_irq(u32 irq)
{
    reg_t flags;
    bool registered = false;
    if (!plic_ready || !irq || irq > plic_ndev)
        return -1;
    flags = spin_lock_irqsave(&plic_lock);
    for (u32 i = 0; i < handler_count; i++)
        registered |= handlers[i].irq == irq;
    if (!registered) {
        spin_unlock_irqrestore(&plic_lock, flags);
        return -1;
    }
    mmio_write32(plic_base + PLIC_PRIORITY_BASE + (u64)irq * 4U, 1U);
    u64 enable = plic_enable_addr(irq);
    u32 bits = mmio_read32(enable);
    mmio_write32(enable, bits | (1U << (irq & 31U)));
    mmio_mb();
    spin_unlock_irqrestore(&plic_lock, flags);
    return 0;
}

u32 plic_context_id(void) { return plic_context; }
u64 plic_irq_enable_address(u32 irq) { return plic_enable_addr(irq); }
u64 plic_claim_address(void) { return plic_context_addr() + 4U; }

void plic_handle_external(void)
{
    u64 claim = plic_claim_address();
    u32 irq = mmio_read32(claim);
    bool registered = false;

    if (!irq) {
        spurious_events++;
        return;
    }
    external_events++;
    for (u32 i = 0; i < handler_count; i++) {
        if (handlers[i].irq == irq) {
            registered = true;
            handlers[i].handler(handlers[i].cookie);
        }
    }
    if (!registered)
        spurious_events++;
    /* Handlers acknowledge their device before PLIC completion. */
    mmio_write32(claim, irq);
    mmio_mb();
}

u64 plic_external_count(void) { return external_events; }
u64 plic_spurious_count(void) { return spurious_events; }

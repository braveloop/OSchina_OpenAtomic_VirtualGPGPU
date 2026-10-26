#include "tu_contract.h"
#include <rvos/os.h>
#include <rvos/mmio.h>
#include <rvos/plic.h>

extern PageTable kernel_pagetable;
extern void tu_irq_entry(void);

static const TuPciDevice *tu_irq_cards;
static u32 tu_irq_card_count;
static volatile u64 tu_irq_hits[TU_CARD_COUNT];
static volatile u64 tu_irq_shared_hits;

static u64 tu_plic_context(void)
{
    return PLIC_BASE + PLIC_CONTEXT_BASE +
           (u64)PLIC_HART0_S_CONTEXT * PLIC_CONTEXT_STRIDE;
}

int tu_irq_init(const TuPciDevice *cards, u32 count)
{
    if (!cards || !count || count > TU_CARD_COUNT)
        return -1;
    __asm__ volatile("csrc sstatus, %0" :: "r"(1ULL << 1) : "memory");
    PageTable_map(&kernel_pagetable,
                  virt_addr_from_size_t(PLIC_BASE),
                  phys_addr_from_size_t(PLIC_BASE),
                  PLIC_SIZE, PTE_R | PTE_W);
    __asm__ volatile("sfence.vma" ::: "memory");
    tu_irq_cards = cards;
    tu_irq_card_count = count;
    __asm__ volatile("csrw stvec, %0" :: "r"((u64)tu_irq_entry) : "memory");
    for (u32 i = 0; i < count; ++i) {
        u32 pin = cards[i].int_pin;
        u32 irq;
        u64 enable;
        u32 bits;

        if (pin < 1U || pin > 4U)
            return -1;
        irq = PCIE_IRQ_BASE + ((cards[i].dev + pin - 1U) % 4U);
        /* This board passes priority_base=0x04 to sifive_plic_create. */
        mmio_write32(PLIC_BASE + PLIC_PRIORITY_BASE +
                     (u64)irq * 4U, 1U);
        enable = PLIC_BASE + PLIC_ENABLE_BASE +
                 (u64)PLIC_HART0_S_CONTEXT * PLIC_ENABLE_STRIDE +
                 (irq / 32U) * 4U;
        bits = mmio_read32(enable);
        mmio_write32(enable, bits | (1U << (irq & 31U)));
        tu_irq_hits[i] = 0;
    }
    tu_irq_shared_hits = 0;
    mmio_write32(tu_plic_context(), 0U);
    mmio_mb();
    __asm__ volatile("csrs sie, %0" :: "r"(1ULL << 9) : "memory");
    __asm__ volatile("csrs sstatus, %0" :: "r"(1ULL << 1) : "memory");
    return 0;
}

void tu_irq_trap(u64 cause)
{
    u64 claim = tu_plic_context() + 4U;

#if TU_HAS_UNIT_30
    if (cause == ((1ULL << 63) | 5U)) {
        sbi_set_timer(~0ULL); /* Re-arm only at the scheduler's idle check. */
        return;
    }
#endif
    if (cause != ((1ULL << 63) | 9U)) {
        u64 epc, value;

        __asm__ volatile("csrr %0, sepc" : "=r"(epc));
        __asm__ volatile("csrr %0, stval" : "=r"(value));
        tu_puts("TU IRQ unexpected trap cause=");
        tu_print_hex(cause);
        tu_puts(" epc=");
        tu_print_hex(epc);
        tu_puts(" stval=");
        tu_print_hex(value);
        tu_puts("\n");
        for (;;)
            __asm__ volatile("wfi");
    }
    for (;;) {
        u32 irq = mmio_read32(claim);
        u32 serviced = 0;

        if (!irq)
            break;
        for (u32 i = 0; i < tu_irq_card_count; ++i) {
            const TuPciDevice *card = &tu_irq_cards[i];
            u32 route = PCIE_IRQ_BASE +
                        ((card->dev + card->int_pin - 1U) % 4U);
            volatile u32 *control = (volatile u32 *)card->bar[0].addr;
            u32 pending;

            if (route != irq)
                continue;
            pending = control[GPGPU_REG_IRQ_STATUS / 4U] &
                      control[GPGPU_REG_IRQ_ENABLE / 4U];
            if (!pending)
                continue;
            control[GPGPU_REG_IRQ_ACK / 4U] = pending;
            tu_irq_hits[i]++;
            serviced++;
        }
        if (serviced > 1U)
            tu_irq_shared_hits++;
        mmio_mb(); /* Device ACK precedes PLIC completion. */
        mmio_write32(claim, irq);
    }
}

u64 tu_irq_count(u32 ordinal)
{
    return ordinal < tu_irq_card_count ? tu_irq_hits[ordinal] : 0;
}

u64 tu_irq_shared_count(void)
{
    return tu_irq_shared_hits;
}

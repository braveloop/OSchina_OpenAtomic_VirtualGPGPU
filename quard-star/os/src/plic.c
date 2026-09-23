#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/mmio.h>
#include <rvos/pci.h>
#include <rvos/plic.h>

static volatile u64 external_events;
static volatile u64 spurious_events;

static u64 plic_enable_addr(u32 context, u32 irq)
{
    return PLIC_BASE + PLIC_ENABLE_BASE +
           (u64)context * PLIC_ENABLE_STRIDE + (irq / 32U) * 4U;
}

static u64 plic_context_addr(u32 context)
{
    return PLIC_BASE + PLIC_CONTEXT_BASE +
           (u64)context * PLIC_CONTEXT_STRIDE;
}

void plic_init(void)
{
    if (!gpu_pci_device_count) {
        panic("PLIC: invalid GPGPU IRQ");
    }
    for (u32 ordinal = 0; ordinal < gpu_pci_device_count; ordinal++) {
        u32 irq = gpu_pci_devices[ordinal].plic_irq;
        u64 enable;
        u32 bits;

        if (!irq || irq >= 127U) {
            panic("PLIC: invalid GPGPU IRQ");
        }
        mmio_write32(PLIC_BASE + PLIC_PRIORITY_BASE + (u64)irq * 4U, 1U);
        enable = plic_enable_addr(PLIC_HART0_S_CONTEXT, irq);
        bits = mmio_read32(enable);
        mmio_write32(enable, bits | (1U << (irq & 31U)));
        printk("PLIC GPU IRQ PASS ordinal=%d irq=%d context=%d enable=%lx claim=%lx\n",
               ordinal, irq, PLIC_HART0_S_CONTEXT, enable,
               plic_context_addr(PLIC_HART0_S_CONTEXT) + 4U);
    }
    mmio_write32(plic_context_addr(PLIC_HART0_S_CONTEXT), 0U);
    mmio_mb();

    w_sie(r_sie() | SIE_SEIE);
    w_sstatus(r_sstatus() | (1UL << 1));
}

void plic_handle_external(void)
{
    u64 claim = plic_context_addr(PLIC_HART0_S_CONTEXT) + 4U;
    u32 irq = mmio_read32(claim);

    if (!irq) {
        spurious_events++;
        return;
    }

    external_events++;
    bool gpu_line = false;
    for (u32 ordinal = 0; ordinal < gpu_pci_device_count; ordinal++) {
        GpuDevice *gpu = gpu_device_get(ordinal);

        if (irq == gpu_pci_devices[ordinal].plic_irq) {
            gpu_line = true;
            if (gpu_irq_pending(gpu)) {
                gpu_handle_irq(gpu);
            }
        }
    }
    if (!gpu_line) {
        spurious_events++;
    }

    /* Device ACK happens in gpu_handle_irq(), before PLIC complete. */
    mmio_write32(claim, irq);
    mmio_mb();
}

u64 plic_external_count(void)
{
    return external_events;
}

u64 plic_spurious_count(void)
{
    return spurious_events;
}

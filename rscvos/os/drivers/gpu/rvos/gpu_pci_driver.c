#include <rvos/os.h>
#include <rvos/pci.h>
#include <rvos/gpgpu.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/mmio.h>
#include <rvos/vram.h>
#include <rvos/weights.h>
#include <rvos/plic.h>

PciDevice *gpu_pci_devices[GPU_MAX_DEVICES];
u32 gpu_pci_device_count;
int gpu_boot_weight_status = 1;
static u32 total_gpu_devices;
static int gpu_probe(PciDevice *pci, const PciId *id);
static const PciId gpu_ids[] = {
    {GPGPU_VENDOR_ID, GPGPU_DEVICE_ID}, {0, 0}
};
static const PciDriver gpu_driver = {{"rvos-gpgpu"}, gpu_ids, gpu_probe};

static void gpu_plic_irq(void *cookie)
{
    GpuDevice *gpu = cookie;
    if (gpu_irq_pending(gpu))
        gpu_handle_irq(gpu);
}

static int gpu_probe(PciDevice *pci, const PciId *id)
{
    u32 ordinal = gpu_pci_device_count;
    if (!total_gpu_devices)
        total_gpu_devices = pci_count_matching_devices(&gpu_driver);
    if (!id || !total_gpu_devices || total_gpu_devices > GPU_MAX_DEVICES ||
        ordinal == GPU_MAX_DEVICES || pci->bus || pci->func ||
        pci->dev >= 16 || !pci->plic_irq ||
        pci->bar[0].is_io || !pci->bar[0].size ||
        pci->bar[2].is_io ||
        pci->bar[2].size < GPU_VRAM_WINDOW_SIZE ||
        pci->bar[4].is_io || !pci->bar[4].size)
        return -1;

    GpuDevice *gpu = gpu_device_probe_slot(ordinal);
    gpu_map_kernel_device_mmio(pci);
    if (pci_enable_device_mem(pci))
        goto fail_map;
    mmio_write32(pci->bar[0].addr + GPGPU_REG_IRQ_ENABLE, 0);
    mmio_write32(pci->bar[0].addr + GPGPU_REG_IRQ_ACK, 0xffffffffu);
    mmio_mb();
    if (!ordinal && gpu_selftest(pci))
        goto fail_gpu;
    if (gpu_init(gpu, pci, ordinal))
        goto fail_gpu;
    int weight_status = weights_init(gpu, pci, total_gpu_devices);
    if (weight_status < 0)
        goto fail_gpu;
    u64 zone_b_start = weight_status == 0
                     ? weights_reserved_end(gpu) : VRAM_CTRL_SIZE;
    if (vram_init(gpu, pci->bar[2].size, zone_b_start) ||
        gpu_vm_system_init(gpu))
        goto fail_gpu;
    if (plic_register_irq(pci->plic_irq, gpu_plic_irq, gpu))
        goto fail_gpu;
    if (plic_enable_irq(pci->plic_irq)) {
        plic_unregister_irq(pci->plic_irq, gpu_plic_irq, gpu);
        goto fail_gpu;
    }
    gpu_pci_devices[ordinal] = pci;
    gpu_pci_device_count = ordinal + 1;
    if (!ordinal)
        gpu_boot_weight_status = weight_status;
    pci_set_master(pci);
    mmio_write32(pci->bar[0].addr + GPGPU_REG_IRQ_ACK, 0xffffffffu);
    mmio_write32(pci->bar[0].addr + GPGPU_REG_IRQ_ENABLE,
                 GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_DMA_DONE |
                 GPGPU_IRQ_ERROR | GPGPU_IRQ_MANAGED_FAULT);
    mmio_mb();
    printk("PLIC GPU IRQ PASS ordinal=%d irq=%d context=%d enable=%lx claim=%lx\n",
           ordinal, pci->plic_irq, plic_context_id(),
           plic_irq_enable_address(pci->plic_irq), plic_claim_address());
    return 0;

fail_gpu:
    gpu_probe_cleanup(gpu);
    pci_disable_device(pci);
fail_map:
    gpu_unmap_kernel_device_mmio(pci);
    return -1;
}

int gpu_register_pci_driver(void)
{
    total_gpu_devices = pci_count_matching_devices(&gpu_driver);
    if (total_gpu_devices > GPU_MAX_DEVICES)
        return -1;
    return pci_register_driver(&gpu_driver);
}

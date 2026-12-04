#include <rvos/os.h>
#include <rvos/platform.h>
#include <rvos/pci.h>
#include <rvos/plic.h>
#include <rvos/iommu.h>

/* Fixed board boot order: supplier devices bind before the ECAM consumer. */
int rvos_driver_init(u64 hartid)
{
    if (of_platform_populate())
        return -1;
    if (plic_register_driver(hartid) ||
        platform_bound_count("riscv,plic0") != 1)
        return -2;
    if (iommu_register_platform_driver() ||
        platform_bound_count("riscv,iommu") != 1)
        return -3;
    if (pci_register_ecam_driver() ||
        platform_bound_count("pci-host-ecam-generic") != 1 ||
        !pci_host_scan_complete())
        return -4;
    printk("PCI enumeration PASS devices=%d\n", pci_device_count());
    if (gpu_register_pci_driver() || !gpu_pci_device_count ||
        platform_probe_error_count() || pci_device_probe_error_count())
        return -5;
    return 0;
}

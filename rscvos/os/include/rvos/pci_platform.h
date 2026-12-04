#ifndef RVOS_PCI_PLATFORM_H
#define RVOS_PCI_PLATFORM_H

#define PCI_HOST_WINDOWS 3
#define PCI_HOST_IRQ_ROUTES 16

typedef struct {
    unsigned long bus_base;
    unsigned long cpu_base;
    unsigned long size;
    unsigned int space;
    unsigned int prefetch;
} PciWindow;

typedef struct {
    unsigned int child_address;
    unsigned int pin;
    unsigned int irq;
} PciIrqRoute;

typedef struct {
    unsigned long ecam_base;
    unsigned long ecam_size;
    unsigned int bus_first;
    unsigned int bus_last;
    unsigned int window_count;
    unsigned int irq_count;
    unsigned int irq_mask_address;
    unsigned int irq_mask_pin;
    unsigned int irq_controller;
    unsigned int iommu_phandle;
    unsigned int iommu_rid_base;
    unsigned int iommu_sid_base;
    unsigned int iommu_length;
    unsigned int iommu_map_mask;
    PciWindow windows[PCI_HOST_WINDOWS];
    PciIrqRoute irqs[PCI_HOST_IRQ_ROUTES];
} PciHostConfig;

#endif

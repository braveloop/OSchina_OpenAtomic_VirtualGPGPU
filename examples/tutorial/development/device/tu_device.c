/* Development endpoint: stage work remains explicit and incomplete. */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_ids.h"
#include "qom/object.h"
#include "../../../shared/gpgpu_abi.h"
#if TU_STAGE >= 17
#include "tu_engine_abi.h"
#endif

#ifndef TU_STAGE
#error "TU_STAGE is required"
#endif

#define TYPE_TU_DEVICE "tu-device"

OBJECT_DECLARE_SIMPLE_TYPE(TuDeviceState, TU_DEVICE)

struct TuDeviceState {
    PCIDevice parent_obj;
    /* TODO S01: add control, VRAM and doorbell MemoryRegion objects. */
};

static void tu_device_realize(PCIDevice *pdev, Error **errp)
{
    (void)pdev;
    /* TODO S01: register BAR0/BAR2/BAR4 using the current PCI identity.
     * TODO S02: back BAR2 with sparse 4 GiB RAM and expose limited MMIO.
     * TODO S03: consume 64-byte descriptors, validate physical DMA, and
     * publish fence plus INTx only after actual transfer completion.
     * TODO S04: execute the uploaded RV32 program across one 32-lane warp.
     * TODO U05: group active lanes by PC and retire split paths.
     * TODO U06: maintain per-CTA shared state and warp barrier generations.
     * TODO U26: translate both ends of D2D before touching the VRAM span.
     * TODO U27: admit into a bounded dual-engine window and retire the
     * contiguous global prefix without erasing per-engine timelines; retain
     * the actual window high-water and strict completed trace overlap for
     * each Reset generation without replacing direct BUSY checks.
     * TODO U34: keep each CTA/Warp state across Managed WAITING, publish a
     * generation/seq/context/page/access token, and resume only after a
     * fault-owned leaf invalidate; reset/abort must wake sleepers.
     * TODO U35: provide bounded 4 KiB token-owned H2D DMA outside the
     * command Ring; reject stale, foreign and non-Managed targets. */
    error_setg(errp, "TU TODO S01/S02/S03/S04/U05/U06 device BAR and ring registration");
}

static void tu_device_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *pci = PCI_DEVICE_CLASS(klass);
    DeviceClass *device = DEVICE_CLASS(klass);

    (void)data;
    pci->realize = tu_device_realize;
    pci->vendor_id = GPGPU_VENDOR_ID;
    pci->device_id = GPGPU_DEVICE_ID;
    pci->revision = 1;
    pci->class_id = PCI_CLASS_DISPLAY_3D;
    device->desc = "RVOS staged development endpoint (unfinished)";
}

static const TypeInfo tu_device_type = {
    .name = TYPE_TU_DEVICE,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(TuDeviceState),
    .class_init = tu_device_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void tu_device_register(void)
{
    type_register_static(&tu_device_type);
}

type_init(tu_device_register)

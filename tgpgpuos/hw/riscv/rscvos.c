#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/char/serial-mm.h"
#include "target/riscv/cpu.h"
#include "hw/riscv/riscv_hart.h"
#include "hw/riscv/rscvos.h"
#include "hw/riscv/boot.h"
#include "hw/core/loader.h"
#include "hw/riscv/numa.h"
#include "hw/intc/riscv_aclint.h"
#include "hw/intc/sifive_plic.h"
#include "hw/pci/pci.h"
#include "hw/pci-host/gpex.h"
#include "hw/riscv/iommu.h"
#include "chardev/char.h"
#include "system/system.h"
#include "../../../shared/gpgpu_abi.h"

#define RSCVOS_FLASH_SECTOR_SIZE (256 * KiB)

static GlobalProperty rscvos_compat[] = {
    { TYPE_RISCV_CPU_BASE, "sstc", "false" },
};

static const MemMapEntry memmap[] = {
    [RSCVOS_MROM]  = {        0x0,       0x8000 },
    [RSCVOS_SRAM]  = {     0x8000,       0x8000 },
    [RSCVOS_CLINT] = { 0x02000000,      0x10000 },
    [RSCVOS_PLIC]  = { 0x0c000000,     0x210000 },
    [RSCVOS_UART0] = { 0x10000000,       0x1000 },
    [RSCVOS_UART1] = { 0x10001000,       0x1000 },
    [RSCVOS_UART2] = { 0x10002000,       0x1000 },
    [RSCVOS_RTC]   = { 0x10003000,       0x1000 },
    [RSCVOS_FLASH] = { 0x20000000,    0x2000000 },
    [RSCVOS_PCIE_PIO] = { 0x03000000,     0x10000 },
    [RSCVOS_IOMMU] = { 0x03010000,       0x1000 },
    [RSCVOS_PCIE_ECAM] = { 0x30000000, 0x10000000 },
    [RSCVOS_PCIE_MMIO] = { 0x40000000, 0x40000000 },
    [RSCVOS_DRAM]  = { 0x80000000,   0x40000000 },
    [RSCVOS_PCIE_MMIO_HIGH] = {
        0x400000000ULL, 0x800000000ULL
    },
};

static void create_harts(MachineState *ms)
{
    RscvosState *s = RISCV_RSCVOS_MACHINE(ms);
    int sockets = riscv_socket_count(ms);

    if (sockets > RSCVOS_SOCKETS_MAX) {
        error_report("at most %d sockets are supported",
                     RSCVOS_SOCKETS_MAX);
        exit(EXIT_FAILURE);
    }

    for (int i = 0; i < sockets; i++) {
        g_autofree char *name = g_strdup_printf("soc%d", i);
        int base = riscv_socket_first_hartid(ms, i);
        int count = riscv_socket_hart_count(ms, i);

        if (!riscv_socket_check_hartids(ms, i) || base < 0 || count < 0) {
            error_report("invalid hart topology for socket%d", i);
            exit(EXIT_FAILURE);
        }
        object_initialize_child(OBJECT(ms), name, &s->soc[i],
                                TYPE_RISCV_HART_ARRAY);
        object_property_set_str(OBJECT(&s->soc[i]), "cpu-type",
                                ms->cpu_type, &error_abort);
        object_property_set_int(OBJECT(&s->soc[i]), "hartid-base",
                                base, &error_abort);
        object_property_set_int(OBJECT(&s->soc[i]), "num-harts",
                                count, &error_abort);
        object_property_set_int(OBJECT(&s->soc[i]), "resetvec",
                    memmap[RSCVOS_MROM].base, &error_abort);
        sysbus_realize(SYS_BUS_DEVICE(&s->soc[i]), &error_fatal);
        for (int hart = 0; hart < count; hart++) {
            object_property_add_uint32_ptr(OBJECT(&s->soc[i].harts[hart]),
                "model-clock-hz", &s->model_clock_hz, OBJ_PROP_FLAG_READ);
        }
    }
}

static void create_memory(MachineState *ms)
{
    RscvosState *s = RISCV_RSCVOS_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *dram = g_new0(MemoryRegion, 1);
    MemoryRegion *sram = g_new0(MemoryRegion, 1);
    MemoryRegion *mrom = g_new0(MemoryRegion, 1);
    const uint32_t boot_release_reset = 0;

    memory_region_init_ram(dram, NULL, "rscvos.dram",
                           memmap[RSCVOS_DRAM].size, &error_fatal);
    memory_region_add_subregion(sysmem, memmap[RSCVOS_DRAM].base, dram);
    memory_region_init_ram(sram, NULL, "rscvos.sram",
                           memmap[RSCVOS_SRAM].size, &error_fatal);
    memory_region_add_subregion(sysmem, memmap[RSCVOS_SRAM].base, sram);
    rom_add_blob_fixed("rscvos.boot-release", &boot_release_reset,
                       sizeof(boot_release_reset),
                       memmap[RSCVOS_SRAM].base);
    memory_region_init_rom(mrom, NULL, "rscvos.mrom",
                           memmap[RSCVOS_MROM].size, &error_fatal);
    memory_region_add_subregion(sysmem, memmap[RSCVOS_MROM].base, mrom);

    riscv_setup_rom_reset_vec(ms, &s->soc[0],
                              memmap[RSCVOS_FLASH].base,
                              memmap[RSCVOS_MROM].base,
                              memmap[RSCVOS_MROM].size, 0, 0);
}

static void create_flash(MachineState *ms)
{
    RscvosState *s = RISCV_RSCVOS_MACHINE(ms);
    DeviceState *dev = qdev_new(TYPE_PFLASH_CFI01);
    uint32_t blocks = memmap[RSCVOS_FLASH].size /
                      RSCVOS_FLASH_SECTOR_SIZE;

    qdev_prop_set_uint64(dev, "sector-length",
                        RSCVOS_FLASH_SECTOR_SIZE);
    qdev_prop_set_uint8(dev, "width", 4);
    qdev_prop_set_uint8(dev, "device-width", 2);
    qdev_prop_set_bit(dev, "big-endian", false);
    qdev_prop_set_uint16(dev, "id0", 0x89);
    qdev_prop_set_uint16(dev, "id1", 0x18);
    qdev_prop_set_uint16(dev, "id2", 0);
    qdev_prop_set_uint16(dev, "id3", 0);
    qdev_prop_set_string(dev, "name", "rscvos.flash0");
    qdev_prop_set_uint32(dev, "num-blocks", blocks);

    object_property_add_child(OBJECT(s), "rscvos.flash0", OBJECT(dev));
    object_property_add_alias(OBJECT(s), "pflash0", OBJECT(dev), "drive");
    s->flash = PFLASH_CFI01(dev);
    pflash_cfi01_legacy_drive(s->flash, drive_get(IF_PFLASH, 0, 0));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(get_system_memory(),
        memmap[RSCVOS_FLASH].base,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0));
}

static void create_interrupts(MachineState *ms)
{
    RscvosState *s = RISCV_RSCVOS_MACHINE(ms);

    for (int i = 0; i < riscv_socket_count(ms); i++) {
        int base_hart = riscv_socket_first_hartid(ms, i);
        int harts = riscv_socket_hart_count(ms, i);
        hwaddr clint = memmap[RSCVOS_CLINT].base +
                       i * memmap[RSCVOS_CLINT].size;
        g_autofree char *config = riscv_plic_hart_config_string(harts);

        s->plic[i] = sifive_plic_create(
            memmap[RSCVOS_PLIC].base + i * memmap[RSCVOS_PLIC].size,
            config, harts, base_hart,
            RSCVOS_PLIC_NUM_SOURCES, RSCVOS_PLIC_NUM_PRIORITIES,
            RSCVOS_PLIC_PRIORITY_BASE, RSCVOS_PLIC_PENDING_BASE,
            RSCVOS_PLIC_ENABLE_BASE, RSCVOS_PLIC_ENABLE_STRIDE,
            RSCVOS_PLIC_CONTEXT_BASE, RSCVOS_PLIC_CONTEXT_STRIDE,
            memmap[RSCVOS_PLIC].size);
        riscv_aclint_swi_create(clint, base_hart, harts, false);
        riscv_aclint_mtimer_create(clint + RISCV_ACLINT_SWI_SIZE,
            RISCV_ACLINT_DEFAULT_MTIMER_SIZE, base_hart, harts,
            RISCV_ACLINT_DEFAULT_MTIMECMP, RISCV_ACLINT_DEFAULT_MTIME,
            RISCV_ACLINT_DEFAULT_TIMEBASE_FREQ, true);
    }
}

static void create_devices(MachineState *ms)
{
    RscvosState *s = RISCV_RSCVOS_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();

    serial_mm_init(sysmem, memmap[RSCVOS_UART0].base, 0,
        qdev_get_gpio_in(s->plic[0], RSCVOS_UART0_IRQ), 399193,
        serial_hd(0), DEVICE_LITTLE_ENDIAN);
    serial_mm_init(sysmem, memmap[RSCVOS_UART1].base, 0,
        qdev_get_gpio_in(s->plic[0], RSCVOS_UART1_IRQ), 399193,
        serial_hd(1), DEVICE_LITTLE_ENDIAN);
    serial_mm_init(sysmem, memmap[RSCVOS_UART2].base, 0,
        qdev_get_gpio_in(s->plic[0], RSCVOS_UART2_IRQ), 399193,
        serial_hd(2), DEVICE_LITTLE_ENDIAN);
    sysbus_create_simple("goldfish_rtc", memmap[RSCVOS_RTC].base,
        qdev_get_gpio_in(s->plic[0], RSCVOS_RTC_IRQ));
}

static void create_pcie(MachineState *ms)
{
    RscvosState *s = RISCV_RSCVOS_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *ecam_alias = g_new0(MemoryRegion, 1);
    MemoryRegion *mmio_alias = g_new0(MemoryRegion, 1);
    MemoryRegion *high_alias = g_new0(MemoryRegion, 1);
    DeviceState *dev = qdev_new(TYPE_GPEX_HOST);
    MemoryRegion *ecam_reg;
    MemoryRegion *mmio_reg;

    object_property_set_uint(OBJECT(dev), PCI_HOST_ECAM_BASE,
        memmap[RSCVOS_PCIE_ECAM].base, &error_abort);
    object_property_set_int(OBJECT(dev), PCI_HOST_ECAM_SIZE,
        memmap[RSCVOS_PCIE_ECAM].size, &error_abort);
    object_property_set_uint(OBJECT(dev), PCI_HOST_BELOW_4G_MMIO_BASE,
        memmap[RSCVOS_PCIE_MMIO].base, &error_abort);
    object_property_set_int(OBJECT(dev), PCI_HOST_BELOW_4G_MMIO_SIZE,
        memmap[RSCVOS_PCIE_MMIO].size, &error_abort);
    object_property_set_uint(OBJECT(dev), PCI_HOST_ABOVE_4G_MMIO_BASE,
        memmap[RSCVOS_PCIE_MMIO_HIGH].base, &error_abort);
    object_property_set_int(OBJECT(dev), PCI_HOST_ABOVE_4G_MMIO_SIZE,
        memmap[RSCVOS_PCIE_MMIO_HIGH].size, &error_abort);
    object_property_set_uint(OBJECT(dev), PCI_HOST_PIO_BASE,
        memmap[RSCVOS_PCIE_PIO].base, &error_abort);
    object_property_set_int(OBJECT(dev), PCI_HOST_PIO_SIZE,
        memmap[RSCVOS_PCIE_PIO].size, &error_abort);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    ecam_reg = sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0);
    memory_region_init_alias(ecam_alias, OBJECT(dev), "pcie-ecam",
        ecam_reg, 0, memmap[RSCVOS_PCIE_ECAM].size);
    memory_region_add_subregion(sysmem,
        memmap[RSCVOS_PCIE_ECAM].base, ecam_alias);

    mmio_reg = sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 1);
    memory_region_init_alias(mmio_alias, OBJECT(dev), "pcie-mmio",
        mmio_reg, memmap[RSCVOS_PCIE_MMIO].base,
        memmap[RSCVOS_PCIE_MMIO].size);
    memory_region_add_subregion(sysmem,
        memmap[RSCVOS_PCIE_MMIO].base, mmio_alias);

    memory_region_init_alias(high_alias, OBJECT(dev), "pcie-mmio-high",
        mmio_reg, memmap[RSCVOS_PCIE_MMIO_HIGH].base,
        memmap[RSCVOS_PCIE_MMIO_HIGH].size);
    memory_region_add_subregion(sysmem,
        memmap[RSCVOS_PCIE_MMIO_HIGH].base, high_alias);

    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 2,
                    memmap[RSCVOS_PCIE_PIO].base);

    for (int i = 0; i < RSCVOS_PCIE_IRQ_COUNT; i++) {
        qemu_irq irq = qdev_get_gpio_in(s->plic[0],
                                       RSCVOS_PCIE_IRQ + i);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), i, irq);
        gpex_set_irq_num(GPEX_HOST(dev), i, RSCVOS_PCIE_IRQ + i);
    }

    GPEX_HOST(dev)->gpex_cfg.bus = PCI_HOST_BRIDGE(dev)->bus;
    s->pcie = dev;
}

static void rscvos_init(MachineState *ms)
{
    RscvosState *s = RISCV_RSCVOS_MACHINE(ms);
    s->model_clock_locked = true;
    create_harts(ms);
    create_memory(ms);
    create_flash(ms);
    create_interrupts(ms);
    create_devices(ms);
    create_pcie(ms);
    if (s->iommu) {
        DeviceState *dev = qdev_new(TYPE_RISCV_IOMMU_SYS);

        qdev_prop_set_uint64(dev, "addr", memmap[RSCVOS_IOMMU].base);
        qdev_prop_set_uint32(dev, "base-irq", RSCVOS_IOMMU_IRQ);
        object_property_set_link(OBJECT(dev), "irqchip", OBJECT(s->plic[0]),
                                 &error_fatal);
        qdev_prop_set_bit(dev, "ats", false);
        qdev_prop_set_bit(dev, "intremap", false);
        qdev_prop_set_bit(dev, "s-stage", true);
        qdev_prop_set_bit(dev, "g-stage", false);
        qdev_prop_set_bit(dev, "off", true);
        qdev_prop_set_uint32(dev, "pas-bits", 34);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    }
}

static bool rscvos_get_iommu(Object *obj, Error **errp)
{
    return RISCV_RSCVOS_MACHINE(obj)->iommu;
}

static void rscvos_set_iommu(Object *obj, bool value, Error **errp)
{
    RISCV_RSCVOS_MACHINE(obj)->iommu = value;
}

static void rscvos_get_model_clock_hz(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    uint64_t value = RISCV_RSCVOS_MACHINE(obj)->model_clock_hz;

    visit_type_uint64(v, name, &value, errp);
}

static void rscvos_set_model_clock_hz(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    RscvosState *s = RISCV_RSCVOS_MACHINE(obj);
    uint64_t value;

    if (!visit_type_uint64(v, name, &value, errp)) {
        return;
    }

    if (s->model_clock_locked) {
        error_setg(errp, "rscvos: model-clock-hz is immutable after init");
    } else if (value == 0 || value > UINT32_MAX) {
        error_setg(errp, "rscvos: model-clock-hz must be in [1, 4294967295]");
    } else {
        s->model_clock_hz = value;
    }
}

static void rscvos_instance_init(Object *obj)
{
    RISCV_RSCVOS_MACHINE(obj)->model_clock_hz = GPGPU_MODEL_CLOCK_HZ_DEFAULT;
}

static void rscvos_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    object_class_property_add_bool(oc, "iommu", rscvos_get_iommu,
                                   rscvos_set_iommu);
    object_class_property_add(oc, "model-clock-hz", "uint64",
                              rscvos_get_model_clock_hz,
                              rscvos_set_model_clock_hz, NULL, NULL);

    mc->desc = "RISC-V RSCVOS board";
    mc->init = rscvos_init;
    mc->max_cpus = RSCVOS_CPUS_MAX;
    mc->default_cpu_type = TYPE_RISCV_CPU_BASE;
    mc->pci_allow_0_address = true;
    mc->possible_cpu_arch_ids = riscv_numa_possible_cpu_arch_ids;
    mc->cpu_index_to_instance_props = riscv_numa_cpu_index_to_props;
    mc->get_default_cpu_node_id = riscv_numa_get_default_cpu_node_id;
    mc->numa_mem_supported = true;
    compat_props_add(mc->compat_props, rscvos_compat,
                     G_N_ELEMENTS(rscvos_compat));
}

static const TypeInfo rscvos_type = {
    .name = TYPE_RISCV_RSCVOS_MACHINE,
    .parent = TYPE_MACHINE,
    .class_init = rscvos_class_init,
    .instance_init = rscvos_instance_init,
    .instance_size = sizeof(RscvosState),
};

static void rscvos_register_types(void)
{
    type_register_static(&rscvos_type);
}

type_init(rscvos_register_types)

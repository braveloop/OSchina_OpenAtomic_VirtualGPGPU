#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/char/serial-mm.h"
#include "target/riscv/cpu.h"
#include "hw/riscv/riscv_hart.h"
#include "hw/riscv/quard_star.h"
#include "hw/riscv/boot.h"
#include "hw/core/loader.h"
#include "hw/riscv/numa.h"
#include "hw/intc/riscv_aclint.h"
#include "hw/intc/sifive_plic.h"
#include "hw/pci/pci.h"
#include "hw/pci-host/gpex.h"
#include "chardev/char.h"
#include "system/system.h"

#define QUARD_STAR_FLASH_SECTOR_SIZE (256 * KiB)

static GlobalProperty quard_star_compat[] = {
    { TYPE_RISCV_CPU_BASE, "sstc", "false" },
};

static const MemMapEntry memmap[] = {
    [QUARD_STAR_MROM]  = {        0x0,       0x8000 },
    [QUARD_STAR_SRAM]  = {     0x8000,       0x8000 },
    [QUARD_STAR_CLINT] = { 0x02000000,      0x10000 },
    [QUARD_STAR_PLIC]  = { 0x0c000000,     0x210000 },
    [QUARD_STAR_UART0] = { 0x10000000,       0x1000 },
    [QUARD_STAR_UART1] = { 0x10001000,       0x1000 },
    [QUARD_STAR_UART2] = { 0x10002000,       0x1000 },
    [QUARD_STAR_RTC]   = { 0x10003000,       0x1000 },
    [QUARD_STAR_FLASH] = { 0x20000000,    0x2000000 },
    [QUARD_STAR_PCIE_PIO] = { 0x03000000,     0x10000 },
    [QUARD_STAR_PCIE_ECAM] = { 0x30000000, 0x10000000 },
    [QUARD_STAR_PCIE_MMIO] = { 0x40000000, 0x40000000 },
    [QUARD_STAR_DRAM]  = { 0x80000000,   0x40000000 },
    [QUARD_STAR_PCIE_MMIO_HIGH] = {
        0x400000000ULL, 0x400000000ULL
    },
};

static void create_harts(MachineState *ms)
{
    QuardStarState *s = RISCV_QUARD_STAR_MACHINE(ms);
    int sockets = riscv_socket_count(ms);

    if (sockets > QUARD_STAR_SOCKETS_MAX) {
        error_report("at most %d sockets are supported",
                     QUARD_STAR_SOCKETS_MAX);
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
                    memmap[QUARD_STAR_MROM].base, &error_abort);
        sysbus_realize(SYS_BUS_DEVICE(&s->soc[i]), &error_fatal);
    }
}

static void create_memory(MachineState *ms)
{
    QuardStarState *s = RISCV_QUARD_STAR_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *dram = g_new0(MemoryRegion, 1);
    MemoryRegion *sram = g_new0(MemoryRegion, 1);
    MemoryRegion *mrom = g_new0(MemoryRegion, 1);
    const uint32_t boot_release_reset = 0;

    memory_region_init_ram(dram, NULL, "quard-star.dram",
                           memmap[QUARD_STAR_DRAM].size, &error_fatal);
    memory_region_add_subregion(sysmem, memmap[QUARD_STAR_DRAM].base, dram);
    memory_region_init_ram(sram, NULL, "quard-star.sram",
                           memmap[QUARD_STAR_SRAM].size, &error_fatal);
    memory_region_add_subregion(sysmem, memmap[QUARD_STAR_SRAM].base, sram);
    rom_add_blob_fixed("quard-star.boot-release", &boot_release_reset,
                       sizeof(boot_release_reset),
                       memmap[QUARD_STAR_SRAM].base);
    memory_region_init_rom(mrom, NULL, "quard-star.mrom",
                           memmap[QUARD_STAR_MROM].size, &error_fatal);
    memory_region_add_subregion(sysmem, memmap[QUARD_STAR_MROM].base, mrom);

    riscv_setup_rom_reset_vec(ms, &s->soc[0],
                              memmap[QUARD_STAR_FLASH].base,
                              memmap[QUARD_STAR_MROM].base,
                              memmap[QUARD_STAR_MROM].size, 0, 0);
}

static void create_flash(MachineState *ms)
{
    QuardStarState *s = RISCV_QUARD_STAR_MACHINE(ms);
    DeviceState *dev = qdev_new(TYPE_PFLASH_CFI01);
    uint32_t blocks = memmap[QUARD_STAR_FLASH].size /
                      QUARD_STAR_FLASH_SECTOR_SIZE;

    qdev_prop_set_uint64(dev, "sector-length",
                        QUARD_STAR_FLASH_SECTOR_SIZE);
    qdev_prop_set_uint8(dev, "width", 4);
    qdev_prop_set_uint8(dev, "device-width", 2);
    qdev_prop_set_bit(dev, "big-endian", false);
    qdev_prop_set_uint16(dev, "id0", 0x89);
    qdev_prop_set_uint16(dev, "id1", 0x18);
    qdev_prop_set_uint16(dev, "id2", 0);
    qdev_prop_set_uint16(dev, "id3", 0);
    qdev_prop_set_string(dev, "name", "quard-star.flash0");
    qdev_prop_set_uint32(dev, "num-blocks", blocks);

    object_property_add_child(OBJECT(s), "quard-star.flash0", OBJECT(dev));
    object_property_add_alias(OBJECT(s), "pflash0", OBJECT(dev), "drive");
    s->flash = PFLASH_CFI01(dev);
    pflash_cfi01_legacy_drive(s->flash, drive_get(IF_PFLASH, 0, 0));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(get_system_memory(),
        memmap[QUARD_STAR_FLASH].base,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0));
}

static void create_interrupts(MachineState *ms)
{
    QuardStarState *s = RISCV_QUARD_STAR_MACHINE(ms);

    for (int i = 0; i < riscv_socket_count(ms); i++) {
        int base_hart = riscv_socket_first_hartid(ms, i);
        int harts = riscv_socket_hart_count(ms, i);
        hwaddr clint = memmap[QUARD_STAR_CLINT].base +
                       i * memmap[QUARD_STAR_CLINT].size;
        g_autofree char *config = riscv_plic_hart_config_string(harts);

        s->plic[i] = sifive_plic_create(
            memmap[QUARD_STAR_PLIC].base + i * memmap[QUARD_STAR_PLIC].size,
            config, harts, base_hart,
            QUARD_STAR_PLIC_NUM_SOURCES, QUARD_STAR_PLIC_NUM_PRIORITIES,
            QUARD_STAR_PLIC_PRIORITY_BASE, QUARD_STAR_PLIC_PENDING_BASE,
            QUARD_STAR_PLIC_ENABLE_BASE, QUARD_STAR_PLIC_ENABLE_STRIDE,
            QUARD_STAR_PLIC_CONTEXT_BASE, QUARD_STAR_PLIC_CONTEXT_STRIDE,
            memmap[QUARD_STAR_PLIC].size);
        riscv_aclint_swi_create(clint, base_hart, harts, false);
        riscv_aclint_mtimer_create(clint + RISCV_ACLINT_SWI_SIZE,
            RISCV_ACLINT_DEFAULT_MTIMER_SIZE, base_hart, harts,
            RISCV_ACLINT_DEFAULT_MTIMECMP, RISCV_ACLINT_DEFAULT_MTIME,
            RISCV_ACLINT_DEFAULT_TIMEBASE_FREQ, true);
    }
}

static void create_devices(MachineState *ms)
{
    QuardStarState *s = RISCV_QUARD_STAR_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();

    serial_mm_init(sysmem, memmap[QUARD_STAR_UART0].base, 0,
        qdev_get_gpio_in(s->plic[0], QUARD_STAR_UART0_IRQ), 399193,
        serial_hd(0), DEVICE_LITTLE_ENDIAN);
    serial_mm_init(sysmem, memmap[QUARD_STAR_UART1].base, 0,
        qdev_get_gpio_in(s->plic[0], QUARD_STAR_UART1_IRQ), 399193,
        serial_hd(1), DEVICE_LITTLE_ENDIAN);
    serial_mm_init(sysmem, memmap[QUARD_STAR_UART2].base, 0,
        qdev_get_gpio_in(s->plic[0], QUARD_STAR_UART2_IRQ), 399193,
        serial_hd(2), DEVICE_LITTLE_ENDIAN);
    sysbus_create_simple("goldfish_rtc", memmap[QUARD_STAR_RTC].base,
        qdev_get_gpio_in(s->plic[0], QUARD_STAR_RTC_IRQ));
}

static void create_pcie(MachineState *ms)
{
    QuardStarState *s = RISCV_QUARD_STAR_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *ecam_alias = g_new0(MemoryRegion, 1);
    MemoryRegion *mmio_alias = g_new0(MemoryRegion, 1);
    MemoryRegion *high_alias = g_new0(MemoryRegion, 1);
    DeviceState *dev = qdev_new(TYPE_GPEX_HOST);
    MemoryRegion *ecam_reg;
    MemoryRegion *mmio_reg;

    object_property_set_uint(OBJECT(dev), PCI_HOST_ECAM_BASE,
        memmap[QUARD_STAR_PCIE_ECAM].base, &error_abort);
    object_property_set_int(OBJECT(dev), PCI_HOST_ECAM_SIZE,
        memmap[QUARD_STAR_PCIE_ECAM].size, &error_abort);
    object_property_set_uint(OBJECT(dev), PCI_HOST_BELOW_4G_MMIO_BASE,
        memmap[QUARD_STAR_PCIE_MMIO].base, &error_abort);
    object_property_set_int(OBJECT(dev), PCI_HOST_BELOW_4G_MMIO_SIZE,
        memmap[QUARD_STAR_PCIE_MMIO].size, &error_abort);
    object_property_set_uint(OBJECT(dev), PCI_HOST_ABOVE_4G_MMIO_BASE,
        memmap[QUARD_STAR_PCIE_MMIO_HIGH].base, &error_abort);
    object_property_set_int(OBJECT(dev), PCI_HOST_ABOVE_4G_MMIO_SIZE,
        memmap[QUARD_STAR_PCIE_MMIO_HIGH].size, &error_abort);
    object_property_set_uint(OBJECT(dev), PCI_HOST_PIO_BASE,
        memmap[QUARD_STAR_PCIE_PIO].base, &error_abort);
    object_property_set_int(OBJECT(dev), PCI_HOST_PIO_SIZE,
        memmap[QUARD_STAR_PCIE_PIO].size, &error_abort);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    ecam_reg = sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0);
    memory_region_init_alias(ecam_alias, OBJECT(dev), "pcie-ecam",
        ecam_reg, 0, memmap[QUARD_STAR_PCIE_ECAM].size);
    memory_region_add_subregion(sysmem,
        memmap[QUARD_STAR_PCIE_ECAM].base, ecam_alias);

    mmio_reg = sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 1);
    memory_region_init_alias(mmio_alias, OBJECT(dev), "pcie-mmio",
        mmio_reg, memmap[QUARD_STAR_PCIE_MMIO].base,
        memmap[QUARD_STAR_PCIE_MMIO].size);
    memory_region_add_subregion(sysmem,
        memmap[QUARD_STAR_PCIE_MMIO].base, mmio_alias);

    memory_region_init_alias(high_alias, OBJECT(dev), "pcie-mmio-high",
        mmio_reg, memmap[QUARD_STAR_PCIE_MMIO_HIGH].base,
        memmap[QUARD_STAR_PCIE_MMIO_HIGH].size);
    memory_region_add_subregion(sysmem,
        memmap[QUARD_STAR_PCIE_MMIO_HIGH].base, high_alias);

    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 2,
                    memmap[QUARD_STAR_PCIE_PIO].base);

    for (int i = 0; i < QUARD_STAR_PCIE_IRQ_COUNT; i++) {
        qemu_irq irq = qdev_get_gpio_in(s->plic[0],
                                       QUARD_STAR_PCIE_IRQ + i);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), i, irq);
        gpex_set_irq_num(GPEX_HOST(dev), i, QUARD_STAR_PCIE_IRQ + i);
    }

    GPEX_HOST(dev)->gpex_cfg.bus = PCI_HOST_BRIDGE(dev)->bus;
    s->pcie = dev;
}

static void quard_star_init(MachineState *ms)
{
    create_harts(ms);
    create_memory(ms);
    create_flash(ms);
    create_interrupts(ms);
    create_devices(ms);
    create_pcie(ms);
}

static void quard_star_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "RISC-V Quard Star board";
    mc->init = quard_star_init;
    mc->max_cpus = QUARD_STAR_CPUS_MAX;
    mc->default_cpu_type = TYPE_RISCV_CPU_BASE;
    mc->pci_allow_0_address = true;
    mc->possible_cpu_arch_ids = riscv_numa_possible_cpu_arch_ids;
    mc->cpu_index_to_instance_props = riscv_numa_cpu_index_to_props;
    mc->get_default_cpu_node_id = riscv_numa_get_default_cpu_node_id;
    mc->numa_mem_supported = true;
    compat_props_add(mc->compat_props, quard_star_compat,
                     G_N_ELEMENTS(quard_star_compat));
}

static const TypeInfo quard_star_type = {
    .name = TYPE_RISCV_QUARD_STAR_MACHINE,
    .parent = TYPE_MACHINE,
    .class_init = quard_star_class_init,
    .instance_size = sizeof(QuardStarState),
};

static void quard_star_register_types(void)
{
    type_register_static(&quard_star_type);
}

type_init(quard_star_register_types)

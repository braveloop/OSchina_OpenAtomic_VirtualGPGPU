#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qapi/error.h"
#include "hw/boards.h"
#include "hw/loader.h"
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "hw/char/serial.h"
#include "target/riscv/cpu.h"

#include "hw/riscv/riscv_hart.h"
#include "hw/riscv/rscvos.h"
#include "hw/riscv/boot.h"
#include "hw/riscv/numa.h"
#include "hw/intc/riscv_aclint.h"
#include "hw/intc/riscv_aplic.h"
#include "hw/intc/riscv_imsic.h"
#include "hw/platform-bus.h"
#include "hw/intc/sifive_plic.h"
#include "hw/misc/sifive_test.h"

#include "chardev/char.h"
#include "sysemu/device_tree.h"
#include "sysemu/sysemu.h"
#include "sysemu/kvm.h"
#include "sysemu/tpm.h"
#include "hw/pci/pci.h"
#include "hw/pci-host/gpex.h"
#include "hw/display/ramfb.h"
#include "hw/acpi/aml-build.h"
#include "qapi/qapi-visit-common.h"

static GlobalProperty rscvos_compat[] = {
    { TYPE_RISCV_CPU_BASE, "sstc", "false" },
};


static const MemMapEntry rscvos_memmap[] = {
    [RSCVOS_MROM]  = {        0x0,        0x8000 },
    [RSCVOS_SRAM]  = {     0x8000,        0x8000 },
    [RSCVOS_CLINT] = { 0x02000000,       0x10000 },
    [RSCVOS_PLIC]  = { 0x0c000000,      0x210000 },
    [RSCVOS_UART0] = { 0x10000000,         0x1000 },
    [RSCVOS_UART1] = { 0x10001000,         0x1000 },
    [RSCVOS_UART2] = { 0x10002000,         0x1000 },
    [RSCVOS_RTC]   = { 0x10003000,        0x1000 },
    [RSCVOS_FLASH] = { 0x20000000,    0x2000000 },
    [RSCVOS_DRAM]  = { 0x80000000,    0x40000000 },
};

/*创建CPU */
static void rscvos_cpu_create(MachineState *machine)
{
    int i, base_hartid, hart_count;
    char *soc_name;
    RscvosState *s = RISCV_RSCVOS_MACHINE(machine);

    if (RSCVOS_SOCKETS_MAX < riscv_socket_count(machine)) {
        error_report("number of sockets/nodes should be less than %d",
            RSCVOS_SOCKETS_MAX);
        exit(1);
    }

    for (i = 0; i < riscv_socket_count(machine); i++) {
        if (!riscv_socket_check_hartids(machine, i)) {
            error_report("discontinuous hartids in socket%d", i);
            exit(1);
        }

        base_hartid = riscv_socket_first_hartid(machine, i);
        if (base_hartid < 0) {
            error_report("can't find hartid base for socket%d", i);
            exit(1);
        }

        hart_count = riscv_socket_hart_count(machine, i);
        if (hart_count < 0) {
            error_report("can't find hart count for socket%d", i);
            exit(1);
        }

        soc_name = g_strdup_printf("soc%d", i);
        object_initialize_child(OBJECT(machine), soc_name, &s->soc[i],
                                TYPE_RISCV_HART_ARRAY);
        g_free(soc_name);
        object_property_set_str(OBJECT(&s->soc[i]), "cpu-type",
                                machine->cpu_type, &error_abort);
        object_property_set_int(OBJECT(&s->soc[i]), "hartid-base",
                                base_hartid, &error_abort);
        object_property_set_int(OBJECT(&s->soc[i]), "num-harts",
                                hart_count, &error_abort);
        object_property_set_int(OBJECT(&s->soc[i]), "resetvec",
                                rscvos_memmap[RSCVOS_MROM].base,
                                &error_abort);
        sysbus_realize(SYS_BUS_DEVICE(&s->soc[i]), &error_abort);
    }
}
/* 创建flash并映射 */
static void rscvos_flash_create(MachineState *machine)
{
    #define RSCVOS_FLASH_SECTOR_SIZE (256 * KiB)  //0x40000
    RscvosState *s = RISCV_RSCVOS_MACHINE(machine);
    MemoryRegion *system_memory = get_system_memory();
    DeviceState *dev = qdev_new(TYPE_PFLASH_CFI01);

    qdev_prop_set_uint64(dev, "sector-length", RSCVOS_FLASH_SECTOR_SIZE);
    qdev_prop_set_uint8(dev, "width", 4);
    qdev_prop_set_uint8(dev, "device-width", 2);
    qdev_prop_set_bit(dev, "big-endian", false);
    qdev_prop_set_uint16(dev, "id0", 0x89);
    qdev_prop_set_uint16(dev, "id1", 0x18);
    qdev_prop_set_uint16(dev, "id2", 0x00);
    qdev_prop_set_uint16(dev, "id3", 0x00);
    qdev_prop_set_string(dev, "name","rscvos.flash0");

    object_property_add_child(OBJECT(s), "rscvos.flash0", OBJECT(dev));
    object_property_add_alias(OBJECT(s), "pflash0",
                              OBJECT(dev), "drive");

    s->flash = PFLASH_CFI01(dev);
    pflash_cfi01_legacy_drive(s->flash,drive_get(IF_PFLASH, 0, 0));

    hwaddr flashsize = rscvos_memmap[RSCVOS_FLASH].size;
    hwaddr flashbase = rscvos_memmap[RSCVOS_FLASH].base;

    assert(QEMU_IS_ALIGNED(flashsize, RSCVOS_FLASH_SECTOR_SIZE));
    assert(flashsize / RSCVOS_FLASH_SECTOR_SIZE <= UINT32_MAX);
    qdev_prop_set_uint32(dev, "num-blocks", flashsize / RSCVOS_FLASH_SECTOR_SIZE);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    memory_region_add_subregion(system_memory, flashbase,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(dev),
                                                       0));
}

/* 创建内存 */
static void rscvos_memory_create(MachineState *machine)
{
    RscvosState *s = RISCV_RSCVOS_MACHINE(machine);
    MemoryRegion *system_memory = get_system_memory();
    //分配三片存储空间 dram sram mrom
    MemoryRegion *dram_mem = g_new(MemoryRegion, 1);  //DRAM
    MemoryRegion *sram_mem = g_new(MemoryRegion, 1);  //SRAM
    MemoryRegion *mask_rom = g_new(MemoryRegion, 1);  //MROM  


    memory_region_init_ram(dram_mem, NULL, "riscv_rscvos_board.dram",
                           rscvos_memmap[RSCVOS_DRAM].size, &error_fatal);
    memory_region_add_subregion(system_memory, 
                                rscvos_memmap[RSCVOS_DRAM].base, dram_mem);

    memory_region_init_ram(sram_mem, NULL, "riscv_rscvos_board.sram",
                           rscvos_memmap[RSCVOS_SRAM].size, &error_fatal);
    memory_region_add_subregion(system_memory, 
                                rscvos_memmap[RSCVOS_SRAM].base, sram_mem);

    memory_region_init_rom(mask_rom, NULL, "riscv_rscvos_board.mrom",
                           rscvos_memmap[RSCVOS_MROM].size, &error_fatal);
    memory_region_add_subregion(system_memory, 
                                rscvos_memmap[RSCVOS_MROM].base, mask_rom);
    /* 从0号cpu开始加载复位程序，随后跳转到 flash位置开始执行*/
    riscv_setup_rom_reset_vec(machine, &s->soc[0], 
                              rscvos_memmap[RSCVOS_FLASH].base,
                              rscvos_memmap[RSCVOS_MROM].base,
                              rscvos_memmap[RSCVOS_MROM].size,
                              0x0, 0x0);
}

/* 创建plic */
static void rscvos_plic_create(MachineState *machine)
{
    int socket_count = riscv_socket_count(machine);
    RscvosState *s = RISCV_RSCVOS_MACHINE(machine);
    int i,hart_count,base_hartid;
    for ( i = 0; i < socket_count; i++) {
    
        hart_count = riscv_socket_hart_count(machine, i);
        base_hartid = riscv_socket_first_hartid(machine, i);
        char *plic_hart_config;
        /* Per-socket PLIC hart topology configuration string */
        plic_hart_config = riscv_plic_hart_config_string(hart_count);
        
        s->plic[i] = sifive_plic_create(
            rscvos_memmap[RSCVOS_PLIC].base + i *rscvos_memmap[RSCVOS_PLIC].size ,
            plic_hart_config, hart_count , base_hartid,
            RSCVOS_PLIC_NUM_SOURCES,
            RSCVOS_PLIC_NUM_PRIORITIES,
            RSCVOS_PLIC_PRIORITY_BASE,
            RSCVOS_PLIC_PENDING_BASE,
            RSCVOS_PLIC_ENABLE_BASE,
            RSCVOS_PLIC_ENABLE_STRIDE,
            RSCVOS_PLIC_CONTEXT_BASE,
            RSCVOS_PLIC_CONTEXT_STRIDE,
            rscvos_memmap[RSCVOS_PLIC].size);
        g_free(plic_hart_config);
    }
}



/*  创建 aclint */
static void rscvos_aclint_create(MachineState *machine)
{
    int i , hart_count,base_hartid;
    int socket_count = riscv_socket_count(machine);
    //每个CPU都需要创建 aclint
    for ( i = 0; i < socket_count; i++) {

        base_hartid = riscv_socket_first_hartid(machine, i);
        hart_count = riscv_socket_hart_count(machine, i);

        riscv_aclint_swi_create(
        rscvos_memmap[RSCVOS_CLINT].base + i *rscvos_memmap[RSCVOS_CLINT].size,
        base_hartid, hart_count, false);
        riscv_aclint_mtimer_create(rscvos_memmap[RSCVOS_CLINT].base +
             + i *rscvos_memmap[RSCVOS_CLINT].size+ RISCV_ACLINT_SWI_SIZE,
            RISCV_ACLINT_DEFAULT_MTIMER_SIZE, base_hartid, hart_count,
            RISCV_ACLINT_DEFAULT_MTIMECMP, RISCV_ACLINT_DEFAULT_MTIME,
            RISCV_ACLINT_DEFAULT_TIMEBASE_FREQ, true);
    }
}
 /* 创建3个 uart */
static void rscvos_serial_create(MachineState *machine)
{
    MemoryRegion *system_memory = get_system_memory();
    RscvosState *s = RISCV_RSCVOS_MACHINE(machine);
    
    serial_mm_init(system_memory, rscvos_memmap[RSCVOS_UART0].base,
        0, qdev_get_gpio_in(DEVICE(s->plic[0]), RSCVOS_UART0_IRQ), 399193,
        serial_hd(0), DEVICE_LITTLE_ENDIAN);
    serial_mm_init(system_memory, rscvos_memmap[RSCVOS_UART1].base,
        0, qdev_get_gpio_in(DEVICE(s->plic[0]), RSCVOS_UART1_IRQ), 399193,
        serial_hd(1), DEVICE_LITTLE_ENDIAN);
    serial_mm_init(system_memory, rscvos_memmap[RSCVOS_UART2].base,
        0, qdev_get_gpio_in(DEVICE(s->plic[0]), RSCVOS_UART2_IRQ), 399193,
        serial_hd(2), DEVICE_LITTLE_ENDIAN);
 } 



/* 创建 RTC */
static void rscvos_rtc_create(MachineState *machine)
{    
    RscvosState *s = RISCV_RSCVOS_MACHINE(machine);
    sysbus_create_simple("goldfish_rtc", rscvos_memmap[RSCVOS_RTC].base,
        qdev_get_gpio_in(DEVICE(s->plic[0]), RSCVOS_RTC_IRQ));
}

/* rscvos 初始化各种硬件 */
static void rscvos_machine_init(MachineState *machine)
{
    //创建CPU
    rscvos_cpu_create(machine);
   // 创建主存
    rscvos_memory_create(machine);
    //创建flash
    rscvos_flash_create(machine);
    //创建PLIC
    rscvos_plic_create(machine);
    //创建RISCV_ACLINT
    rscvos_aclint_create(machine);
    // 创建串口设备
    rscvos_serial_create(machine);
    // 创建 RTC
    rscvos_rtc_create(machine);
}

static void rscvos_machine_instance_init(Object *obj)
{

}

/* 注册 rscvos */
static void rscvos_machine_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "RISC-V RSCVOS board";
    mc->init = rscvos_machine_init;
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

static const TypeInfo rscvos_machine_typeinfo = {
    .name       = MACHINE_TYPE_NAME("rscvos"),
    .parent     = TYPE_MACHINE,
    .class_init = rscvos_machine_class_init,
    .instance_init = rscvos_machine_instance_init,
    .instance_size = sizeof(RscvosState),
    .interfaces = (InterfaceInfo[]) {
         { TYPE_HOTPLUG_HANDLER },
         { }
    },
};

static void rscvos_machine_init_register_types(void)
{
    type_register_static(&rscvos_machine_typeinfo);
}

type_init(rscvos_machine_init_register_types)

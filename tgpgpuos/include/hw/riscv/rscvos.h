#ifndef HW_RISCV_RSCVOS_H_
#define HW_RISCV_RSCVOS_H_

#include "hw/core/boards.h"
#include "hw/riscv/riscv_hart.h"
#include "hw/core/sysbus.h"
#include "hw/block/flash.h"

#define RSCVOS_CPUS_MAX 8
#define RSCVOS_SOCKETS_MAX 8

#define TYPE_RISCV_RSCVOS_MACHINE MACHINE_TYPE_NAME("rscvos")
typedef struct RscvosState RscvosState;
DECLARE_INSTANCE_CHECKER(RscvosState, RISCV_RSCVOS_MACHINE,
                         TYPE_RISCV_RSCVOS_MACHINE)

struct RscvosState {
    MachineState parent;
    RISCVHartArrayState soc[RSCVOS_SOCKETS_MAX];
    PFlashCFI01 *flash;
    DeviceState *plic[RSCVOS_SOCKETS_MAX];
    DeviceState *pcie;
    bool iommu;
    uint32_t model_clock_hz;
    bool model_clock_locked;
};

enum {
    RSCVOS_MROM,
    RSCVOS_SRAM,
    RSCVOS_CLINT,
    RSCVOS_PLIC,
    RSCVOS_UART0,
    RSCVOS_UART1,
    RSCVOS_UART2,
    RSCVOS_RTC,
    RSCVOS_FLASH,
    RSCVOS_DRAM,
    RSCVOS_PCIE_PIO,
    RSCVOS_IOMMU,
    RSCVOS_PCIE_ECAM,
    RSCVOS_PCIE_MMIO,
    RSCVOS_PCIE_MMIO_HIGH,
};

enum {
    RSCVOS_UART0_IRQ = 10,
    RSCVOS_UART1_IRQ = 11,
    RSCVOS_UART2_IRQ = 12,
    RSCVOS_RTC_IRQ = 13,
    RSCVOS_PCIE_IRQ = 14,
};

#define RSCVOS_PCIE_IRQ_COUNT 4
#define RSCVOS_IOMMU_IRQ 18

#define RSCVOS_PLIC_NUM_SOURCES    127
#define RSCVOS_PLIC_NUM_PRIORITIES 7
#define RSCVOS_PLIC_PRIORITY_BASE  0x04
#define RSCVOS_PLIC_PENDING_BASE   0x1000
#define RSCVOS_PLIC_ENABLE_BASE    0x2000
#define RSCVOS_PLIC_ENABLE_STRIDE  0x80
#define RSCVOS_PLIC_CONTEXT_BASE   0x200000
#define RSCVOS_PLIC_CONTEXT_STRIDE 0x1000

#endif

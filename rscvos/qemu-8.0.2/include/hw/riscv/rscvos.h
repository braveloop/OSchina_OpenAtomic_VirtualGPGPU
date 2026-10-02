#ifndef HW_RISCV_RSCVOS__H
#define HW_RISCV_RSCVOS__H

#include "hw/riscv/riscv_hart.h"
#include "hw/sysbus.h"
#include "qom/object.h"
#include "hw/block/flash.h"

#define RSCVOS_CPUS_MAX 8
#define RSCVOS_SOCKETS_MAX 8

#define TYPE_RISCV_RSCVOS_MACHINE MACHINE_TYPE_NAME("rscvos")
typedef struct RscvosState RscvosState;
DECLARE_INSTANCE_CHECKER(RscvosState, RISCV_RSCVOS_MACHINE,
                         TYPE_RISCV_RSCVOS_MACHINE)

struct RscvosState {
    /*< private >*/
    MachineState parent;

    /*< public >*/
    RISCVHartArrayState soc[RSCVOS_SOCKETS_MAX];
    PFlashCFI01 *flash;
    DeviceState *plic[RSCVOS_SOCKETS_MAX];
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
};

enum {
    RSCVOS_UART0_IRQ = 10,  //定义了串口中断号为10
    RSCVOS_UART1_IRQ = 11,
    RSCVOS_UART2_IRQ = 12,
    RSCVOS_RTC_IRQ   = 13,
};

#define RSCVOS_PLIC_NUM_SOURCES    127      //PLIC 支持的中断源的最大数量
#define RSCVOS_PLIC_NUM_PRIORITIES 7        //PLIC 支持的中断优先级的数量
#define RSCVOS_PLIC_PRIORITY_BASE  0x04     //PLIC 中断优先级寄存器的基址偏移值，用于访问中断优先级信息
#define RSCVOS_PLIC_PENDING_BASE   0x1000   //PLIC 中断挂起寄存器的基址偏移值，用于访问中断挂起状态
#define RSCVOS_PLIC_ENABLE_BASE    0x2000   //PLIC 中断使能寄存器的基址偏移值，用于控制中断使能状态
#define RSCVOS_PLIC_ENABLE_STRIDE  0x80     //PLIC 中断使能寄存器之间的地址间隔
#define RSCVOS_PLIC_CONTEXT_BASE   0x200000 //PLIC 上下文保存寄存器的基址偏移值，用于保存中断处理程序的上下文信息
#define RSCVOS_PLIC_CONTEXT_STRIDE 0x1000   //PLIC 上下文保存寄存器之间的地址间隔
#define RSCVOS_PLIC_SIZE(__num_context) \
    (RSCVOS_PLIC_CONTEXT_BASE + (__num_context) * RSCVOS_PLIC_CONTEXT_STRIDE)

#endif

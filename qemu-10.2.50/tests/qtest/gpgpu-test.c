/*
 * QTest testcase for GPGPU device
 *
 * Copyright (c) 2024-2025
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "libqtest.h"
#include "libqos/qgraph.h"
#include "libqos/pci.h"
#include "../../../userspace/include/abi/gpgpu_abi.h"
#include "../../../userspace/include/abi/gpgpu_trace.h"
#include <math.h>

#define GPGPU_DEFAULT_VRAM_SIZE     (64ULL * 1024 * 1024)

typedef struct QGPGPU {
    QOSGraphObject obj;
    QPCIDevice dev;
    QPCIBar bar0;   /* 控制寄存器 */
    QPCIBar bar2;   /* VRAM */
} QGPGPU;

static void qtest_vram_write64(QPCIDevice *pdev, QPCIBar bar2,
                               uint64_t address, uint64_t value)
{
    qpci_io_writeq(pdev, bar2, address, value);
}

static uint32_t qtest_wait_reg_mask(QPCIDevice *pdev, QPCIBar bar,
                                    uint32_t reg, uint32_t mask,
                                    uint32_t expected)
{
    int64_t deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    uint32_t value;

    do {
        value = qpci_io_readl(pdev, bar, reg);
        if ((value & mask) == expected) {
            return value;
        }
        g_usleep(100);
    } while (g_get_monotonic_time() < deadline);
    if (reg == GPGPU_REG_MANAGED_FAULT_STATUS ||
        reg == GPGPU_REG_WAITING_WARPS ||
        reg == GPGPU_REG_PENDING_FAULT_GROUPS) {
        /* Failure-only snapshot: these independent MMIO reads are not atomic.
         * Do not perturb the normal polling/deadline path. */
        g_printerr("MANAGED_TIMEOUT_DIAG NONATOMIC global=%08x error=%08x "
                   "ring=%08x/%08x fault_seq=%08x:%08x reset=%08x "
                   "waiting=%08x groups=%08x fault=%08x "
                   "token=%08x:%08x va=%08x insns=%08x:%08x\n",
                   qpci_io_readl(pdev, bar, GPGPU_REG_GLOBAL_STATUS),
                   qpci_io_readl(pdev, bar, GPGPU_REG_ERROR_STATUS),
                   qpci_io_readl(pdev, bar, GPGPU_REG_RING_HEAD),
                   qpci_io_readl(pdev, bar, GPGPU_REG_RING_TAIL),
                   qpci_io_readl(pdev, bar, GPGPU_REG_FAULT_SEQ_HI),
                   qpci_io_readl(pdev, bar, GPGPU_REG_FAULT_SEQ_LO),
                   qpci_io_readl(pdev, bar, GPGPU_REG_RESET_GENERATION),
                   qpci_io_readl(pdev, bar, GPGPU_REG_WAITING_WARPS),
                   qpci_io_readl(pdev, bar, GPGPU_REG_PENDING_FAULT_GROUPS),
                   qpci_io_readl(pdev, bar, GPGPU_REG_MANAGED_FAULT_STATUS),
                   qpci_io_readl(pdev, bar, GPGPU_REG_MANAGED_FAULT_TOKEN_HI),
                   qpci_io_readl(pdev, bar, GPGPU_REG_MANAGED_FAULT_TOKEN_LO),
                   qpci_io_readl(pdev, bar, GPGPU_REG_MANAGED_FAULT_VA),
                   qpci_io_readl(pdev, bar, GPGPU_REG_PERF_SIMT_INSNS_HI),
                   qpci_io_readl(pdev, bar, GPGPU_REG_PERF_SIMT_INSNS_LO));
    }
    g_error("timeout waiting for register 0x%x: value=0x%x mask=0x%x expected=0x%x",
            reg, value, mask, expected);
    return value;
}

static uint32_t qtest_wait_vram32(QPCIDevice *pdev, QPCIBar bar0,
                                  QPCIBar bar2,
                                  uint64_t offset, uint32_t expected)
{
    int64_t deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    uint32_t value;

    do {
        value = qpci_io_readl(pdev, bar2, offset);
        if (value == expected) {
            return value;
        }
        g_usleep(100);
    } while (g_get_monotonic_time() < deadline);
    /* Failure-only snapshot; independent MMIO reads are not atomic. */
    g_printerr("MANAGED_TIMEOUT_DIAG NONATOMIC global=%08x error=%08x "
               "ring=%08x/%08x fault_seq=%08x:%08x reset=%08x "
               "waiting=%08x groups=%08x fault=%08x "
               "token=%08x:%08x va=%08x insns=%08x:%08x "
               "gate=%08x ordinary=%08x later=%08x\n",
               qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS),
               qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS),
               qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD),
               qpci_io_readl(pdev, bar0, GPGPU_REG_RING_TAIL),
               qpci_io_readl(pdev, bar0, GPGPU_REG_FAULT_SEQ_HI),
               qpci_io_readl(pdev, bar0, GPGPU_REG_FAULT_SEQ_LO),
               qpci_io_readl(pdev, bar0, GPGPU_REG_RESET_GENERATION),
               qpci_io_readl(pdev, bar0, GPGPU_REG_WAITING_WARPS),
               qpci_io_readl(pdev, bar0, GPGPU_REG_PENDING_FAULT_GROUPS),
               qpci_io_readl(pdev, bar0, GPGPU_REG_MANAGED_FAULT_STATUS),
               qpci_io_readl(pdev, bar0, GPGPU_REG_MANAGED_FAULT_TOKEN_HI),
               qpci_io_readl(pdev, bar0, GPGPU_REG_MANAGED_FAULT_TOKEN_LO),
               qpci_io_readl(pdev, bar0, GPGPU_REG_MANAGED_FAULT_VA),
               qpci_io_readl(pdev, bar0, GPGPU_REG_PERF_SIMT_INSNS_HI),
               qpci_io_readl(pdev, bar0, GPGPU_REG_PERF_SIMT_INSNS_LO),
               qpci_io_readl(pdev, bar2, 0x50004),
               qpci_io_readl(pdev, bar2, 0x5000c),
               qpci_io_readl(pdev, bar2, 0x50028));
    g_error("timeout waiting for VRAM 0x%" PRIx64
            ": value=0x%x expected=0x%x", offset, value, expected);
    return value;
}

static void *managed_failure_log_before(GString *cmd_line, void *arg)
{
    if (g_getenv("TGPU_MANAGED_DIAG")) {
        g_string_append(cmd_line, " -d guest_errors");
    }
    return arg;
}

static void qtest_vm_program(QPCIDevice *pdev, QPCIBar bar0,
                             uint32_t context_id, uint64_t root,
                             uint32_t generation)
{
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_CONTEXT_SELECT, context_id);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_ROOT_LO, root);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_ROOT_HI, root >> 32);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_GENERATION, generation);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_CONTROL,
                   GPGPU_VM_CONTROL_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE,
                   GPGPU_VM_INVALIDATE_CONTEXT);
}

static void qtest_vm_bootstrap_bars(QPCIDevice *pdev, QPCIBar bar0,
                                    QPCIBar bar2)
{
    const uint64_t root = 0x00e00000;
    const uint64_t l2 = 0x00e01000;

    /* QTests model the system context: the first 16 MiB is identity
     * mapped, including the test kernels, data and page-table pages. */
    qtest_vram_write64(pdev, bar2, root,
                       l2 | GPGPU_VM_PTE_VALID);
    for (uint32_t index = 0; index < GPGPU_VM_TABLE_ENTRIES; index++) {
        qtest_vram_write64(pdev, bar2, l2 + (uint64_t)index * 8,
            ((uint64_t)index << GPGPU_VM_PAGE_SHIFT) |
            GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
            GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_EXEC |
            GPGPU_VM_PTE_LEAF);
    }
    qtest_vm_program(pdev, bar0, 0, root, 1);
}

static void qtest_vm_bootstrap(QPCIDevice *pdev)
{
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);

    qtest_vm_bootstrap_bars(pdev, bar0, bar2);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
}

static void *gpgpu_get_driver(void *obj, const char *interface)
{
    QGPGPU *gpgpu = obj;

    if (!g_strcmp0(interface, "pci-device")) {
        return &gpgpu->dev;
    }

    fprintf(stderr, "%s not present in gpgpu\n", interface);
    g_assert_not_reached();
}

static void *gpgpu_create(void *pci_bus, QGuestAllocator *alloc, void *addr)
{
    QGPGPU *gpgpu = g_new0(QGPGPU, 1);
    QPCIBus *bus = pci_bus;

    qpci_device_init(&gpgpu->dev, bus, addr);
    qpci_device_enable(&gpgpu->dev);
    qtest_vm_bootstrap(&gpgpu->dev);
    gpgpu->obj.get_driver = gpgpu_get_driver;

    return &gpgpu->obj;
}

/*
 * 测试 1: 设备识别测试
 * 验证设备 ID 和版本号寄存器返回正确的值
 */
static void gpgpu_test_device_id(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t dev_id, version;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 读取设备 ID */
    dev_id = qpci_io_readl(pdev, bar0, GPGPU_REG_DEV_ID);
    g_assert_cmphex(dev_id, ==, GPGPU_DEV_ID_VALUE);

    /* 读取版本号 */
    version = qpci_io_readl(pdev, bar0, GPGPU_REG_DEV_VERSION);
    g_assert_cmphex(version, ==, GPGPU_DEV_VERSION_VALUE);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 2: VRAM 大小寄存器测试
 * 验证显存大小寄存器返回配置的值
 */
static void gpgpu_test_vram_size(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t vram_lo, vram_hi;
    uint64_t vram_size;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 读取 VRAM 大小 */
    vram_lo = qpci_io_readl(pdev, bar0, GPGPU_REG_VRAM_SIZE_LO);
    vram_hi = qpci_io_readl(pdev, bar0, GPGPU_REG_VRAM_SIZE_HI);
    vram_size = ((uint64_t)vram_hi << 32) | vram_lo;

    g_assert_cmpuint(vram_size, ==, GPGPU_DEFAULT_VRAM_SIZE);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 3: 全局控制寄存器测试
 * 验证设备使能和状态寄存器工作正常
 */
static void gpgpu_test_global_ctrl(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t ctrl, status;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 读取初始状态 */
    status = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmpuint(status & GPGPU_STATUS_READY, ==, GPGPU_STATUS_READY);

    /* 测试写入控制寄存器 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    ctrl = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_CTRL);
    g_assert_cmpuint(ctrl & GPGPU_CTRL_ENABLE, ==, GPGPU_CTRL_ENABLE);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 4: Grid/Block 维度寄存器测试
 * 验证 kernel dispatch 配置寄存器可读写
 */
static void gpgpu_test_dispatch_regs(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t val;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 写入 Grid 维度 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, 64);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 32);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);

    /* 验证读回 */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_GRID_DIM_X);
    g_assert_cmpuint(val, ==, 64);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_GRID_DIM_Y);
    g_assert_cmpuint(val, ==, 32);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_GRID_DIM_Z);
    g_assert_cmpuint(val, ==, 1);

    /* 写入 Block 维度 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, 256);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);

    /* 验证读回 */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_BLOCK_DIM_X);
    g_assert_cmpuint(val, ==, 256);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 5: VRAM 读写测试
 * 验证显存区域 (BAR2) 可正确读写
 */
static void gpgpu_test_vram_access(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar2;
    uint32_t test_pattern = 0xDEADBEEF;
    uint32_t read_val;

    qpci_device_enable(pdev);
    bar2 = qpci_iomap(pdev, 2, NULL);

    /* 写入测试数据 */
    qpci_io_writel(pdev, bar2, 0x0, test_pattern);
    qpci_io_writel(pdev, bar2, 0x100, 0x12345678);
    qpci_io_writel(pdev, bar2, 0x1000, 0xCAFEBABE);

    /* 验证读回 */
    read_val = qpci_io_readl(pdev, bar2, 0x0);
    g_assert_cmphex(read_val, ==, test_pattern);

    read_val = qpci_io_readl(pdev, bar2, 0x100);
    g_assert_cmphex(read_val, ==, 0x12345678);

    read_val = qpci_io_readl(pdev, bar2, 0x1000);
    g_assert_cmphex(read_val, ==, 0xCAFEBABE);

    qpci_iounmap(pdev, bar2);
}

/*
 * 测试 6: DMA 寄存器测试
 * 验证 DMA 控制寄存器可正确配置
 */
static void gpgpu_test_dma_regs(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t val;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 配置 DMA 源地址 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SRC_LO, 0x1000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SRC_HI, 0x0);

    /* 配置 DMA 目标地址 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_DST_LO, 0x2000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_DST_HI, 0x0);

    /* 配置传输大小 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SIZE, 4096);

    /* 验证读回 */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_DMA_SRC_LO);
    g_assert_cmphex(val, ==, 0x1000);

    val = qpci_io_readl(pdev, bar0, GPGPU_REG_DMA_DST_LO);
    g_assert_cmphex(val, ==, 0x2000);

    val = qpci_io_readl(pdev, bar0, GPGPU_REG_DMA_SIZE);
    g_assert_cmpuint(val, ==, 4096);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 7: 中断寄存器测试
 * 验证中断使能和状态寄存器可正确操作
 */
static void gpgpu_test_irq_regs(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t val;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 写入中断使能 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_IRQ_ENABLE, 0x7);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_IRQ_ENABLE);
    g_assert_cmphex(val, ==, 0x7);

    /* 读取中断状态 (应该为 0) */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_IRQ_STATUS);
    g_assert_cmphex(val, ==, 0x0);

    qpci_iounmap(pdev, bar0);
}

static void gpgpu_test_trace_malformed_mailbox(void *obj, void *data,
                                               QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    uint32_t errors;

    (void)data;
    (void)alloc;
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_TRACE_STATUS) &
                     GPGPU_TRACE_STATUS_ENABLED, !=, 0);
    errors = qpci_io_readl(pdev, bar0, GPGPU_REG_TRACE_ERRORS_LO);
    qpci_io_writel(pdev, bar0, GPGPU_REG_TRACE_GPA_LO, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_TRACE_GPA_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_TRACE_COMMIT,
                   GPGPU_TRACE_MAGIC);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_TRACE_ERRORS_LO),
                     ==, errors + 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_TRACE_STATUS) &
                     GPGPU_TRACE_STATUS_ERROR, !=, 0);

    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS) &
                     GPGPU_STATUS_READY, !=, 0);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_DEV_ID), ==,
                    GPGPU_DEV_ID_VALUE);
    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 8: SIMT 线程 ID 寄存器测试 (CTRL 设备)
 * 验证 thread_id 寄存器可正确读写
 */
static void gpgpu_test_thread_id_regs(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t val;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 初始值应为 0 */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_THREAD_ID_X);
    g_assert_cmpuint(val, ==, 0);

    /* 写入 thread_id.x */
    qpci_io_writel(pdev, bar0, GPGPU_REG_THREAD_ID_X, 15);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_THREAD_ID_X);
    g_assert_cmpuint(val, ==, 15);

    /* 写入 thread_id.y */
    qpci_io_writel(pdev, bar0, GPGPU_REG_THREAD_ID_Y, 7);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_THREAD_ID_Y);
    g_assert_cmpuint(val, ==, 7);

    /* 写入 thread_id.z */
    qpci_io_writel(pdev, bar0, GPGPU_REG_THREAD_ID_Z, 3);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_THREAD_ID_Z);
    g_assert_cmpuint(val, ==, 3);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 9: SIMT Block ID 寄存器测试 (CTRL 设备)
 * 验证 block_id 寄存器可正确读写
 */
static void gpgpu_test_block_id_regs(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t val;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 写入 block_id.x */
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_ID_X, 63);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_BLOCK_ID_X);
    g_assert_cmpuint(val, ==, 63);

    /* 写入 block_id.y */
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_ID_Y, 31);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_BLOCK_ID_Y);
    g_assert_cmpuint(val, ==, 31);

    /* 写入 block_id.z */
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_ID_Z, 1);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_BLOCK_ID_Z);
    g_assert_cmpuint(val, ==, 1);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 10: SIMT Warp/Lane ID 寄存器测试 (CTRL 设备)
 * 验证 warp_id 和 lane_id 寄存器可正确读写
 */
static void gpgpu_test_warp_lane_regs(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t val;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 写入 warp_id */
    qpci_io_writel(pdev, bar0, GPGPU_REG_WARP_ID, 3);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_WARP_ID);
    g_assert_cmpuint(val, ==, 3);

    /* 写入 lane_id (0-31 范围) */
    qpci_io_writel(pdev, bar0, GPGPU_REG_LANE_ID, 17);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_LANE_ID);
    g_assert_cmpuint(val, ==, 17);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 11: SIMT 线程掩码寄存器测试 (CTRL 设备)
 * 验证 thread_mask 寄存器可正确读写
 */
static void gpgpu_test_thread_mask_reg(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t val;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 初始掩码应为 0 */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_THREAD_MASK);
    g_assert_cmphex(val, ==, 0x0);

    /* 写入掩码: 所有 32 个线程活跃 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_THREAD_MASK, 0xFFFFFFFF);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_THREAD_MASK);
    g_assert_cmphex(val, ==, 0xFFFFFFFF);

    /* 写入掩码: 只有前 16 个线程活跃 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_THREAD_MASK, 0x0000FFFF);
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_THREAD_MASK);
    g_assert_cmphex(val, ==, 0x0000FFFF);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 12: SIMT 上下文复位测试 (CTRL 设备)
 * 验证软复位会清除 SIMT 上下文
 */
static void gpgpu_test_simt_reset(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t val;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);

    /* 设置一些 SIMT 上下文 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_THREAD_ID_X, 123);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_ID_X, 456);
    qpci_io_writel(pdev, bar0, GPGPU_REG_WARP_ID, 7);
    qpci_io_writel(pdev, bar0, GPGPU_REG_THREAD_MASK, 0xDEADBEEF);

    /* 触发软复位 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);

    /* 验证 SIMT 上下文被清除 */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_THREAD_ID_X);
    g_assert_cmpuint(val, ==, 0);

    val = qpci_io_readl(pdev, bar0, GPGPU_REG_BLOCK_ID_X);
    g_assert_cmpuint(val, ==, 0);

    val = qpci_io_readl(pdev, bar0, GPGPU_REG_WARP_ID);
    g_assert_cmpuint(val, ==, 0);

    val = qpci_io_readl(pdev, bar0, GPGPU_REG_THREAD_MASK);
    g_assert_cmphex(val, ==, 0x0);

    qpci_iounmap(pdev, bar0);
}

/*
 * 测试 13: 简单内核执行测试
 * 验证 RISC-V 指令解释器能正确执行简单的 kernel
 *
 * Kernel 功能: C[thread_id] = thread_id
 * 每个线程将自己的 thread_id 写入输出数组
 */

/*
 * 简单的 RISC-V 内核代码 (RV32I)
 *
 * 地址布局:
 *   0x0000: kernel 代码
 *   0x1000: 输出数组 C
 *
 * 通过 mhartid CSR 获取线程 ID:
 *   mhartid 位域: [block(19)|warp(8)|tid(5)]
 *
 * 伪代码:
 *   t1 = csrr(mhartid)    // 读取 mhartid
 *   t1 = t1 & 0x1F        // 提取 thread_id (lane within warp)
 *   t2 = t1 << 2          // byte offset
 *   t3 = 0x1000           // 输出地址基址
 *   t3 = t3 + t2          // &C[thread_id]
 *   store(t3, t1)         // C[thread_id] = thread_id
 *   ebreak                // 停止
 */
static const uint32_t simple_kernel[] = {
    0xF1402373,  /* csrrs x6, mhartid, x0  ; t1 = mhartid */
    0x01F37313,  /* andi  x6, x6, 0x1F     ; t1 = thread_id (lane) */
    0x00231393,  /* slli  x7, x6, 2        ; t2 = thread_id * 4 */
    0x00001E37,  /* lui   x28, 1           ; t3 = 0x1000 */
    0x007E0E33,  /* add   x28, x28, x7     ; t3 = &C[thread_id] */
    0x006E2023,  /* sw    x6, 0(x28)       ; C[thread_id] = thread_id */
    0x00100073,  /* ebreak                 ; stop */
};

static void gpgpu_test_disabled_dispatch(void *obj, void *data,
                                          QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t value;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);

    value = qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS);
    g_assert_cmphex(value & GPGPU_ERR_DISABLED, ==, GPGPU_ERR_DISABLED);
    value = qpci_io_readl(pdev, bar0, GPGPU_REG_IRQ_STATUS);
    g_assert_cmphex(value & GPGPU_IRQ_ERROR, ==, GPGPU_IRQ_ERROR);
    value = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmphex(value & GPGPU_STATUS_BUSY, ==, 0);

    qpci_io_writel(pdev, bar0, GPGPU_REG_ERROR_STATUS, GPGPU_ERR_DISABLED);
    qpci_io_writel(pdev, bar0, GPGPU_REG_IRQ_ACK, GPGPU_IRQ_ERROR);
    value = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmphex(value & GPGPU_STATUS_ERROR, ==, 0);
    qpci_iounmap(pdev, bar0);
}

static void gpgpu_test_invalid_geometry(void *obj, void *data,
                                         QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0;
    uint32_t value;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);

    value = qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS);
    g_assert_cmphex(value & GPGPU_ERR_INVALID_CMD, ==,
                    GPGPU_ERR_INVALID_CMD);
    value = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmphex(value & GPGPU_STATUS_BUSY, ==, 0);
    qpci_iounmap(pdev, bar0);
}

static void ring_write_command(QPCIDevice *pdev, QPCIBar bar2,
                               uint64_t base, uint32_t index,
                               uint64_t seqno, uint32_t version)
{
    uint64_t offset = base + (uint64_t)index * GPGPU_CMD_SIZE;

    qpci_io_writel(pdev, bar2, offset + 0, version);
    qpci_io_writel(pdev, bar2, offset + 4, GPGPU_CMD_DISPATCH);
    qpci_io_writel(pdev, bar2, offset + 8, seqno);
    qpci_io_writel(pdev, bar2, offset + 12, seqno >> 32);
    qpci_io_writel(pdev, bar2, offset + 16, 0);
    qpci_io_writel(pdev, bar2, offset + 20, 0);
    qpci_io_writel(pdev, bar2, offset + 24, 0);
    qpci_io_writel(pdev, bar2, offset + 28, 0);
    qpci_io_writel(pdev, bar2, offset + 32, 1);
    qpci_io_writel(pdev, bar2, offset + 36, 1);
    qpci_io_writel(pdev, bar2, offset + 40, 1);
    qpci_io_writel(pdev, bar2, offset + 44, 1);
    qpci_io_writel(pdev, bar2, offset + 48, 1);
    qpci_io_writel(pdev, bar2, offset + 52, 1);
    qpci_io_writel(pdev, bar2, offset + 56, 0);
    qpci_io_writel(pdev, bar2, offset + 60, GPGPU_CMD_FLAG_VM);
}

static void ring_write_dma_command(QPCIDevice *pdev, QPCIBar bar2,
                                   uint64_t base, uint32_t index,
                                   uint64_t seqno, uint64_t guest_pa,
                                   uint64_t vram_offset, uint32_t bytes,
                                   bool from_vram)
{
    uint64_t offset = base + (uint64_t)index * GPGPU_CMD_SIZE;

    qpci_io_writel(pdev, bar2, offset + 0, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, offset + 4, GPGPU_CMD_DMA);
    qpci_io_writel(pdev, bar2, offset + 8, seqno);
    qpci_io_writel(pdev, bar2, offset + 12, seqno >> 32);
    qpci_io_writel(pdev, bar2, offset + 16, guest_pa);
    qpci_io_writel(pdev, bar2, offset + 20, guest_pa >> 32);
    qpci_io_writel(pdev, bar2, offset + 24, vram_offset);
    qpci_io_writel(pdev, bar2, offset + 28, vram_offset >> 32);
    qpci_io_writel(pdev, bar2, offset + 32, bytes);
    for (uint32_t word = 9; word < 15; word++) {
        qpci_io_writel(pdev, bar2, offset + word * 4, 0);
    }
    qpci_io_writel(pdev, bar2, offset + 60,
                   GPGPU_CMD_FLAG_VM |
                   (from_vram ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0));
}

static void ring_write_event_command(QPCIDevice *pdev, QPCIBar bar2,
                                     uint64_t base, uint32_t index,
                                     uint64_t seqno, uint64_t timestamp_pa)
{
    uint64_t offset = base + (uint64_t)index * GPGPU_CMD_SIZE;

    qpci_io_writel(pdev, bar2, offset + 0, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, offset + 4, GPGPU_CMD_EVENT_RECORD);
    qpci_io_writel(pdev, bar2, offset + 8, seqno);
    qpci_io_writel(pdev, bar2, offset + 12, seqno >> 32);
    qpci_io_writel(pdev, bar2, offset + 16, timestamp_pa);
    qpci_io_writel(pdev, bar2, offset + 20, timestamp_pa >> 32);
    for (uint32_t word = 6; word < 15; word++) {
        qpci_io_writel(pdev, bar2, offset + word * 4, 0);
    }
    qpci_io_writel(pdev, bar2, offset + 60, GPGPU_CMD_FLAG_VM);
}

static void ring_write_indirect_command(QPCIDevice *pdev, QPCIBar bar2,
                                        uint64_t base, uint32_t index,
                                        uint64_t seqno, uint64_t ib_pa,
                                        uint32_t count, uint32_t context)
{
    uint64_t offset = base + (uint64_t)index * GPGPU_CMD_SIZE;

    for (uint32_t word = 0; word < GPGPU_CMD_SIZE / 4; word++) {
        qpci_io_writel(pdev, bar2, offset + word * 4, 0);
    }
    qpci_io_writel(pdev, bar2, offset, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, offset + 4, GPGPU_CMD_INDIRECT);
    qtest_vram_write64(pdev, bar2, offset + 8, seqno);
    qtest_vram_write64(pdev, bar2, offset + 16, ib_pa);
    qpci_io_writel(pdev, bar2, offset + 32, count);
    qpci_io_writel(pdev, bar2, offset + 60,
                   GPGPU_CMD_FLAG_VM | context);
}

static void command_to_le(GPGPUCommand *command)
{
    command->version = GUINT32_TO_LE(command->version);
    command->opcode = GUINT32_TO_LE(command->opcode);
    command->seqno = GUINT64_TO_LE(command->seqno);
    command->kernel_addr = GUINT64_TO_LE(command->kernel_addr);
    command->kernel_args = GUINT64_TO_LE(command->kernel_args);
    for (unsigned index = 0; index < 3; index++) {
        command->grid_dim[index] = GUINT32_TO_LE(command->grid_dim[index]);
        command->block_dim[index] = GUINT32_TO_LE(command->block_dim[index]);
    }
    command->shared_mem_size = GUINT32_TO_LE(command->shared_mem_size);
    command->flags = GUINT32_TO_LE(command->flags);
}

static uint64_t perf_read(QPCIDevice *pdev, QPCIBar bar0,
                          uint32_t low_register)
{
    uint32_t high_before;
    uint32_t low;
    uint32_t high_after;

    do {
        high_before = qpci_io_readl(pdev, bar0, low_register + 4);
        low = qpci_io_readl(pdev, bar0, low_register);
        high_after = qpci_io_readl(pdev, bar0, low_register + 4);
    } while (high_before != high_after);
    return ((uint64_t)high_after << 32) | low;
}

static void ring_write_rejected(QPCIDevice *pdev, QPCIBar bar,
                                uint32_t reg, uint32_t val)
{
    uint32_t original = qpci_io_readl(pdev, bar, reg);

    g_assert_cmphex(original, !=, val);
    g_assert_cmphex(qpci_io_readl(pdev, bar, GPGPU_REG_ERROR_STATUS), ==, 0);
    qpci_io_writel(pdev, bar, reg, val);
    g_assert_cmphex(qpci_io_readl(pdev, bar, reg), ==, original);
    g_assert_cmphex(qpci_io_readl(pdev, bar, GPGPU_REG_ERROR_STATUS), ==,
                    GPGPU_ERR_RING_FAULT);
    qpci_io_writel(pdev, bar, GPGPU_REG_ERROR_STATUS, GPGPU_ERR_RING_FAULT);
}

static void gpgpu_test_ring_lifecycle(void *obj, void *data,
                                      QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar4;
    uint32_t generation;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar4 = qpci_iomap(pdev, 4, NULL);
    generation = qpci_io_readl(pdev, bar0, GPGPU_REG_RESET_GENERATION);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    for (unsigned i = 0; i < 2; i++) {
        uint32_t delta = i * (GPGPU_REG_COPY_RING_BASE_LO -
                              GPGPU_REG_RING_BASE_LO);
        uint32_t lo = GPGPU_REG_RING_BASE_LO + delta;
        uint32_t size = GPGPU_REG_RING_SIZE + delta;
        uint32_t ctrl = GPGPU_REG_RING_CTRL + delta;
        uint32_t tail = GPGPU_REG_RING_TAIL + delta;
        uint32_t flags = GPGPU_RING_ENABLE | GPGPU_RING_ASYNC;

        qpci_io_writel(pdev, bar0, lo, 0x1000 + i * 4096);
        qpci_io_writel(pdev, bar0, size, 4);
        qpci_io_writel(pdev, bar0, ctrl, flags);
        ring_write_rejected(pdev, bar0, lo, 0x9000);
        ring_write_rejected(pdev, bar0, GPGPU_REG_RING_BASE_HI + delta, 1);
        ring_write_rejected(pdev, bar0, size, 8);
        qpci_io_writel(pdev, bar0, ctrl, 0);
        ring_write_rejected(pdev, bar0, tail, 1);
        qpci_io_writel(pdev, bar0, lo, 0x3000 + i * 4096);
        g_assert_cmphex(qpci_io_readl(pdev, bar0, lo), ==, 0x3000 + i * 4096);
        qpci_io_writel(pdev, bar0, ctrl, flags);
        qpci_io_writel(pdev, bar0, tail, 1);
        ring_write_rejected(pdev, bar0, ctrl, 0);
        ring_write_rejected(pdev, bar0, tail, 0);
        ring_write_rejected(pdev, bar0, tail, 5);
        ring_write_rejected(pdev, bar0, lo, 0x5000);
    }

    qpci_io_writel(pdev, bar0, GPGPU_REG_ASYNC_DELAY_ONCE, 10000000);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    g_assert_true(qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS) &
                  GPGPU_STATUS_BUSY);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    qtest_clock_step(pdev->bus->qts, 11000000);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RESET_GENERATION),
                     ==, generation + 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_CTRL), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_COPY_RING_CTRL), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_TAIL), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_COPY_RING_TAIL), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_IRQ_STATUS), ==, 0);
    qpci_iounmap(pdev, bar4);
    qpci_iounmap(pdev, bar0);
}

static void gpgpu_test_command_ring(void *obj, void *data,
                                    QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2, bar4;
    const uint64_t ring_base = 0x8000;
    uint32_t value;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);
    bar4 = qpci_iomap(pdev, 4, NULL);
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    for (size_t i = 0; i < G_N_ELEMENTS(simple_kernel); i++) {
        qpci_io_writel(pdev, bar2, i * 4, simple_kernel[i]);
    }
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_IRQ_ENABLE,
                   GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, ring_base);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 4);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL, GPGPU_RING_ENABLE);

    ring_write_command(pdev, bar2, ring_base, 0, 1, GPGPU_CMD_VERSION);
    ring_write_command(pdev, bar2, ring_base, 1, 2, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 2);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 2);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 2);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 2);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 2);

    ring_write_command(pdev, bar2, ring_base, 2, 3, GPGPU_CMD_VERSION);
    ring_write_command(pdev, bar2, ring_base, 3, 4, GPGPU_CMD_VERSION);
    ring_write_command(pdev, bar2, ring_base, 0, 5, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 5);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 5);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 5);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 5);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 5);

    ring_write_command(pdev, bar2, ring_base, 1, 6,
                       GPGPU_CMD_VERSION + 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 6);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 6);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 6);
    value = qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS);
    g_assert_cmphex(value & (GPGPU_ERR_BAD_ABI | GPGPU_ERR_RING_FAULT), ==,
                    GPGPU_ERR_BAD_ABI | GPGPU_ERR_RING_FAULT);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_FAULT_SEQ_LO), ==, 6);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 5);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_COMMANDS_LO),
                     ==, 5);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_RV32_LO), ==, 5);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_DOORBELLS_LO),
                     ==, 3);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_ERRORS_LO), ==, 1);

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_async_command_ring(void *obj, void *data,
                                          QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2, bar4;
    const uint64_t ring_base = 0x8800;
    const uint64_t vram_offset = 0xa000;
    uint32_t source[4] = { 0x11223344, 0x55667788,
                           0x99aabbcc, 0xddeeff00 };
    uint32_t destination[4] = { 0 };
    uint64_t source_pa = guest_alloc(alloc, sizeof(source));
    uint64_t destination_pa = guest_alloc(alloc, sizeof(destination));
    uint64_t timestamp_pa = guest_alloc(alloc, sizeof(uint64_t));
    uint64_t timestamp = 0;
    uint32_t status;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);
    bar4 = qpci_iomap(pdev, 4, NULL);
    for (size_t i = 0; i < G_N_ELEMENTS(simple_kernel); i++) {
        qpci_io_writel(pdev, bar2, i * 4, simple_kernel[i]);
    }
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, ring_base);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 4);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL,
                   GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);

    ring_write_command(pdev, bar2, ring_base, 0, 1,
                       GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    /* Doorbell publication is asynchronous, but a BH may consume the item
     * before the test's next MMIO read.  Both observations are valid: the
     * contract is eventual FIFO completion, not a mandatory stale HEAD. */
    status = qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD);
    g_assert_cmpuint(status, <=, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 1);
    status = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmphex(status & (GPGPU_STATUS_READY | GPGPU_STATUS_BUSY), ==,
                    GPGPU_STATUS_READY);

    qtest_memwrite(pdev->bus->qts, source_pa, source, sizeof(source));
    ring_write_dma_command(pdev, bar2, ring_base, 1, 2, source_pa,
                           vram_offset, sizeof(source), false);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 2);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 2);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 2);
    for (uint32_t index = 0; index < G_N_ELEMENTS(source); index++) {
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     vram_offset + index * 4), ==,
                        source[index]);
    }

    ring_write_dma_command(pdev, bar2, ring_base, 2, 3, destination_pa,
                           vram_offset, sizeof(destination), true);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 3);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 3);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 3);
    qtest_memread(pdev->bus->qts, destination_pa, destination,
                  sizeof(destination));
    g_assert_cmpmem(destination, sizeof(destination),
                    source, sizeof(source));
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 3);

    /* An event is a real ring item: it does no compute, but records the
     * device clock only after all descriptors before it have completed. */
    qtest_clock_step(pdev->bus->qts, 1);
    ring_write_event_command(pdev, bar2, ring_base, 3, 4, timestamp_pa);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 4);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 4);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 4);
    status = qpci_io_readl(pdev, bar0, GPGPU_REG_COMPLETED_SEQ_LO);
    g_assert_cmpuint(status, >=, 3);
    g_assert_cmpuint(status, <=, 4);
    qtest_memread(pdev->bus->qts, timestamp_pa, &timestamp,
                  sizeof(timestamp));
    g_assert_cmpuint(GUINT64_FROM_LE(timestamp), >, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 4);

    guest_free(alloc, source_pa);
    guest_free(alloc, destination_pa);
    guest_free(alloc, timestamp_pa);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_dma_copy(void *obj, void *data,
                                QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2;
    uint32_t source[1024];
    uint32_t destination[1024] = { 0 };
    uint64_t source_pa = guest_alloc(alloc, sizeof(source));
    uint64_t destination_pa = guest_alloc(alloc, sizeof(destination));
    const uint32_t vram_offset = 0x10000;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    for (size_t index = 0; index < G_N_ELEMENTS(source); index++) {
        source[index] = 0x5a5a0000U ^ index;
    }
    qtest_memwrite(pdev->bus->qts, source_pa, source, sizeof(source));

    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SRC_LO, source_pa);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SRC_HI, source_pa >> 32);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_DST_LO, vram_offset);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_DST_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SIZE, sizeof(source));
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_CTRL,
                   GPGPU_DMA_START | GPGPU_DMA_IRQ_ENABLE |
                   GPGPU_DMA_DIR_TO_VRAM);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_DMA_STATUS), ==,
                    GPGPU_DMA_COMPLETE);
    for (size_t index = 0; index < G_N_ELEMENTS(source); index++) {
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     vram_offset + index * 4), ==,
                        source[index]);
    }

    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SRC_LO, vram_offset);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SRC_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_DST_LO, destination_pa);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_DST_HI,
                   destination_pa >> 32);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_CTRL,
                   GPGPU_DMA_START | GPGPU_DMA_DIR_FROM_VRAM);
    qtest_memread(pdev->bus->qts, destination_pa, destination,
                  sizeof(destination));
    g_assert_cmpmem(source, sizeof(source), destination,
                    sizeof(destination));

    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SRC_LO, source_pa);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_DST_LO,
                   GPGPU_DEFAULT_VRAM_SIZE - 4);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_SIZE, 8);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DMA_CTRL, GPGPU_DMA_START);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_DMA_STATUS), ==,
                    GPGPU_DMA_ERROR);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_PERF_DMA_TO_VRAM_LO), ==,
                     sizeof(source));
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_PERF_DMA_FROM_VRAM_LO), ==,
                     sizeof(destination));
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_ERRORS_LO), ==, 1);

    guest_free(alloc, source_pa);
    guest_free(alloc, destination_pa);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
}

static void gpgpu_test_hang_reset(void *obj, void *data,
                                  QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2, bar4;
    const uint64_t ring_base = 0x9000;
    const uint64_t copy_ring_base = 0x9800;
    const uint64_t copy_vram = 0x100000;
    const uint64_t high_copy_seq = 0x100000005ULL;
    const uint32_t late_copy_bytes = GPGPU_DMA_MAX_BYTES;
    const uint32_t fast_input = 0x00500000;
    const uint32_t fast_weight = 0x00600000;
    const uint32_t fast_bias = 0x01700000;
    const uint32_t fast_output = 0x01710000;
    const uint32_t fast_args = 0x01720000;
    const uint32_t fast_inner = 2048;
    const uint32_t fast_columns = 2048;
    uint64_t high_source_pa = guest_alloc(alloc, sizeof(uint32_t));
    uint64_t late_source_pa = guest_alloc(alloc, late_copy_bytes);
    uint32_t generation;
    uint32_t status;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);
    bar4 = qpci_iomap(pdev, 4, NULL);
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    for (size_t i = 0; i < G_N_ELEMENTS(simple_kernel); i++) {
        qpci_io_writel(pdev, bar2, i * 4, simple_kernel[i]);
    }
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, ring_base);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 4);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL, GPGPU_RING_ENABLE);
    generation = qpci_io_readl(pdev, bar0,
                               GPGPU_REG_RESET_GENERATION);

    ring_write_command(pdev, bar2, ring_base, 0, 1,
                       GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar0, GPGPU_REG_FAULT_INJECT,
                   GPGPU_FAULT_HANG_NEXT);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    status = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmphex(status & GPGPU_STATUS_BUSY, ==, GPGPU_STATUS_BUSY);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_FAULT_SEQ_LO), ==, 1);

    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_RESET_GENERATION), ==,
                     generation + 1);
    status = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmphex(status & (GPGPU_STATUS_READY | GPGPU_STATUS_BUSY), ==,
                    GPGPU_STATUS_READY);

    /* Reset drops the queue and, without preload resources, clears VRAM. */
    qtest_vm_bootstrap_bars(pdev, bar0, bar2);
    for (size_t i = 0; i < G_N_ELEMENTS(simple_kernel); i++) {
        qpci_io_writel(pdev, bar2, i * 4, simple_kernel[i]);
    }
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, ring_base);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 4);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL, GPGPU_RING_ENABLE);
    ring_write_command(pdev, bar2, ring_base, 0, 2,
                       GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 2);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_COMMANDS_LO),
                     ==, 1);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_RV32_LO), ==, 1);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_DOORBELLS_LO),
                     ==, 2);

    /* Copy and Compute own independent 64-bit timelines.  A Copy seqno above
     * UINT32_MAX must neither publish nor retire the lower Compute timeline. */
    qtest_memset(pdev->bus->qts, high_source_pa, 0x5a, sizeof(uint32_t));
    qpci_io_writel(pdev, bar0, GPGPU_REG_COPY_RING_BASE_LO,
                   copy_ring_base);
    qpci_io_writel(pdev, bar0, GPGPU_REG_COPY_RING_SIZE, 4);
    qpci_io_writel(pdev, bar0, GPGPU_REG_COPY_RING_CTRL,
                   GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);
    ring_write_dma_command(pdev, bar2, copy_ring_base, 0, high_copy_seq,
                           high_source_pa, copy_vram, sizeof(uint32_t),
                           false);
    qpci_io_writel(pdev, bar0, GPGPU_REG_COPY_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_COPY_SUBMIT, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_COPY_RING_HEAD,
                        UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COPY_COMPLETED_SEQ_LO), ==,
                     (uint32_t)high_copy_seq);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COPY_COMPLETED_SEQ_HI), ==,
                     (uint32_t)(high_copy_seq >> 32));
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 2);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_HI), ==, 0);

    /* Reset is the cancellation barrier for a chunked Copy.  Whether the
     * first chunk ran before this write or not, no continuation may write
     * into the reset-cleared VRAM after the new generation is visible. */
    qtest_memset(pdev->bus->qts, late_source_pa, 0xa5, late_copy_bytes);
    generation = qpci_io_readl(pdev, bar0, GPGPU_REG_RESET_GENERATION);
    ring_write_dma_command(pdev, bar2, copy_ring_base, 1,
                           high_copy_seq + 1, late_source_pa, copy_vram,
                           late_copy_bytes, false);
    qpci_io_writel(pdev, bar0, GPGPU_REG_COPY_RING_TAIL, 2);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_COPY_SUBMIT, 2);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_RESET_GENERATION), ==,
                     generation + 1);
    g_usleep(10000);
    g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                 copy_vram + late_copy_bytes - 4), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COPY_RING_HEAD), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COPY_RING_TAIL), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COPY_COMPLETED_SEQ_LO), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 0);

    /* A Host Fast reset joins the command worker before VRAM clearing.  Bias
     * would make every output 1.0; observing reset-zero after a delay proves
     * that neither the outer worker nor its eight inner jobs wrote late. */
    qtest_vm_bootstrap_bars(pdev, bar0, bar2);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    for (uint32_t column = 0; column < fast_columns; column++) {
        qpci_io_writel(pdev, bar2, fast_bias + column * sizeof(uint32_t),
                       0x3f800000U);
        qpci_io_writel(pdev, bar2, fast_output + column * sizeof(uint32_t),
                       0xdeadbeefU);
    }
    qpci_io_writel(pdev, bar2, fast_args + 0, fast_input);
    qpci_io_writel(pdev, bar2, fast_args + 4, fast_weight);
    qpci_io_writel(pdev, bar2, fast_args + 8, fast_output);
    qpci_io_writel(pdev, bar2, fast_args + 12, 1);
    qpci_io_writel(pdev, bar2, fast_args + 16, fast_inner);
    qpci_io_writel(pdev, bar2, fast_args + 20, fast_columns);
    qpci_io_writel(pdev, bar2, fast_args + 24, fast_bias);
    qpci_io_writel(pdev, bar2, fast_args + 28,
                   GPGPU_FAST_ROLE_O_PROJ);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ARGS_LO, fast_args);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, fast_columns / 32);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, 32);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_SHARED_MEM_SIZE,
                   GPGPU_FAST_KERNEL_MAGIC | GPGPU_FAST_GEMM_BIAS);
    generation = qpci_io_readl(pdev, bar0,
                               GPGPU_REG_RESET_GENERATION);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_RESET_GENERATION), ==,
                     generation + 1);
    g_usleep(10000);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, fast_output), ==, 0);
    g_assert_cmphex(qpci_io_readl(
                        pdev, bar2,
                        fast_output + (fast_columns - 1) * sizeof(uint32_t)),
                    ==, 0);

    guest_free(alloc, high_source_pa);
    guest_free(alloc, late_source_pa);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_vm_context_tlb(void *obj, void *data,
                                      QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint64_t ring = 0x8000;
    const uint64_t root1 = 0x00d00000, l2_1 = 0x00d01000;
    const uint64_t root2 = 0x00d02000, l2_2 = 0x00d03000;
    const uint64_t physical1 = 0x00020000;
    const uint64_t physical2 = 0x00030000;
    const uint64_t rwx = GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
                         GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_EXEC |
                         GPGPU_VM_PTE_LEAF;

    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_WARP_WORKERS),
                     ==, 8);

    for (size_t i = 0; i < G_N_ELEMENTS(simple_kernel); i++) {
        qpci_io_writel(pdev, bar2, physical1 + i * 4, simple_kernel[i]);
        qpci_io_writel(pdev, bar2, physical2 + i * 4, simple_kernel[i]);
    }
    qtest_vram_write64(pdev, bar2, root1, l2_1 | GPGPU_VM_PTE_VALID);
    qtest_vram_write64(pdev, bar2, root2, l2_2 | GPGPU_VM_PTE_VALID);
    qtest_vram_write64(pdev, bar2, l2_1, physical1 | rwx);
    qtest_vram_write64(pdev, bar2, l2_2, physical2 | rwx);
    qtest_vm_program(pdev, bar0, 1, root1, 1);
    qtest_vm_program(pdev, bar0, 2, root2, 1);

    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, ring);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 8);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL, GPGPU_RING_ENABLE);

    qpci_io_writel(pdev, bar2, physical1 + 0x1000, 0xdeadbeef);
    qpci_io_writel(pdev, bar2, physical2 + 0x1000, 0xdeadbeef);
    ring_write_command(pdev, bar2, ring, 0, 1, GPGPU_CMD_VERSION);
    ring_write_command(pdev, bar2, ring, 1, 2, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, ring + 60,
                   GPGPU_CMD_FLAG_VM | 1);
    qpci_io_writel(pdev, bar2, ring + GPGPU_CMD_SIZE + 60,
                   GPGPU_CMD_FLAG_VM | 2);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 2);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 2);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 2);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, physical1 + 0x1000), ==, 0);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, physical2 + 0x1000), ==, 0);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_TLB_MISS_LO),
                     >=, 2);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_TLB_HIT_LO), >, 0);

    /* PTE publication without invalidate intentionally observes the cached
     * translation; changing generation then makes the new mapping visible. */
    qpci_io_writel(pdev, bar2, physical1 + 0x1000, 0xdeadbeef);
    qpci_io_writel(pdev, bar2, physical2 + 0x1000, 0xdeadbeef);
    qtest_vram_write64(pdev, bar2, l2_1, physical2 | rwx);
    ring_write_command(pdev, bar2, ring, 2, 3, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, ring + 2 * GPGPU_CMD_SIZE + 60,
                   GPGPU_CMD_FLAG_VM | 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 3);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 3);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 3);
    /* Without invalidate, any one of the eight private worker TLBs may
     * legally supply either the cached or newly walked translation. */

    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_CONTEXT_SELECT, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_START, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_PAGES, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE,
                   GPGPU_VM_INVALIDATE_RANGE);
    g_assert_cmpuint(perf_read(pdev, bar0,
                     GPGPU_REG_PERF_TLB_RANGE_INV_LO), ==, 1);
    qpci_io_writel(pdev, bar2, physical2 + 0x1000, 0xdeadbeef);
    ring_write_command(pdev, bar2, ring, 3, 4, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, ring + 3 * GPGPU_CMD_SIZE + 60,
                   GPGPU_CMD_FLAG_VM | 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 4);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 4);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 4);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, physical2 + 0x1000), ==, 0);

    /* A reserved low PTE bit must fault before instruction fetch. */
    qtest_vram_write64(pdev, bar2, l2_1, physical2 | rwx | (1ULL << 5));
    qtest_vm_program(pdev, bar0, 1, root1, 2);
    ring_write_command(pdev, bar2, ring, 4, 5, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, ring + 4 * GPGPU_CMD_SIZE + 60,
                   GPGPU_CMD_FLAG_VM | 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 5);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 5);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 5);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS) &
                    GPGPU_ERR_PAGE_FAULT, ==, GPGPU_ERR_PAGE_FAULT);
    g_assert_cmphex(qpci_io_readl(pdev, bar0,
                                 GPGPU_REG_VM_FAULT_ADDR_LO), ==, 0);
    g_assert_cmphex(qpci_io_readl(pdev, bar0,
                                 GPGPU_REG_VM_FAULT_ACCESS), ==,
                    GPGPU_VM_ACCESS_EXEC);
    qpci_io_writel(pdev, bar0, GPGPU_REG_ERROR_STATUS, UINT32_MAX);
    qpci_io_writel(pdev, bar0, GPGPU_REG_IRQ_ACK, GPGPU_IRQ_ERROR);

    /* Remove W and prove precise write-fault attribution. */
    qtest_vram_write64(pdev, bar2, l2_1, physical2 |
                       GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
                       GPGPU_VM_PTE_EXEC | GPGPU_VM_PTE_LEAF);
    qtest_vm_program(pdev, bar0, 1, root1, 3);
    ring_write_command(pdev, bar2, ring, 5, 6, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, ring + 5 * GPGPU_CMD_SIZE + 60,
                   GPGPU_CMD_FLAG_VM | 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 6);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 6);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 6);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS) &
                    GPGPU_ERR_PAGE_FAULT, ==, GPGPU_ERR_PAGE_FAULT);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_VM_FAULT_CONTEXT), ==, 1);
    g_assert_cmphex(qpci_io_readl(pdev, bar0,
                                 GPGPU_REG_VM_FAULT_ADDR_LO), ==, 0x1000);
    g_assert_cmphex(qpci_io_readl(pdev, bar0,
                                 GPGPU_REG_VM_FAULT_ACCESS), ==,
                    GPGPU_VM_ACCESS_WRITE);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_VM_FAULT_LO),
                     ==, 2);

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_vm_range_invalidate(void *obj, void *data,
                                            QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);

    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_CONTEXT_SELECT, 3);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_START, 0x20000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_PAGES, 2);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE,
                   GPGPU_VM_INVALIDATE_RANGE);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_VM_INVALIDATE_START), ==,
                     0x20000);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_VM_INVALIDATE_PAGES), ==, 2);
    g_assert_cmpuint(perf_read(pdev, bar0,
                     GPGPU_REG_PERF_TLB_RANGE_INV_LO), ==, 1);
    g_assert_cmpuint(perf_read(pdev, bar0,
                     GPGPU_REG_PERF_TLB_CTX_INV_LO), ==, 0);

    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_START, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE,
                   GPGPU_VM_INVALIDATE_RANGE);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS) &
                    GPGPU_ERR_BAD_ABI, ==, GPGPU_ERR_BAD_ABI);
    g_assert_cmpuint(perf_read(pdev, bar0,
                     GPGPU_REG_PERF_TLB_RANGE_INV_LO), ==, 1);
    qpci_iounmap(pdev, bar0);
}

static uint32_t test_f32_bits(float value)
{
    union {
        float value;
        uint32_t bits;
    } converted = { .value = value };
    return converted.bits;
}

static float test_bits_f32(uint32_t bits)
{
    union {
        uint32_t bits;
        float value;
    } converted = { .bits = bits };
    return converted.value;
}

static void fast_test_write(QPCIDevice *pdev, QPCIBar bar2,
                            uint64_t offset, const void *source,
                            size_t bytes)
{
    const uint32_t *words = source;

    g_assert_cmpuint(bytes & 3, ==, 0);
    for (size_t index = 0; index < bytes / 4; index++) {
        qpci_io_writel(pdev, bar2, offset + index * 4, words[index]);
    }
}

static void fast_test_dispatch(QPCIDevice *pdev, QPCIBar bar0,
                               uint32_t args_offset, uint32_t id,
                               uint32_t grid_x)
{
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_LO, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ARGS_LO, args_offset);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ARGS_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, grid_x);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, 32);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_SHARED_MEM_SIZE,
                   GPGPU_FAST_KERNEL_MAGIC | id);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_GLOBAL_STATUS,
                        GPGPU_STATUS_BUSY, 0);
}

static void fast_test_tiny_bounds(QPCIDevice *pdev, QPCIBar bar0,
                                  QPCIBar bar2)
{
    const uint32_t args_offset = 0x400000;
    const uint32_t input_offset = 0x410000;
    const uint32_t weight_offset = 0x420000;
    const uint32_t output_offset = 0x430000;
    const uint32_t table_offset = 0x800000;
    const uint32_t token_offset = 0x450000;
    const uint32_t value_offset = 0x460000;
    const uint32_t key_cache_offset = 0x470000;
    const uint32_t value_cache_offset = 0x500000;
    uint32_t input[1026], weight[1026], zero[1026] = { 0 };
    uint32_t args[16] = { 0 };

    for (uint32_t index = 0; index < G_N_ELEMENTS(input); index++) {
        input[index] = test_f32_bits(index ? 0.0f : 1.0f);
        weight[index] = test_f32_bits(1.0f);
    }
    fast_test_write(pdev, bar2, input_offset, input, sizeof(input));
    fast_test_write(pdev, bar2, weight_offset, weight, sizeof(weight));
    for (uint32_t dimension = 1024; dimension <= 1025; dimension++) {
        args[0] = input_offset;
        args[1] = output_offset;
        args[2] = weight_offset;
        args[3] = dimension;
        args[4] = test_f32_bits(1.0f / dimension);
        fast_test_write(pdev, bar2, output_offset, zero, sizeof(zero));
        qpci_io_writel(pdev, bar2, output_offset + dimension * 4,
                       0xdeadbeef);
        fast_test_write(pdev, bar2, args_offset, args, sizeof(args));
        fast_test_dispatch(pdev, bar0, args_offset, GPGPU_FAST_RMSNORM, 1);
        g_assert_cmpfloat_with_epsilon(
            test_bits_f32(qpci_io_readl(pdev, bar2, output_offset)),
            sqrtf((float)dimension), 0.0001f);
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     output_offset + dimension * 4),
                        ==, 0xdeadbeef);
    }

    qpci_io_writel(pdev, bar2, token_offset, 0);
    for (uint32_t dimension = 1024; dimension <= 1025; dimension++) {
        memset(args, 0, sizeof(args));
        args[0] = input_offset;
        args[1] = token_offset;
        args[2] = output_offset;
        args[3] = dimension;
        qpci_io_writel(pdev, bar2, output_offset + dimension * 4,
                       0xdeadbeef);
        fast_test_write(pdev, bar2, args_offset, args, sizeof(args));
        fast_test_dispatch(pdev, bar0, args_offset,
                           GPGPU_FAST_EMBEDDING, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, output_offset),
                        ==, input[0]);
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     output_offset + (dimension - 1) * 4),
                        ==, input[dimension - 1]);
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     output_offset + dimension * 4),
                        ==, 0xdeadbeef);
    }

    qpci_io_writel(pdev, bar2, table_offset, test_f32_bits(0.0f));
    qpci_io_writel(pdev, bar2, table_offset + 4, test_f32_bits(1.0f));
    for (uint32_t dimension = 1024; dimension <= 1026; dimension += 2) {
        memset(args, 0, sizeof(args));
        args[0] = input_offset;
        args[1] = table_offset;
        args[2] = 1;
        args[3] = dimension;
        qpci_io_writel(pdev, bar2, input_offset,
                       test_f32_bits(1.0f));
        qpci_io_writel(pdev, bar2, input_offset + (dimension / 2) * 4,
                       test_f32_bits(0.0f));
        qpci_io_writel(pdev, bar2, input_offset + dimension * 4,
                       0xdeadbeef);
        fast_test_write(pdev, bar2, args_offset, args, sizeof(args));
        fast_test_dispatch(pdev, bar0, args_offset, GPGPU_FAST_ROPE, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, input_offset),
                        ==, test_f32_bits(0.0f));
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     input_offset + (dimension / 2) * 4),
                        ==, test_f32_bits(1.0f));
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     input_offset + dimension * 4),
                        ==, 0xdeadbeef);
    }
    for (uint32_t position = 63; position <= 64; position++) {
        uint32_t row = table_offset + position * 1024 * 4;

        args[3] = 1024;
        args[4] = position;
        qpci_io_writel(pdev, bar2, row, test_f32_bits(0.0f));
        qpci_io_writel(pdev, bar2, row + 4, test_f32_bits(1.0f));
        qpci_io_writel(pdev, bar2, input_offset,
                       test_f32_bits(1.0f));
        qpci_io_writel(pdev, bar2, input_offset + 512 * 4,
                       test_f32_bits(0.0f));
        qpci_io_writel(pdev, bar2, input_offset + 1024 * 4,
                       0xdeadbeef);
        fast_test_write(pdev, bar2, args_offset, args, sizeof(args));
        fast_test_dispatch(pdev, bar0, args_offset, GPGPU_FAST_ROPE, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, input_offset),
                        ==, test_f32_bits(0.0f));
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     input_offset + 512 * 4),
                        ==, test_f32_bits(1.0f));
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     input_offset + 1024 * 4),
                        ==, 0xdeadbeef);
    }

    qpci_io_writel(pdev, bar2, value_offset, test_f32_bits(3.0f));
    for (uint32_t sequence = 64; sequence <= 65; sequence++) {
        GPGPUKVAppendArgs kv = {
            .key_input = input_offset, .value_input = value_offset,
            .key_cache = key_cache_offset,
            .value_cache = value_cache_offset,
            .current_position = sequence - 1,
            .max_sequence = sequence, .kv_heads = 1,
            .head_dimension = 1024,
        };
        uint32_t selected = (sequence - 1) * 1024 * 4;

        qpci_io_writel(pdev, bar2, input_offset,
                       test_f32_bits(2.0f));
        qpci_io_writel(pdev, bar2, key_cache_offset + selected - 4,
                       0xdeadbeef);
        qpci_io_writel(pdev, bar2, value_cache_offset + selected - 4,
                       0xdeadbeef);
        fast_test_write(pdev, bar2, args_offset, &kv, sizeof(kv));
        fast_test_dispatch(pdev, bar0, args_offset,
                           GPGPU_FAST_KV_APPEND, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     key_cache_offset + selected),
                        ==, test_f32_bits(2.0f));
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     value_cache_offset + selected),
                        ==, test_f32_bits(3.0f));
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     key_cache_offset + selected - 4),
                        ==, 0xdeadbeef);
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     value_cache_offset + selected - 4),
                        ==, 0xdeadbeef);
    }
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS), ==, 0);
}

static void fast_test_tiny_ring(QPCIDevice *pdev, QPCIBar bar0,
                                QPCIBar bar2)
{
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t ring_base = 0x580000;
    const uint32_t input_offset = 0x590000;
    const uint32_t weight_offset = 0x5a0000;
    const uint32_t args_base = 0x5b0000;
    const uint32_t output_base = 0x5c0000;
    uint32_t input[1025] = { test_f32_bits(1.0f) };
    uint32_t weight[1025];

    for (uint32_t index = 0; index < G_N_ELEMENTS(weight); index++) {
        weight[index] = test_f32_bits(1.0f);
    }
    fast_test_write(pdev, bar2, input_offset, input, sizeof(input));
    fast_test_write(pdev, bar2, weight_offset, weight, sizeof(weight));
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, ring_base);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 16);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL, GPGPU_RING_ENABLE);
    for (uint32_t index = 0; index < 12; index++) {
        uint32_t dimension = index == 9 ? 1025 : 1;
        uint32_t args_offset = args_base + index * 64;
        uint32_t output_offset = output_base + index * 0x2000;
        uint32_t args[8] = {
            input_offset, output_offset, weight_offset, dimension,
            test_f32_bits(1.0f / dimension), 0, 0, 0,
        };
        uint32_t command = ring_base + index * GPGPU_CMD_SIZE;

        fast_test_write(pdev, bar2, args_offset, args, sizeof(args));
        qpci_io_writel(pdev, bar2, output_offset, 0xdeadbeef);
        qpci_io_writel(pdev, bar2, output_offset + dimension * 4,
                       0xdeadbeef);
        ring_write_command(pdev, bar2, ring_base, index,
                           index + 1, GPGPU_CMD_VERSION);
        qpci_io_writel(pdev, bar2, command + 24, args_offset);
        qpci_io_writel(pdev, bar2, command + 56,
                       GPGPU_FAST_KERNEL_MAGIC | GPGPU_FAST_RMSNORM);
    }
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 12);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 12);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 12);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 12);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_FAST_LO), ==, 12);
    for (uint32_t index = 0; index < 12; index++) {
        uint32_t dimension = index == 9 ? 1025 : 1;
        uint32_t output_offset = output_base + index * 0x2000;

        g_assert_cmpfloat_with_epsilon(
            test_bits_f32(qpci_io_readl(pdev, bar2, output_offset)),
            sqrtf((float)dimension), 0.0001f);
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                     output_offset + dimension * 4),
                        ==, 0xdeadbeef);
    }
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS), ==, 0);
    qpci_iounmap(pdev, bar4);
}

static void fast_test_tiny_faults(QPCIDevice *pdev, QPCIBar bar0,
                                  QPCIBar bar2)
{
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t root = 0x600000;
    const uint32_t l2 = 0x601000;
    const uint32_t args_base = 0x720000;
    const uint32_t input_offset = 0x730000;
    const uint32_t weight_offset = 0x740000;
    const uint32_t output_offset = 0x750000;
    const uint32_t next_output = 0x780000;
    const uint32_t ring_base = 0x760000;
    const uint64_t read = GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF |
                          GPGPU_VM_PTE_READ;

    for (uint32_t readonly = 0; readonly < 2; readonly++) {
        uint32_t first[8] = {
            readonly ? input_offset : 0x7f0000,
            output_offset, weight_offset, 1,
            test_f32_bits(1.0f), 0, 0, 0,
        };
        uint32_t second[8] = {
            input_offset, next_output, weight_offset, 1,
            test_f32_bits(1.0f), 0, 0, 0,
        };

        qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
        qtest_vm_bootstrap_bars(pdev, bar0, bar2);
        qtest_vram_write64(pdev, bar2, root, l2 | GPGPU_VM_PTE_VALID);
        qtest_vram_write64(pdev, bar2, l2,
                          GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF |
                          GPGPU_VM_PTE_READ | GPGPU_VM_PTE_EXEC);
        qtest_vram_write64(pdev, bar2, l2 + 0x72 * 8,
                          args_base | read);
        qtest_vram_write64(pdev, bar2, l2 + 0x73 * 8,
                          input_offset | read);
        qtest_vram_write64(pdev, bar2, l2 + 0x74 * 8,
                          weight_offset | read);
        qtest_vram_write64(pdev, bar2, l2 + 0x75 * 8,
                          output_offset | read |
                          (readonly ? 0 : GPGPU_VM_PTE_WRITE));
        qtest_vram_write64(pdev, bar2, l2 + 0x78 * 8,
                          next_output | read | GPGPU_VM_PTE_WRITE);
        qtest_vram_write64(pdev, bar2, l2 + 0x7f * 8, 0);
        qtest_vm_program(pdev, bar0, 1, root, 1);
        qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL,
                       GPGPU_CTRL_ENABLE);
        qpci_io_writel(pdev, bar2, input_offset,
                       test_f32_bits(2.0f));
        qpci_io_writel(pdev, bar2, weight_offset,
                       test_f32_bits(1.0f));
        qpci_io_writel(pdev, bar2, output_offset, 0xdeadbeef);
        qpci_io_writel(pdev, bar2, next_output, 0xdeadbeef);
        fast_test_write(pdev, bar2, args_base, first, sizeof(first));
        fast_test_write(pdev, bar2, args_base + 64,
                        second, sizeof(second));
        qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, ring_base);
        qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_HI, 0);
        qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 4);
        qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL,
                       GPGPU_RING_ENABLE);
        for (uint32_t index = 0; index < 2; index++) {
            uint32_t command = ring_base + index * GPGPU_CMD_SIZE;

            ring_write_command(pdev, bar2, ring_base, index,
                               index + 1, GPGPU_CMD_VERSION);
            qpci_io_writel(pdev, bar2, command + 24,
                           args_base + index * 64);
            qpci_io_writel(pdev, bar2, command + 56,
                           GPGPU_FAST_KERNEL_MAGIC |
                           GPGPU_FAST_RMSNORM);
            qpci_io_writel(pdev, bar2, command + 60,
                           GPGPU_CMD_FLAG_VM | 1);
        }
        qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 2);
        qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 2);
        qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD,
                            UINT32_MAX, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                      GPGPU_REG_FAULT_SEQ_LO), ==, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                      GPGPU_REG_COMPLETED_SEQ_LO), ==, 0);
        g_assert_cmphex(qpci_io_readl(pdev, bar0,
                                     GPGPU_REG_ERROR_STATUS) &
                        GPGPU_ERR_KERNEL_FAULT, ==, GPGPU_ERR_KERNEL_FAULT);
        g_assert_cmphex(qpci_io_readl(pdev, bar0,
                                     GPGPU_REG_VM_FAULT_ADDR_LO), ==,
                        readonly ? output_offset : 0x7f0000);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                      GPGPU_REG_VM_FAULT_ACCESS), ==,
                         readonly ? GPGPU_VM_ACCESS_WRITE :
                                    GPGPU_VM_ACCESS_READ);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, output_offset),
                        ==, 0xdeadbeef);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, next_output),
                        ==, 0xdeadbeef);
    }
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    qtest_vm_bootstrap_bars(pdev, bar0, bar2);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    fast_test_tiny_ring(pdev, bar0, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_fast_fusion(void *obj, void *data,
                                   QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2;
    const uint32_t args_offset = 0xa000;
    const uint32_t input_offset = 0xb000;
    const uint32_t qw_offset = 0xb100;
    const uint32_t qb_offset = 0xb200;
    const uint32_t qo_offset = 0xb300;
    const uint32_t kw_offset = 0xb400;
    const uint32_t kb_offset = 0xb500;
    const uint32_t ko_offset = 0xb600;
    const uint32_t vw_offset = 0xb700;
    const uint32_t vb_offset = 0xb800;
    const uint32_t vo_offset = 0xb900;
    uint32_t input[] = { test_f32_bits(1.0f), test_f32_bits(2.0f) };
    uint32_t qw[] = { test_f32_bits(1.0f), test_f32_bits(2.0f),
                      test_f32_bits(3.0f), test_f32_bits(4.0f) };
    uint32_t qb[] = { test_f32_bits(0.5f), test_f32_bits(-0.5f) };
    uint32_t kw[] = { test_f32_bits(5.0f), test_f32_bits(6.0f) };
    uint32_t kb[] = { test_f32_bits(1.0f) };
    uint32_t vw[] = { test_f32_bits(7.0f), test_f32_bits(8.0f) };
    uint32_t vb[] = { test_f32_bits(2.0f) };
    GPGPUQKVArgs qkv = {
        .input = input_offset,
        .q_weight = qw_offset, .q_bias = qb_offset, .q_output = qo_offset,
        .k_weight = kw_offset, .k_bias = kb_offset, .k_output = ko_offset,
        .v_weight = vw_offset, .v_bias = vb_offset, .v_output = vo_offset,
        .inner_size = 2, .q_columns = 2, .kv_columns = 1,
    };

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    fast_test_write(pdev, bar2, input_offset, input, sizeof(input));
    fast_test_write(pdev, bar2, qw_offset, qw, sizeof(qw));
    fast_test_write(pdev, bar2, qb_offset, qb, sizeof(qb));
    fast_test_write(pdev, bar2, kw_offset, kw, sizeof(kw));
    fast_test_write(pdev, bar2, kb_offset, kb, sizeof(kb));
    fast_test_write(pdev, bar2, vw_offset, vw, sizeof(vw));
    fast_test_write(pdev, bar2, vb_offset, vb, sizeof(vb));
    fast_test_write(pdev, bar2, args_offset, &qkv, sizeof(qkv));
    fast_test_dispatch(pdev, bar0, args_offset, GPGPU_FAST_QKV_PROJ, 1);
    g_assert_cmpfloat(test_bits_f32(qpci_io_readl(pdev, bar2, qo_offset)),
                      ==, 7.5f);
    g_assert_cmpfloat(test_bits_f32(qpci_io_readl(pdev, bar2,
                                                  qo_offset + 4)),
                      ==, 9.5f);
    g_assert_cmpfloat(test_bits_f32(qpci_io_readl(pdev, bar2, ko_offset)),
                      ==, 18.0f);
    g_assert_cmpfloat(test_bits_f32(qpci_io_readl(pdev, bar2, vo_offset)),
                      ==, 25.0f);

    const uint32_t q_offset = 0xc000;
    const uint32_t key_offset = 0xc100;
    const uint32_t value_offset = 0xc200;
    const uint32_t scores_offset = 0xc300;
    const uint32_t output_offset = 0xc400;
    uint32_t q[] = { test_f32_bits(1.0f), test_f32_bits(0.0f) };
    uint32_t key[] = { test_f32_bits(1.0f), test_f32_bits(0.0f),
                       test_f32_bits(0.0f), test_f32_bits(1.0f) };
    uint32_t value[] = { test_f32_bits(2.0f), test_f32_bits(4.0f),
                         test_f32_bits(6.0f), test_f32_bits(8.0f) };
    GPGPUAttentionArgs attention = {
        .q = q_offset, .key_cache = key_offset,
        .value_cache = value_offset, .scores = scores_offset,
        .output = output_offset, .current_position = 1,
        .max_sequence = 2, .head_dimension = 2, .q_per_kv = 1,
        .scale_bits = test_f32_bits(1.0f),
    };
    fast_test_write(pdev, bar2, q_offset, q, sizeof(q));
    fast_test_write(pdev, bar2, key_offset, key, sizeof(key));
    fast_test_write(pdev, bar2, value_offset, value, sizeof(value));
    fast_test_write(pdev, bar2, args_offset, &attention,
                    sizeof(attention));
    fast_test_dispatch(pdev, bar0, args_offset,
                       GPGPU_FAST_ATTN_DECODE, 1);
    g_assert_cmpfloat_with_epsilon(
        test_bits_f32(qpci_io_readl(pdev, bar2, output_offset)),
        3.0757656f, 0.00001f);
    g_assert_cmpfloat_with_epsilon(
        test_bits_f32(qpci_io_readl(pdev, bar2, output_offset + 4)),
        5.0757656f, 0.00001f);

    const uint32_t key_input_offset = 0xd000;
    const uint32_t value_input_offset = 0xd100;
    const uint32_t key_cache_offset = 0xd200;
    const uint32_t value_cache_offset = 0xd300;
    uint32_t key_input[] = {
        test_f32_bits(1.0f), test_f32_bits(2.0f),
        test_f32_bits(3.0f), test_f32_bits(4.0f),
    };
    uint32_t value_input[] = {
        test_f32_bits(5.0f), test_f32_bits(6.0f),
        test_f32_bits(7.0f), test_f32_bits(8.0f),
    };
    uint32_t empty_cache[12];
    for (size_t i = 0; i < G_N_ELEMENTS(empty_cache); i++) {
        empty_cache[i] = 0xdeadbeef;
    }
    GPGPUKVAppendArgs append = {
        .key_input = key_input_offset,
        .value_input = value_input_offset,
        .key_cache = key_cache_offset,
        .value_cache = value_cache_offset,
        .current_position = 1,
        .max_sequence = 3,
        .kv_heads = 2,
        .head_dimension = 2,
    };
    fast_test_write(pdev, bar2, key_input_offset,
                    key_input, sizeof(key_input));
    fast_test_write(pdev, bar2, value_input_offset,
                    value_input, sizeof(value_input));
    fast_test_write(pdev, bar2, key_cache_offset,
                    empty_cache, sizeof(empty_cache));
    fast_test_write(pdev, bar2, value_cache_offset,
                    empty_cache, sizeof(empty_cache));
    fast_test_write(pdev, bar2, args_offset, &append, sizeof(append));
    fast_test_dispatch(pdev, bar0, args_offset,
                       GPGPU_FAST_KV_APPEND, 1);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, key_cache_offset),
                    ==, 0xdeadbeef);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, key_cache_offset + 8),
                    ==, key_input[0]);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, key_cache_offset + 12),
                    ==, key_input[1]);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, key_cache_offset + 32),
                    ==, key_input[2]);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, key_cache_offset + 36),
                    ==, key_input[3]);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, value_cache_offset + 8),
                    ==, value_input[0]);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, value_cache_offset + 12),
                    ==, value_input[1]);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, value_cache_offset + 32),
                    ==, value_input[2]);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, value_cache_offset + 36),
                    ==, value_input[3]);

    const uint32_t mlp_input_offset = 0xe000;
    const uint32_t gate_weight_offset = 0xe100;
    const uint32_t up_weight_offset = 0xe200;
    const uint32_t mlp_output_offset = 0xe300;
    uint32_t mlp_input[] = {
        test_f32_bits(1.0f), test_f32_bits(2.0f),
    };
    uint32_t gate_weight[] = {
        test_f32_bits(1.0f), test_f32_bits(2.0f),
        test_f32_bits(3.0f), test_f32_bits(4.0f),
    };
    uint32_t up_weight[] = {
        test_f32_bits(5.0f), test_f32_bits(6.0f),
        test_f32_bits(7.0f), test_f32_bits(8.0f),
    };
    GPGPUGatedMLPArgs mlp = {
        .input = mlp_input_offset,
        .gate_weight = gate_weight_offset,
        .up_weight = up_weight_offset,
        .output = mlp_output_offset,
        .rows = 1,
        .inner_size = 2,
        .columns = 2,
    };
    fast_test_write(pdev, bar2, mlp_input_offset,
                    mlp_input, sizeof(mlp_input));
    fast_test_write(pdev, bar2, gate_weight_offset,
                    gate_weight, sizeof(gate_weight));
    fast_test_write(pdev, bar2, up_weight_offset,
                    up_weight, sizeof(up_weight));
    fast_test_write(pdev, bar2, args_offset, &mlp, sizeof(mlp));
    fast_test_dispatch(pdev, bar0, args_offset,
                       GPGPU_FAST_GATED_MLP, 1);
    g_assert_cmpfloat_with_epsilon(
        test_bits_f32(qpci_io_readl(pdev, bar2, mlp_output_offset)),
        132.87883f, 0.0001f);
    g_assert_cmpfloat_with_epsilon(
        test_bits_f32(qpci_io_readl(pdev, bar2, mlp_output_offset + 4)),
        219.99002f, 0.0001f);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_COMMANDS_LO),
                     ==, 4);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_FAST_LO), ==, 4);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_MLP_FUSED_LO),
                     ==, 1);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_VRAM_SAVED_LO),
                     ==, 32);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS),
                    ==, 0);

    qpci_io_writel(pdev, bar0, GPGPU_REG_FAST_PERF_SELECT,
                   GPGPU_FAST_OP_QKV);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_CALLS_LO), ==, 1);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_WEIGHT_BYTES_LO), ==, 48);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_WRITE_BYTES_LO), ==, 16);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_EXEC_NS_LO), >, 0);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_VM_CHECK_NS_LO), >, 0);

    qpci_io_writel(pdev, bar0, GPGPU_REG_FAST_PERF_SELECT,
                   GPGPU_FAST_OP_ATTENTION);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_CALLS_LO), ==, 1);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_WEIGHT_BYTES_LO), ==, 0);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_WRITE_BYTES_LO), ==, 32);

    qpci_io_writel(pdev, bar0, GPGPU_REG_FAST_PERF_SELECT,
                   GPGPU_FAST_OP_GATED_MLP);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_CALLS_LO), ==, 1);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_WEIGHT_BYTES_LO), ==, 32);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_WRITE_BYTES_LO), ==, 8);

    uint64_t hits_before = perf_read(pdev, bar0,
                                     GPGPU_REG_FAST_MAP_HIT_LO);
    uint64_t misses_before = perf_read(pdev, bar0,
                                       GPGPU_REG_FAST_MAP_MISS_LO);
    g_assert_cmpuint(hits_before, >, 0);
    g_assert_cmpuint(misses_before, >, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_FAST_MAP_ENTRIES), >, 0);

    fast_test_write(pdev, bar2, args_offset, &qkv, sizeof(qkv));
    fast_test_dispatch(pdev, bar0, args_offset, GPGPU_FAST_QKV_PROJ, 1);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_FAST_MAP_HIT_LO),
                     >, hits_before);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_FAST_MAP_MISS_LO),
                     ==, misses_before);

    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_CONTEXT_SELECT, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_START, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_PAGES, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE,
                   GPGPU_VM_INVALIDATE_RANGE);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_MAP_INVALIDATE_LO), >, 0);
    fast_test_dispatch(pdev, bar0, args_offset, GPGPU_FAST_QKV_PROJ, 1);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_FAST_MAP_MISS_LO),
                     >, misses_before);
    qpci_io_writel(pdev, bar0, GPGPU_REG_FAST_PERF_SELECT,
                   GPGPU_FAST_OP_QKV);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_CALLS_LO), ==, 3);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_WEIGHT_BYTES_LO), ==, 144);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAST_PERF_WRITE_BYTES_LO), ==, 48);

    /* Exercise the real 64-column AVX2 tile and the persistent worker pool,
     * not only the tiny scalar fusion examples above.  All operands are
     * binary fractions, so the reference result is bit-exact while still
     * covering 513 ordered inner-dimension updates per output column. */
    const uint32_t gemv_a_offset = 0x200000;
    const uint32_t gemv_b_offset = 0x210000;
    const uint32_t gemv_bias_offset = 0x320000;
    const uint32_t gemv_output_offset = 0x321000;
    const uint32_t gemv_inner = 513;
    const uint32_t gemv_columns = 512;
    float *gemv_a = g_new(float, gemv_inner);
    float *gemv_b = g_new(float, (size_t)gemv_inner * gemv_columns);
    float *gemv_bias = g_new(float, gemv_columns);
    uint32_t gemv_args[8] = {
        gemv_a_offset, gemv_b_offset, gemv_output_offset, 1,
        gemv_inner, gemv_columns, gemv_bias_offset, 0,
    };

    for (uint32_t inner = 0; inner < gemv_inner; inner++) {
        gemv_a[inner] = ((int32_t)(inner % 17) - 8) * (1.0f / 32.0f);
        for (uint32_t column = 0; column < gemv_columns; column++) {
            gemv_b[(size_t)inner * gemv_columns + column] =
                ((int32_t)((inner * 13 + column * 7) % 29) - 14) *
                (1.0f / 64.0f);
        }
    }
    for (uint32_t column = 0; column < gemv_columns; column++) {
        gemv_bias[column] =
            ((int32_t)(column % 11) - 5) * (1.0f / 128.0f);
    }
    fast_test_write(pdev, bar2, gemv_a_offset, gemv_a,
                    (size_t)gemv_inner * sizeof(*gemv_a));
    fast_test_write(pdev, bar2, gemv_b_offset, gemv_b,
                    (size_t)gemv_inner * gemv_columns * sizeof(*gemv_b));
    fast_test_write(pdev, bar2, gemv_bias_offset, gemv_bias,
                    (size_t)gemv_columns * sizeof(*gemv_bias));
    fast_test_write(pdev, bar2, args_offset, gemv_args, sizeof(gemv_args));
    fast_test_dispatch(pdev, bar0, args_offset, GPGPU_FAST_GEMM_BIAS,
                       gemv_columns / 32);
    for (uint32_t column = 0; column < gemv_columns; column++) {
        volatile float sum = 0.0f;

        for (uint32_t inner = 0; inner < gemv_inner; inner++) {
            volatile float product = gemv_a[inner] *
                gemv_b[(size_t)inner * gemv_columns + column];
            sum = sum + product;
        }
        sum = sum + gemv_bias[column];
        g_assert_cmphex(qpci_io_readl(pdev, bar2,
                                      gemv_output_offset + column * 4),
                        ==, test_f32_bits(sum));
    }
    g_free(gemv_a);
    g_free(gemv_b);
    g_free(gemv_bias);

    /* Reset retains the per-card Fast execution view but invalidates its
     * previous VM/cache generation.  A new valid dispatch must still run. */
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    qtest_vm_bootstrap_bars(pdev, bar0, bar2);
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    fast_test_write(pdev, bar2, input_offset, input, sizeof(input));
    fast_test_write(pdev, bar2, qw_offset, qw, sizeof(qw));
    fast_test_write(pdev, bar2, qb_offset, qb, sizeof(qb));
    fast_test_write(pdev, bar2, kw_offset, kw, sizeof(kw));
    fast_test_write(pdev, bar2, kb_offset, kb, sizeof(kb));
    fast_test_write(pdev, bar2, vw_offset, vw, sizeof(vw));
    fast_test_write(pdev, bar2, vb_offset, vb, sizeof(vb));
    fast_test_write(pdev, bar2, args_offset, &qkv, sizeof(qkv));
    fast_test_dispatch(pdev, bar0, args_offset, GPGPU_FAST_QKV_PROJ, 1);
    g_assert_cmpfloat(test_bits_f32(qpci_io_readl(pdev, bar2, qo_offset)),
                      ==, 7.5f);
    g_assert_cmpfloat(test_bits_f32(qpci_io_readl(pdev, bar2, ko_offset)),
                      ==, 18.0f);
    g_assert_cmpfloat(test_bits_f32(qpci_io_readl(pdev, bar2, vo_offset)),
                      ==, 25.0f);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_FAST_LO), ==, 1);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS), ==, 0);

    fast_test_tiny_bounds(pdev, bar0, bar2);
    fast_test_tiny_ring(pdev, bar0, bar2);
    fast_test_tiny_faults(pdev, bar0, bar2);

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
}

static void gpgpu_test_perf_counters(void *obj, void *data,
                                     QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar4;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar4 = qpci_iomap(pdev, 4, NULL);
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_ERRORS_LO), ==, 0);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_DOORBELLS_LO),
                     ==, 0);

    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_ERRORS_LO), ==, 1);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_DOORBELLS_LO),
                     ==, 1);

    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_ERRORS_LO), ==, 1);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_DOORBELLS_LO),
                     ==, 1);

    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_ERRORS_LO), ==, 0);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_DOORBELLS_LO),
                     ==, 0);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_kernel_exec(void *obj, void *data, QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2;
    uint32_t val;
    uint32_t num_threads = 8;  /* 测试 8 个线程 */

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);

    /* 1. 使能设备 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);

    /* 2. 上传内核代码到 VRAM (地址 0x0000) */
    for (size_t i = 0; i < sizeof(simple_kernel) / sizeof(simple_kernel[0]); i++) {
        qpci_io_writel(pdev, bar2, i * 4, simple_kernel[i]);
    }

    /* 3. 清零输出区域 (地址 0x1000) */
    for (uint32_t i = 0; i < num_threads; i++) {
        qpci_io_writel(pdev, bar2, 0x1000 + i * 4, 0xDEADBEEF);
    }

    /* 4. 配置内核参数 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_LO, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_HI, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, num_threads);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);

    /* 5. 触发内核执行 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_GLOBAL_STATUS,
                        GPGPU_STATUS_BUSY, 0);

    /* 6. 检查执行完成 (设备不再忙) */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmpuint(val & GPGPU_STATUS_READY, ==, GPGPU_STATUS_READY);

    /* 7. 验证输出结果: C[i] 应该等于 i */
    for (uint32_t i = 0; i < num_threads; i++) {
        val = qpci_io_readl(pdev, bar2, 0x1000 + i * 4); 
        g_assert_cmpuint(val, ==, i);
    }

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
}

/* Store the encoded mhartid at output[mhartid].  Because mhartid contains the
 * linear block in bits 31:13 and the warp/lane coordinate in bits 12:0, this
 * one kernel catches lost/duplicated work across blocks, full warps, and a
 * partial final warp without requiring atomics in the guest kernel. */
static const uint32_t warp_worker_kernel[] = {
    0xF1402373,  /* csrrs x6, mhartid, x0 */
    0x00231413,  /* slli  x8, x6, 2       */
    0x00001E37,  /* lui   x28, 1          */
    0x008E0E33,  /* add   x28, x28, x8    */
    0x006E2023,  /* sw    x6, 0(x28)      */
    0x00100073,  /* ebreak                */
};

static void warp_worker_dispatch(QPCIDevice *pdev, QPCIBar bar0,
                                 uint32_t workers, uint32_t grid_x,
                                 uint32_t block_x)
{
    qpci_io_writel(pdev, bar0, GPGPU_REG_WARP_WORKERS, workers);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_WARP_WORKERS),
                     ==, workers);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_LO, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ARGS_LO, 0x800);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ARGS_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, grid_x);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, block_x);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_SHARED_MEM_SIZE, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_GLOBAL_STATUS,
                        GPGPU_STATUS_BUSY, 0);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS) &
                    GPGPU_STATUS_READY, ==, GPGPU_STATUS_READY);
}

static void gpgpu_test_warp_workers(void *obj, void *data,
                                    QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t grid_x = 4;
    const uint32_t block_x = 65;

    qpci_device_enable(pdev);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_WARP_WORKERS),
                     ==, GPGPU_WARP_WORKERS_DEFAULT);
    qpci_io_writel(pdev, bar0, GPGPU_REG_WARP_WORKERS, 3);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_WARP_WORKERS),
                     ==, GPGPU_WARP_WORKERS_DEFAULT);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS) &
                    GPGPU_ERR_BAD_ABI, ==, GPGPU_ERR_BAD_ABI);
    qpci_io_writel(pdev, bar0, GPGPU_REG_ERROR_STATUS, GPGPU_ERR_BAD_ABI);
    qpci_io_writel(pdev, bar0, GPGPU_REG_IRQ_ACK, GPGPU_IRQ_ERROR);

    for (size_t i = 0; i < G_N_ELEMENTS(warp_worker_kernel); i++) {
        qpci_io_writel(pdev, bar2, i * 4, warp_worker_kernel[i]);
    }
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);

    for (uint32_t block = 0; block < grid_x; block++) {
        for (uint32_t thread = 0; thread < block_x; thread++) {
            uint32_t mhartid = (block << 13) | thread;
            qpci_io_writel(pdev, bar2, 0x1000 + (uint64_t)mhartid * 4,
                           0xdeadbeef);
        }
    }
    warp_worker_dispatch(pdev, bar0, 8, grid_x, block_x);
    for (uint32_t block = 0; block < grid_x; block++) {
        for (uint32_t thread = 0; thread < block_x; thread++) {
            uint32_t mhartid = (block << 13) | thread;
            g_assert_cmphex(qpci_io_readl(
                pdev, bar2, 0x1000 + (uint64_t)mhartid * 4), ==, mhartid);
        }
    }

    /* A multi-worker batch is still exactly one device command completion:
     * workers never advance ring.head, completed_seq, or IRQ state. */
    qpci_io_writel(pdev, bar0, GPGPU_REG_WARP_WORKERS, 8);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, 0x400);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 4);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL, GPGPU_RING_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_IRQ_ENABLE,
                   GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR);
    ring_write_command(pdev, bar2, 0x400, 0, 1, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, 0x400 + 32, grid_x);
    qpci_io_writel(pdev, bar2, 0x400 + 44, block_x);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 1);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_IRQ_STATUS) &
                    GPGPU_IRQ_KERNEL_DONE, ==, GPGPU_IRQ_KERNEL_DONE);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_IRQ_STATUS) &
                    GPGPU_IRQ_ERROR, ==, 0);

    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_PERF_WARP_BATCHES_LO), ==, 2);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_PERF_WARP_JOBS_LO), ==, 24);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_PERF_SIMT_INSNS_LO), >, 0);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_PERF_LANE_INSNS_LO), >, 0);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_PERF_WORKER_BUSY_NS_LO), >, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_PERF_MAX_PARALLEL), >=, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_PERF_MAX_PARALLEL), <=, 8);

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

/*
 * 测试 14: 浮点内核执行测试
 * 验证 RV32F 浮点指令能正确执行
 *
 * Kernel 功能: output[tid] = (int)(tid * 2.0 + 1.0)
 * 期望结果: 0→1, 1→3, 2→5, 3→7, ...
 */
static const uint32_t fp_kernel[] = {
    0xF1402373,  /* csrrs  x6, mhartid, x0    ; x6 = mhartid */
    0x01F37313,  /* andi   x6, x6, 0x1F       ; x6 = tid */
    0xD00300D3,  /* fcvt.s.w f1, x6            ; f1 = (float)tid */
    0x00200493,  /* addi   x9, x0, 2           ; x9 = 2 */
    0xD0048153,  /* fcvt.s.w f2, x9            ; f2 = 2.0 */
    0x00100493,  /* addi   x9, x0, 1           ; x9 = 1 */
    0xD00481D3,  /* fcvt.s.w f3, x9            ; f3 = 1.0 */
    0x10208253,  /* fmul.s f4, f1, f2          ; f4 = tid * 2.0 */
    0x003202D3,  /* fadd.s f5, f4, f3          ; f5 = tid * 2.0 + 1.0 */
    0xC00293D3,  /* fcvt.w.s x7, f5, RTZ       ; x7 = (int)result */
    0x00231413,  /* slli   x8, x6, 2           ; x8 = tid * 4 */
    0x00001E37,  /* lui    x28, 1              ; x28 = 0x1000 */
    0x008E0E33,  /* add    x28, x28, x8        ; x28 = &output[tid] */
    0x007E2023,  /* sw     x7, 0(x28)          ; output[tid] = result */
    0x00100073,  /* ebreak                     ; stop */
};

static void gpgpu_test_fp_kernel_exec(void *obj, void *data,
                                       QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2;
    uint32_t val;
    uint32_t num_threads = 8;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);

    /* 1. 使能设备 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);

    /* 2. 上传内核代码到 VRAM (地址 0x0000) */
    for (size_t i = 0; i < sizeof(fp_kernel) / sizeof(fp_kernel[0]); i++) {
        qpci_io_writel(pdev, bar2, i * 4, fp_kernel[i]);
    }

    /* 3. 清零输出区域 (地址 0x1000) */
    for (uint32_t i = 0; i < num_threads; i++) {
        qpci_io_writel(pdev, bar2, 0x1000 + i * 4, 0xDEADBEEF);
    }

    /* 4. 配置内核参数 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_LO, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_HI, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, num_threads);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);

    /* 5. 触发内核执行 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_GLOBAL_STATUS,
                        GPGPU_STATUS_BUSY, 0);

    /* 6. 检查执行完成 */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmpuint(val & GPGPU_STATUS_READY, ==, GPGPU_STATUS_READY);

    /* 7. 验证输出结果: output[i] == 2*i + 1 */
    for (uint32_t i = 0; i < num_threads; i++) {
        val = qpci_io_readl(pdev, bar2, 0x1000 + i * 4);
        g_assert_cmpuint(val, ==, 2 * i + 1);
    }

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
}

/*
 * 测试 15: 低精度浮点转换指令测试
 * 验证 BF16 和 FP8-E4M3 往返转换精度
 *
 * Kernel: 对每个线程:
 *   BF16 round-trip:  42 → f32 → bf16 → f32 → int  (期望 42)
 *   E4M3 round-trip:   2 → f32 → e4m3 → f32 → int  (期望 2)
 *   output[tid*2]   = bf16 结果
 *   output[tid*2+1] = e4m3 结果
 */
static const uint32_t lp_convert_kernel[] = {
    0xF1402373,  /* csrrs  x6, mhartid, x0    ; x6 = mhartid           */
    0x01F37313,  /* andi   x6, x6, 0x1F       ; x6 = tid               */

    /* BF16 round-trip: 42 → f32 → bf16 → f32 → int */
    0x02A00493,  /* addi   x9, x0, 42         ; x9 = 42                */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = 42.0             */
    0x44108153,  /* fcvt.bf16.s f2, f1         ; f2[15:0] = bf16(42.0) */
    0x440101D3,  /* fcvt.s.bf16 f3, f2         ; f3 = f32(bf16)        */
    0xC0019553,  /* fcvt.w.s x10, f3, rtz      ; x10 = (int)f3 = 42   */

    /* E4M3 round-trip: 2 → f32 → e4m3 → f32 → int */
    0x00200493,  /* addi   x9, x0, 2          ; x9 = 2                 */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = 2.0              */
    0x48108153,  /* fcvt.e4m3.s f2, f1         ; f2[7:0] = e4m3(2.0)  */
    0x480101D3,  /* fcvt.s.e4m3 f3, f2         ; f3 = f32(e4m3(2.0))  */
    0xC00195D3,  /* fcvt.w.s x11, f3, rtz      ; x11 = (int)f3 = 2    */

    /* Store: output[tid*2]=x10, output[tid*2+1]=x11 */
    0x00331413,  /* slli   x8, x6, 3          ; x8 = tid * 8           */
    0x00001E37,  /* lui    x28, 1             ; x28 = 0x1000            */
    0x008E0E33,  /* add    x28, x28, x8       ; x28 = &output[tid*2]   */
    0x00AE2023,  /* sw     x10, 0(x28)        ; output[tid*2] = 42     */
    0x00BE2223,  /* sw     x11, 4(x28)        ; output[tid*2+1] = 2    */
    0x00100073,  /* ebreak                    ; stop                    */
};

static void gpgpu_test_lp_convert(void *obj, void *data,
                                   QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2;
    uint32_t val;
    uint32_t num_threads = 4;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);

    /* 1. 使能设备 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);

    /* 2. 上传内核代码到 VRAM */
    for (size_t i = 0; i < sizeof(lp_convert_kernel) /
                            sizeof(lp_convert_kernel[0]); i++) {
        qpci_io_writel(pdev, bar2, i * 4, lp_convert_kernel[i]);
    }

    /* 3. 清零输出区域 (tid*2 个 uint32, 即 num_threads*2) */
    for (uint32_t i = 0; i < num_threads * 2; i++) {
        qpci_io_writel(pdev, bar2, 0x1000 + i * 4, 0xDEADBEEF);
    }

    /* 4. 配置内核参数 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_LO, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_HI, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, num_threads);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);

    /* 5. 触发内核执行 */
    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_GLOBAL_STATUS,
                        GPGPU_STATUS_BUSY, 0);

    /* 6. 检查执行完成 */
    val = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmpuint(val & GPGPU_STATUS_READY, ==, GPGPU_STATUS_READY);

    /* 7. 验证输出结果 */
    for (uint32_t i = 0; i < num_threads; i++) {
        /* BF16 round-trip: 42 → bf16 → f32 → 42 */
        val = qpci_io_readl(pdev, bar2, 0x1000 + i * 8);
        g_assert_cmpuint(val, ==, 42);

        /* E4M3 round-trip: 2 → e4m3 → f32 → 2 */
        val = qpci_io_readl(pdev, bar2, 0x1000 + i * 8 + 4);
        g_assert_cmpuint(val, ==, 2);
    }

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
}

/*
 * 测试 16: E5M2/E2M1 格式覆盖 + 负数测试
 * 验证 E5M2 / E2M1 往返转换，以及 BF16/E4M3 负数转换
 *
 * output[0] = e5m2  round-trip(4)   → 4
 * output[1] = e2m1  round-trip(2)   → 2
 * output[2] = bf16  round-trip(-3)  → -3
 * output[3] = e4m3  round-trip(-2)  → -2
 */
static const uint32_t lp_convert_e5m2_e2m1_kernel[] = {
    0xF1402373,  /* csrrs  x6, mhartid, x0    ; x6 = mhartid           */
    0x01F37313,  /* andi   x6, x6, 0x1F       ; x6 = tid               */

    /* E5M2 round-trip: 4 → f32 → e5m2 → f32 → int */
    0x00400493,  /* addi   x9, x0, 4          ; x9 = 4                  */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = 4.0              */
    0x48308153,  /* fcvt.e5m2.s f2, f1         ; f2 = e5m2(4.0)        */
    0x482101D3,  /* fcvt.s.e5m2 f3, f2         ; f3 = f32(e5m2)        */
    0xC0019553,  /* fcvt.w.s x10, f3, rtz      ; x10 = 4               */

    /* E2M1 round-trip: 2 → f32 → e2m1 → f32 → int */
    0x00200493,  /* addi   x9, x0, 2          ; x9 = 2                  */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = 2.0              */
    0x4C108153,  /* fcvt.e2m1.s f2, f1         ; f2 = e2m1(2.0)        */
    0x4C0101D3,  /* fcvt.s.e2m1 f3, f2         ; f3 = f32(e2m1)        */
    0xC00195D3,  /* fcvt.w.s x11, f3, rtz      ; x11 = 2               */

    /* BF16 round-trip: -3 → f32 → bf16 → f32 → int */
    0xFFD00493,  /* addi   x9, x0, -3         ; x9 = -3                 */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = -3.0             */
    0x44108153,  /* fcvt.bf16.s f2, f1         ; f2 = bf16(-3.0)        */
    0x440101D3,  /* fcvt.s.bf16 f3, f2         ; f3 = f32(bf16)         */
    0xC0019653,  /* fcvt.w.s x12, f3, rtz      ; x12 = -3              */

    /* E4M3 round-trip: -2 → f32 → e4m3 → f32 → int */
    0xFFE00493,  /* addi   x9, x0, -2         ; x9 = -2                 */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = -2.0             */
    0x48108153,  /* fcvt.e4m3.s f2, f1         ; f2 = e4m3(-2.0)       */
    0x480101D3,  /* fcvt.s.e4m3 f3, f2         ; f3 = f32(e4m3)        */
    0xC00196D3,  /* fcvt.w.s x13, f3, rtz      ; x13 = -2              */

    /* Store 4 results: tid * 16 offset */
    0x00431413,  /* slli   x8, x6, 4          ; x8 = tid * 16           */
    0x00001E37,  /* lui    x28, 1             ; x28 = 0x1000             */
    0x008E0E33,  /* add    x28, x28, x8       ; x28 = base + offset     */
    0x00AE2023,  /* sw     x10, 0(x28)        ; output[0] = 4           */
    0x00BE2223,  /* sw     x11, 4(x28)        ; output[1] = 2           */
    0x00CE2423,  /* sw     x12, 8(x28)        ; output[2] = -3          */
    0x00DE2623,  /* sw     x13, 12(x28)       ; output[3] = -2          */
    0x00100073,  /* ebreak                    ; stop                     */
};

static void gpgpu_test_lp_convert_e5m2_e2m1(void *obj, void *data,
                                              QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2;
    uint32_t val;
    uint32_t num_threads = 1;
    int32_t expected[] = { 4, 2, -3, -2 };

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);

    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);

    for (size_t i = 0; i < sizeof(lp_convert_e5m2_e2m1_kernel) /
                            sizeof(lp_convert_e5m2_e2m1_kernel[0]); i++) {
        qpci_io_writel(pdev, bar2, i * 4, lp_convert_e5m2_e2m1_kernel[i]);
    }

    for (uint32_t i = 0; i < 4; i++) {
        qpci_io_writel(pdev, bar2, 0x1000 + i * 4, 0xDEADBEEF);
    }

    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_LO, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_HI, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, num_threads);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);

    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_GLOBAL_STATUS,
                        GPGPU_STATUS_BUSY, 0);

    val = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmpuint(val & GPGPU_STATUS_READY, ==, GPGPU_STATUS_READY);

    for (int i = 0; i < 4; i++) {
        val = qpci_io_readl(pdev, bar2, 0x1000 + i * 4);
        g_assert_cmpint((int32_t)val, ==, expected[i]);
    }

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
}

/*
 * 测试 17: 零值、溢出饱和、Inf 饱和测试
 * 验证零值正确转换、超出格式范围的值被饱和到最大值、Inf 也被饱和
 *
 * output[0] = e4m3 round-trip(0)    → 0
 * output[1] = e2m1 round-trip(0)    → 0
 * output[2] = e2m1 round-trip(100)  → 6   (E2M1 max, saturated)
 * output[3] = e4m3 round-trip(1000) → 448 (E4M3 max, saturated)
 * output[4] = e4m3(+Inf)           → 448 (Inf → E4M3 max, saturated)
 */
static const uint32_t lp_convert_saturate_kernel[] = {
    0xF1402373,  /* csrrs  x6, mhartid, x0    ; x6 = mhartid           */
    0x01F37313,  /* andi   x6, x6, 0x1F       ; x6 = tid               */

    /* E4M3 round-trip: 0 → f32 → e4m3 → f32 → int */
    0x00000493,  /* addi   x9, x0, 0          ; x9 = 0                  */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = 0.0              */
    0x48108153,  /* fcvt.e4m3.s f2, f1         ; f2 = e4m3(0.0)        */
    0x480101D3,  /* fcvt.s.e4m3 f3, f2         ; f3 = f32(e4m3)        */
    0xC0019553,  /* fcvt.w.s x10, f3, rtz      ; x10 = 0               */

    /* E2M1 round-trip: 0 → f32 → e2m1 → f32 → int */
    0x00000493,  /* addi   x9, x0, 0          ; x9 = 0                  */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = 0.0              */
    0x4C108153,  /* fcvt.e2m1.s f2, f1         ; f2 = e2m1(0.0)        */
    0x4C0101D3,  /* fcvt.s.e2m1 f3, f2         ; f3 = f32(e2m1)        */
    0xC00195D3,  /* fcvt.w.s x11, f3, rtz      ; x11 = 0               */

    /* E2M1 round-trip: 100 → saturate → 6 */
    0x06400493,  /* addi   x9, x0, 100        ; x9 = 100                */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = 100.0            */
    0x4C108153,  /* fcvt.e2m1.s f2, f1         ; f2 = e2m1(100.0) sat  */
    0x4C0101D3,  /* fcvt.s.e2m1 f3, f2         ; f3 = 6.0              */
    0xC0019653,  /* fcvt.w.s x12, f3, rtz      ; x12 = 6               */

    /* E4M3 round-trip: 1000 → saturate → 448 */
    0x3E800493,  /* addi   x9, x0, 1000       ; x9 = 1000              */
    0xD00480D3,  /* fcvt.s.w  f1, x9           ; f1 = 1000.0           */
    0x48108153,  /* fcvt.e4m3.s f2, f1         ; f2 = e4m3(1000) sat   */
    0x480101D3,  /* fcvt.s.e4m3 f3, f2         ; f3 = 448.0            */
    0xC00196D3,  /* fcvt.w.s x13, f3, rtz      ; x13 = 448             */

    /* E4M3 of +Inf → saturate → 448 */
    0x7F8004B7,  /* lui    x9, 0x7F800        ; x9 = 0x7F800000 (+Inf) */
    0xF00480D3,  /* fmv.w.x f1, x9            ; f1 = +Inf              */
    0x48108153,  /* fcvt.e4m3.s f2, f1         ; f2 = e4m3(Inf) sat    */
    0x480101D3,  /* fcvt.s.e4m3 f3, f2         ; f3 = 448.0            */
    0xC0019753,  /* fcvt.w.s x14, f3, rtz      ; x14 = 448             */

    /* Store 5 results: tid * 20 offset (tid=0 → base=0x1000) */
    0x00001E37,  /* lui    x28, 1             ; x28 = 0x1000             */
    0x00AE2023,  /* sw     x10, 0(x28)        ; output[0] = 0           */
    0x00BE2223,  /* sw     x11, 4(x28)        ; output[1] = 0           */
    0x00CE2423,  /* sw     x12, 8(x28)        ; output[2] = 6           */
    0x00DE2623,  /* sw     x13, 12(x28)       ; output[3] = 448         */
    0x00EE2823,  /* sw     x14, 16(x28)       ; output[4] = 448         */
    0x00100073,  /* ebreak                    ; stop                     */
};

static void gpgpu_test_lp_convert_saturate(void *obj, void *data,
                                            QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0, bar2;
    uint32_t val;
    uint32_t num_threads = 1;
    int32_t expected[] = { 0, 0, 6, 448, 448 };
    int num_results = 5;

    qpci_device_enable(pdev);
    bar0 = qpci_iomap(pdev, 0, NULL);
    bar2 = qpci_iomap(pdev, 2, NULL);

    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);

    for (size_t i = 0; i < sizeof(lp_convert_saturate_kernel) /
                            sizeof(lp_convert_saturate_kernel[0]); i++) {
        qpci_io_writel(pdev, bar2, i * 4, lp_convert_saturate_kernel[i]);
    }

    for (int i = 0; i < num_results; i++) {
        qpci_io_writel(pdev, bar2, 0x1000 + i * 4, 0xDEADBEEF);
    }

    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_LO, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_HI, 0x0000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, num_threads);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);

    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_GLOBAL_STATUS,
                        GPGPU_STATUS_BUSY, 0);

    val = qpci_io_readl(pdev, bar0, GPGPU_REG_GLOBAL_STATUS);
    g_assert_cmpuint(val & GPGPU_STATUS_READY, ==, GPGPU_STATUS_READY);

    for (int i = 0; i < num_results; i++) {
        val = qpci_io_readl(pdev, bar2, 0x1000 + i * 4);
        g_assert_cmpint((int32_t)val, ==, expected[i]);
    }

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
}

/* The scheduler group is intentionally separate from the historical 17
 * device checks.  These cases drive real RV32 instructions through BAR2 and
 * assert the model-cycle counters exposed by ABI v10. */
typedef enum SimtSchedulerCase {
    SIMT_MODEL_ABI,
    SIMT_ZERO_LATENCY,
    SIMT_SLOT_REUSE,
    SIMT_LOAD_INDEPENDENT,
    SIMT_MIN_PC_BLOCK,
    SIMT_RAW,
    SIMT_WAW,
    SIMT_X0_F0,
    SIMT_LOAD_WIDTHS,
    SIMT_CROSS_PAGE,
    SIMT_MULTI_LOAD,
    SIMT_QUEUE_FULL,
    SIMT_BRANCH_JALR_STORE,
    SIMT_FMADD_SELECTOR,
    SIMT_SHUFFLE,
    SIMT_DIVERGENCE,
    SIMT_ISSUE_VALUE,
    SIMT_FAULT_CLEAN,
    SIMT_RING_ONCE,
    SIMT_PERF_DETERMINISM,
    SIMT_RESIDENT_MODEL,
} SimtSchedulerCase;

#define RV_I(imm, rs1, f3, rd, op) \
    ((((uint32_t)(imm) & 0xfffU) << 20) | ((uint32_t)(rs1) << 15) | \
     ((uint32_t)(f3) << 12) | ((uint32_t)(rd) << 7) | (op))
#define RV_R(f7, rs2, rs1, f3, rd, op) \
    (((uint32_t)(f7) << 25) | ((uint32_t)(rs2) << 20) | \
     ((uint32_t)(rs1) << 15) | ((uint32_t)(f3) << 12) | \
     ((uint32_t)(rd) << 7) | (op))
#define RV_S(imm, rs2, rs1, f3) \
    ((((uint32_t)(imm) & 0xfe0U) << 20) | ((uint32_t)(rs2) << 20) | \
     ((uint32_t)(rs1) << 15) | ((uint32_t)(f3) << 12) | \
     (((uint32_t)(imm) & 0x1fU) << 7) | 0x23U)
#define RV_B(imm, rs2, rs1, f3) \
    ((((uint32_t)(imm) & 0x1000U) << 19) | \
     (((uint32_t)(imm) & 0x7e0U) << 20) | ((uint32_t)(rs2) << 20) | \
     ((uint32_t)(rs1) << 15) | ((uint32_t)(f3) << 12) | \
     (((uint32_t)(imm) & 0x1eU) << 7) | \
     (((uint32_t)(imm) & 0x800U) >> 4) | 0x63U)
#define RV_J(imm, rd) \
    ((((uint32_t)(imm) & 0x100000U) << 11) | \
     ((uint32_t)(imm) & 0xff000U) | \
     (((uint32_t)(imm) & 0x800U) << 9) | \
     (((uint32_t)(imm) & 0x7feU) << 20) | ((uint32_t)(rd) << 7) | 0x6fU)

static void simt_upload(QPCIDevice *pdev, QPCIBar bar2,
                        const uint32_t *program, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        qpci_io_writel(pdev, bar2, i * 4, program[i]);
    }
}

static void simt_dispatch(QPCIDevice *pdev, QPCIBar bar0,
                          uint32_t args, uint32_t grid_x, uint32_t block_x)
{
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_LO, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ADDR_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ARGS_LO, args);
    qpci_io_writel(pdev, bar0, GPGPU_REG_KERNEL_ARGS_HI, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_X, grid_x);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GRID_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_X, block_x);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Y, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_BLOCK_DIM_Z, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_SHARED_MEM_SIZE, 0);
    qpci_io_writel(pdev, bar0, GPGPU_REG_DISPATCH, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_GLOBAL_STATUS,
                        GPGPU_STATUS_BUSY, 0);
}

static void simt_run_load_chain(QPCIDevice *pdev, QPCIBar bar0,
                                QPCIBar bar2)
{
    const uint32_t program[] = {
        RV_I(0, 10, 2, 5, 0x03),       /* lw x5, 0(x10) */
        RV_I(7, 0, 0, 6, 0x13),        /* independent addi */
        RV_R(0, 6, 5, 0, 7, 0x33),     /* RAW on x5 */
        RV_S(4, 7, 10, 2),             /* sw result */
        0x00100073,
    };

    simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
    qpci_io_writel(pdev, bar2, 0x4000, 35);
    qpci_io_writel(pdev, bar2, 0x4004, 0xdeadbeef);
    simt_dispatch(pdev, bar0, 0x4000, 1, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 42);
}

static void simt_run_resident_workload(QPCIDevice *pdev, QPCIBar bar0,
                                       QPCIBar bar2)
{
    const uint32_t program[] = {
        RV_I(0, 10, 2, 5, 0x03),
        RV_R(0, 0, 5, 0, 6, 0x33),
        RV_S(4, 6, 10, 2),
        0x00100073,
    };

    simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
    qpci_io_writel(pdev, bar2, 0x4000, 19);
    simt_dispatch(pdev, bar0, 0x4000, 16, 1);
}

static const uint32_t simt_model_counters[] = {
    GPGPU_REG_DISPATCH_SIM_CYCLES_LO,
    GPGPU_REG_SM_CYCLES_SUM_LO,
    GPGPU_REG_IDLE_CYCLES_SUM_LO,
    GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO,
    GPGPU_REG_LOAD_ISSUES_LO,
    GPGPU_REG_LOAD_COMPLETIONS_LO,
    GPGPU_REG_WARP_SWITCHES_LO,
    GPGPU_REG_RESIDENT_WARPS_PEAK_LO,
    GPGPU_REG_PENDING_LOADS_PEAK_LO,
};

static void simt_read_model_counters(QPCIDevice *pdev, QPCIBar bar0,
                                     uint64_t values[])
{
    for (size_t i = 0; i < G_N_ELEMENTS(simt_model_counters); i++) {
        values[i] = perf_read(pdev, bar0, simt_model_counters[i]);
    }
}

static void managed_test_setup(QPCIDevice *pdev, QPCIBar bar0,
                               QPCIBar bar2, const uint32_t *program,
                               size_t program_words, uint32_t managed_pointer,
                               uint32_t grid_x)
{
    const uint64_t root = 0x00d00000;
    const uint64_t l2 = 0x00d01000;
    const uint64_t code = 0x00020000;
    const uint64_t data = 0x00030000;
    const uint64_t args = 0x00050000;
    const uint32_t args_va = 0x00030000;
    const uint64_t rwx = GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
                         GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_EXEC |
                         GPGPU_VM_PTE_LEAF;
    const uint64_t rw = GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
                        GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_LEAF;

    for (size_t index = 0; index < program_words; index++) {
        qpci_io_writel(pdev, bar2, code + index * 4, program[index]);
    }
    qtest_vram_write64(pdev, bar2, root, l2 | GPGPU_VM_PTE_VALID);
    qtest_vram_write64(pdev, bar2, l2, code | rwx);
    qtest_vram_write64(pdev, bar2, l2 + 8,
                       data | GPGPU_VM_PTE_MANAGED);
    qtest_vram_write64(pdev, bar2, l2 + 3 * 8, args | rw);
    qpci_io_writel(pdev, bar2, args, managed_pointer);
    qtest_vm_program(pdev, bar0, 1, root, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_IRQ_ENABLE,
                   GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR |
                   GPGPU_IRQ_MANAGED_FAULT);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, 0x8000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 4);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL, GPGPU_RING_ENABLE);
    ring_write_command(pdev, bar2, 0x8000, 0, 1, GPGPU_CMD_VERSION);
    qpci_io_writel(pdev, bar2, 0x8000 + 24, args_va);
    qpci_io_writel(pdev, bar2, 0x8000 + 32, grid_x);
    qpci_io_writel(pdev, bar2, 0x8000 + 60,
                   GPGPU_CMD_FLAG_VM | 1);
}

static uint64_t managed_fault_token(QPCIDevice *pdev, QPCIBar bar0)
{
    uint64_t token = qpci_io_readl(
        pdev, bar0, GPGPU_REG_MANAGED_FAULT_TOKEN_LO);

    token |= (uint64_t)qpci_io_readl(
        pdev, bar0, GPGPU_REG_MANAGED_FAULT_TOKEN_HI) << 32;
    return token;
}

static void managed_wait_fault(QPCIDevice *pdev, QPCIBar bar0)
{
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_MANAGED_FAULT_STATUS,
                        GPGPU_MANAGED_FAULT_VALID,
                        GPGPU_MANAGED_FAULT_VALID);
}

static void managed_resume(QPCIDevice *pdev, QPCIBar bar0,
                           uint64_t token)
{
    qpci_io_writel(pdev, bar0, GPGPU_REG_MANAGED_ACTION_TOKEN_LO,
                   token);
    qpci_io_writel(pdev, bar0, GPGPU_REG_MANAGED_ACTION_TOKEN_HI,
                   token >> 32);
    qpci_io_writel(pdev, bar0, GPGPU_REG_MANAGED_FAULT_ACTION,
                   GPGPU_MANAGED_ACTION_RESUME);
}

static void managed_abort(QPCIDevice *pdev, QPCIBar bar0,
                          uint64_t token)
{
    qpci_io_writel(pdev, bar0, GPGPU_REG_MANAGED_ACTION_TOKEN_LO,
                   token);
    qpci_io_writel(pdev, bar0, GPGPU_REG_MANAGED_ACTION_TOKEN_HI,
                   token >> 32);
    qpci_io_writel(pdev, bar0, GPGPU_REG_MANAGED_FAULT_ACTION,
                   GPGPU_MANAGED_ACTION_ABORT);
}

static void managed_map_page(QPCIDevice *pdev, QPCIBar bar0, QPCIBar bar2,
                             uint32_t va, uint64_t physical)
{
    const uint64_t rw = GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
                        GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_LEAF;
    uint64_t pte_offset = 0x00d01000 + ((uint64_t)va >> 16) * 8;

    qtest_vram_write64(pdev, bar2, pte_offset, physical | rw);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_CONTEXT_SELECT, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_START, va);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_PAGES, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE,
                   GPGPU_VM_INVALIDATE_RANGE);
}

static void gpgpu_test_managed_replay(void *obj, void *data,
                                      QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        RV_I(0, 10, 2, 10, 0x03),
        RV_I(0, 10, 2, 5, 0x03),
        RV_I(1, 5, 0, 5, 0x13),
        RV_S(4, 5, 10, 2),
        0x00100073,
    };
    const uint64_t rw = GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
                        GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_LEAF;
    uint64_t token;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 8);
    qpci_io_writel(pdev, bar2, 0x30000, 41);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_STATUS), ==,
                     GPGPU_MANAGED_FAULT_VALID | GPGPU_MANAGED_FAULT_WAITING);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_RECORD_COUNT), ==,
                     1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_CONTEXT), ==, 1);
    g_assert_cmphex(qpci_io_readl(pdev, bar0,
                                 GPGPU_REG_MANAGED_FAULT_VA), ==, 0x10000);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_ACCESS), ==,
                     GPGPU_VM_ACCESS_READ);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 0);
    token = managed_fault_token(pdev, bar0);
    managed_resume(pdev, bar0, token + 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_STATUS), !=, 0);
    qtest_vram_write64(pdev, bar2, 0x00d01000 + 8, 0x30000 | rw);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_CONTEXT_SELECT, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_START, 0x10000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_PAGES, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE,
                   GPGPU_VM_INVALIDATE_RANGE);
    managed_resume(pdev, bar0, token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x30004), ==, 42);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_COMMANDS_LO), ==,
                     1);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_store_transaction(void *obj, void *data,
                                                  QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        RV_I(0, 10, 2, 10, 0x03),
        0xf1402373,
        RV_I(31, 6, 7, 6, 0x13),
        RV_I(1, 6, 1, 6, 0x13),
        RV_R(0, 6, 10, 0, 10, 0x33),
        RV_I(77, 0, 0, 5, 0x13),
        RV_S(0, 5, 10, 2),
        0x00100073,
    };
    const uint64_t rw = GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
                        GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_LEAF;
    uint64_t token;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x1fffc, 1);
    qtest_vram_write64(pdev, bar2, 0x00d01000 + 8, 0x30000 | rw);
    qtest_vram_write64(pdev, bar2, 0x00d01000 + 16,
                       0x40000 | GPGPU_VM_PTE_MANAGED);
    qpci_io_writel(pdev, bar2, 0x3fffc, 0xa5a5a5a5);
    qpci_io_writel(pdev, bar2, 0x40000, 0x5a5a5a5a);
    qpci_io_writel(pdev, bar2, 0x8000 + 44, 2);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    token = managed_fault_token(pdev, bar0);
    g_assert_cmphex(qpci_io_readl(pdev, bar0,
                                 GPGPU_REG_MANAGED_FAULT_VA), ==, 0x20000);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_ACCESS), ==,
                     GPGPU_VM_ACCESS_WRITE);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x3fffc), ==, 0xa5a5a5a5);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x40000), ==, 0x5a5a5a5a);
    managed_map_page(pdev, bar0, bar2, 0x20000, 0x40000);
    managed_resume(pdev, bar0, token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 1);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_indirect_resume(void *obj, void *data,
                                                QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    uint64_t ib_pa = guest_alloc(alloc, 2 * sizeof(GPGPUCommand));
    uint64_t timestamp_pa = guest_alloc(alloc, sizeof(uint64_t));
    uint64_t timestamp = UINT64_MAX;
    uint64_t first_timestamp;
    const uint32_t program[] = {
        RV_I(0, 10, 2, 10, 0x03),
        RV_I(0, 10, 2, 5, 0x03),
        RV_I(1, 5, 0, 5, 0x13),
        RV_S(4, 5, 10, 2),
        0x00100073,
    };
    const uint64_t rw = GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
                        GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_LEAF;
    GPGPUCommand ib[2] = {
        {
            .version = GPGPU_CMD_VERSION,
            .opcode = GPGPU_CMD_EVENT_RECORD,
            .kernel_addr = timestamp_pa,
            .flags = GPGPU_CMD_FLAG_VM | 1,
        },
        {
            .version = GPGPU_CMD_VERSION,
            .opcode = GPGPU_CMD_DISPATCH,
            .kernel_addr = 0,
            .kernel_args = 0x30000,
            .grid_dim = { 8, 1, 1 },
            .block_dim = { 1, 1, 1 },
            .flags = GPGPU_CMD_FLAG_VM | 1,
        },
    };
    uint64_t token;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 8);
    for (unsigned index = 0; index < G_N_ELEMENTS(ib); index++) {
        command_to_le(&ib[index]);
    }
    qtest_memwrite(pdev->bus->qts, ib_pa, ib, sizeof(ib));
    qtest_memwrite(pdev->bus->qts, timestamp_pa, &timestamp,
                   sizeof(timestamp));
    ring_write_indirect_command(pdev, bar2, 0x8000, 0, 1, ib_pa,
                                G_N_ELEMENTS(ib), 1);
    qpci_io_writel(pdev, bar2, 0x30000, 41);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_STATUS), ==,
                     GPGPU_MANAGED_FAULT_VALID | GPGPU_MANAGED_FAULT_WAITING);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_COMMANDS_LO), ==,
                     1);
    qtest_memread(pdev->bus->qts, timestamp_pa, &timestamp,
                  sizeof(timestamp));
    g_assert_cmpuint(timestamp, !=, UINT64_MAX);
    first_timestamp = timestamp;
    token = managed_fault_token(pdev, bar0);
    qtest_vram_write64(pdev, bar2, 0x00d01000 + 8, 0x30000 | rw);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_CONTEXT_SELECT, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_START, 0x10000);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE_PAGES, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE,
                   GPGPU_VM_INVALIDATE_RANGE);
    managed_resume(pdev, bar0, token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    qtest_memread(pdev->bus->qts, timestamp_pa, &timestamp,
                  sizeof(timestamp));
    g_assert_cmpuint(timestamp, ==, first_timestamp);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x30004), ==, 42);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_COMMANDS_LO), ==,
                     2);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_IRQ_STATUS), ==,
                    GPGPU_IRQ_KERNEL_DONE);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_reset_waiting(void *obj, void *data,
                                             QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        RV_I(0, 10, 2, 10, 0x03),
        RV_I(0, 10, 2, 5, 0x03),
        RV_I(1, 5, 0, 5, 0x13),
        RV_S(4, 5, 10, 2),
        0x00100073,
    };
    const uint64_t rw = GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_READ |
                        GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_LEAF;
    uint32_t generation;
    uint64_t token;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 1);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    token = managed_fault_token(pdev, bar0);
    generation = qpci_io_readl(pdev, bar0, GPGPU_REG_RESET_GENERATION);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_RESET_GENERATION), !=,
                     generation);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_STATUS), ==, 0);
    managed_resume(pdev, bar0, token);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 0);

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 1);
    qtest_vram_write64(pdev, bar2, 0x00d01000 + 8, 0x30000 | rw);
    qpci_io_writel(pdev, bar2, 0x30000, 9);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x30004), ==, 10);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_abort(void *obj, void *data,
                                     QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        RV_I(0, 10, 2, 10, 0x03),
        RV_I(0, 10, 2, 5, 0x03),
        RV_S(4, 5, 10, 2),
        0x00100073,
    };
    uint64_t token;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 1);
    qpci_io_writel(pdev, bar2, 0x30004, 0xdeadbeef);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    token = managed_fault_token(pdev, bar0);
    managed_abort(pdev, bar0, token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 0);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS) &
                    (GPGPU_ERR_PAGE_FAULT | GPGPU_ERR_KERNEL_FAULT), ==,
                    GPGPU_ERR_PAGE_FAULT | GPGPU_ERR_KERNEL_FAULT);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_IRQ_STATUS) &
                    GPGPU_IRQ_ERROR, ==, GPGPU_IRQ_ERROR);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x30004), ==, 0xdeadbeef);
    g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_PERF_COMMANDS_LO), ==,
                     1);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_warp_progress(void *obj, void *data,
                                             QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        RV_I(0, 10, 2, 11, 0x03), 0xf1402373,
        RV_I(13, 6, 5, 7, 0x13), RV_B(12, 0, 7, 1),
        RV_I(0, 11, 2, 5, 0x03), 0x00100073,
        RV_I(4, 10, 2, 9, 0x03), RV_B(-4, 0, 9, 0),
        RV_I(2, 7, 1, 8, 0x13), RV_R(0, 8, 10, 0, 8, 0x33),
        RV_S(8, 7, 8, 2), 0x00100073,
    };
    uint64_t token;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 16);
    qpci_io_writel(pdev, bar2, 0x50004, 0);
    qpci_io_writel(pdev, bar2, 0x5000c, 0xdeadbeef);
    qpci_io_writel(pdev, bar2, 0x50028, 0xdeadbeef);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    token = managed_fault_token(pdev, bar0);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_WAITING_WARPS,
                        UINT32_MAX, 1);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_PENDING_FAULT_GROUPS,
                        UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_WAITING_WARPS), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_PENDING_FAULT_GROUPS), ==, 1);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x5000c), ==, 0xdeadbeef);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x50028), ==, 0xdeadbeef);

    /* Release ordinary warps only after the fault token is observable. */
    qpci_io_writel(pdev, bar2, 0x50004, 1);
    qtest_wait_vram32(pdev, bar0, bar2, 0x5000c, 1);
    qtest_wait_vram32(pdev, bar0, bar2, 0x50028, 8);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_STATUS), !=, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 0);

    managed_map_page(pdev, bar0, bar2, 0x10000, 0x30000);
    managed_resume(pdev, bar0, token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_FAULT_WAIT_WARP_CYCLES_LO), >, 0);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_fault_coalesce(void *obj, void *data,
                                               QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        RV_I(0, 10, 2, 10, 0x03), RV_I(0, 10, 2, 5, 0x03),
        0x00100073,
    };
    uint64_t token;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 72);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_WAITING_WARPS,
                        UINT32_MAX, 64);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_PENDING_FAULT_GROUPS), ==, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_RECORD_COUNT), ==,
                     1);
    g_usleep(20000);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==, 0);

    token = managed_fault_token(pdev, bar0);
    managed_map_page(pdev, bar0, bar2, 0x10000, 0x30000);
    managed_resume(pdev, bar0, token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_WAITING_WARPS), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_PENDING_FAULT_GROUPS), ==, 0);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_PERF_WARP_JOBS_LO), ==, 72);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_fault_serial(void *obj, void *data,
                                             QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        0xf1402373, RV_I(13, 6, 5, 7, 0x13),
        RV_I(2, 7, 1, 8, 0x13), RV_R(0, 8, 10, 0, 9, 0x33),
        RV_I(0, 9, 2, 11, 0x03), RV_I(8, 10, 2, 5, 0x03),
        RV_I(0, 11, 2, 6, 0x03), RV_R(0, 5, 6, 0, 6, 0x33),
        RV_S(16, 6, 9, 2), 0x00100073,
    };
    uint64_t first_token, second_token;
    uint32_t first_va, second_va;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 2);
    qpci_io_writel(pdev, bar2, 0x50004, 0x20000);
    qpci_io_writel(pdev, bar2, 0x50008, 7);
    qpci_io_writel(pdev, bar2, 0x30000, 10);
    qpci_io_writel(pdev, bar2, 0x40000, 20);
    qtest_vram_write64(pdev, bar2, 0x00d01000 + 16,
                       0x40000 | GPGPU_VM_PTE_MANAGED);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_PENDING_FAULT_GROUPS,
                        UINT32_MAX, 2);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_WAITING_WARPS,
                        UINT32_MAX, 2);
    first_token = managed_fault_token(pdev, bar0);
    first_va = qpci_io_readl(pdev, bar0, GPGPU_REG_MANAGED_FAULT_VA);
    g_assert_true(first_va == 0x10000 || first_va == 0x20000);
    managed_map_page(pdev, bar0, bar2, first_va,
                     first_va == 0x10000 ? 0x30000 : 0x40000);
    managed_resume(pdev, bar0, first_token);

    managed_wait_fault(pdev, bar0);
    second_token = managed_fault_token(pdev, bar0);
    second_va = qpci_io_readl(pdev, bar0, GPGPU_REG_MANAGED_FAULT_VA);
    g_assert_cmpuint(second_token, !=, first_token);
    g_assert_cmphex(second_va, ==,
                    first_va == 0x10000 ? 0x20000 : 0x10000);
    managed_map_page(pdev, bar0, bar2, second_va,
                     second_va == 0x10000 ? 0x30000 : 0x40000);
    managed_resume(pdev, bar0, second_token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x50010), ==, 17);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x50014), ==, 27);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_LOAD_COMPLETIONS_LO), ==, 6);
    g_assert_cmpuint(perf_read(pdev, bar0,
                              GPGPU_REG_PENDING_LOADS_PEAK_LO), >=, 2);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_access_groups(void *obj, void *data,
                                              QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        RV_I(0, 10, 2, 11, 0x03), 0xf1402373,
        RV_I(13, 6, 5, 7, 0x13), RV_B(16, 0, 7, 0),
        RV_I(77, 0, 0, 5, 0x13), RV_S(0, 5, 11, 2),
        0x00100073, RV_I(0, 11, 2, 5, 0x03),
        RV_S(4, 5, 11, 2), 0x00100073,
    };
    uint64_t first_token, second_token;
    uint32_t first_access, second_access;
    uint32_t observed;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 2);
    qpci_io_writel(pdev, bar2, 0x30000, 41);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_PENDING_FAULT_GROUPS,
                        UINT32_MAX, 2);
    first_token = managed_fault_token(pdev, bar0);
    first_access = qpci_io_readl(pdev, bar0,
                                 GPGPU_REG_MANAGED_FAULT_ACCESS);
    g_assert_true(first_access == GPGPU_VM_ACCESS_READ ||
                  first_access == GPGPU_VM_ACCESS_WRITE);
    managed_map_page(pdev, bar0, bar2, 0x10000, 0x30000);
    managed_resume(pdev, bar0, first_token);

    managed_wait_fault(pdev, bar0);
    second_token = managed_fault_token(pdev, bar0);
    second_access = qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_ACCESS);
    g_assert_cmpuint(second_token, !=, first_token);
    g_assert_cmpuint(second_access, !=, first_access);
    /* The second access is late but the page is already resident. */
    managed_resume(pdev, bar0, second_token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_PENDING_FAULT_GROUPS), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x30000), ==, 77);
    observed = qpci_io_readl(pdev, bar2, 0x30004);
    g_assert_true(observed == 41 || observed == 77);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_waiting_fatal(void *obj, void *data,
                                              QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        0xf1402373, RV_I(13, 6, 5, 7, 0x13),
        RV_I(2, 7, 1, 8, 0x13), RV_R(0, 8, 10, 0, 9, 0x33),
        RV_I(0, 9, 2, 11, 0x03), RV_I(0, 11, 2, 5, 0x03),
        0xffffffff, 0x00100073,
    };
    uint64_t token;
    uint32_t va;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 2);
    qpci_io_writel(pdev, bar2, 0x50004, 0x20000);
    qtest_vram_write64(pdev, bar2, 0x00d01000 + 16,
                       0x40000 | GPGPU_VM_PTE_MANAGED);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_PENDING_FAULT_GROUPS,
                        UINT32_MAX, 2);
    token = managed_fault_token(pdev, bar0);
    va = qpci_io_readl(pdev, bar0, GPGPU_REG_MANAGED_FAULT_VA);
    managed_map_page(pdev, bar0, bar2, va,
                     va == 0x10000 ? 0x30000 : 0x40000);
    managed_resume(pdev, bar0, token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS) &
                    GPGPU_ERR_KERNEL_FAULT, ==, GPGPU_ERR_KERNEL_FAULT);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_MANAGED_FAULT_STATUS), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_WAITING_WARPS), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_PENDING_FAULT_GROUPS), ==, 0);
    g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                  GPGPU_REG_COMPLETED_SEQ_LO), ==, 0);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_managed_divergence(void *obj, void *data,
                                           QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);
    QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
    const uint32_t program[] = {
        RV_I(0, 10, 2, 11, 0x03), 0xf1402373,
        RV_I(1, 6, 7, 7, 0x13), RV_B(16, 0, 7, 1),
        RV_I(0, 11, 2, 5, 0x03), RV_I(1, 5, 0, 5, 0x13),
        RV_J(8, 0), RV_I(9, 0, 0, 5, 0x13),
        RV_I(31, 6, 7, 8, 0x13), RV_I(2, 8, 1, 8, 0x13),
        RV_R(0, 8, 10, 0, 8, 0x33), RV_S(8, 5, 8, 2),
        0x00100073,
    };
    uint64_t token;

    managed_test_setup(pdev, bar0, bar2, program,
                       G_N_ELEMENTS(program), 0x10000, 1);
    qpci_io_writel(pdev, bar2, 0x30000, 40);
    for (unsigned lane = 0; lane < 4; lane++) {
        qpci_io_writel(pdev, bar2, 0x50008 + lane * 4, 0xdeadbeef);
    }
    qpci_io_writel(pdev, bar2, 0x8000 + 44, 4);
    qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
    qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
    managed_wait_fault(pdev, bar0);
    token = managed_fault_token(pdev, bar0);
    g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x5000c), ==, 0xdeadbeef);
    managed_map_page(pdev, bar0, bar2, 0x10000, 0x30000);
    managed_resume(pdev, bar0, token);
    qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x50008), ==, 41);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x5000c), ==, 9);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x50010), ==, 41);
    g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x50014), ==, 9);
    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
    qpci_iounmap(pdev, bar4);
}

static void gpgpu_test_simt_scheduler(void *obj, void *data,
                                      QGuestAllocator *alloc)
{
    QGPGPU *gpgpu = obj;
    QPCIDevice *pdev = &gpgpu->dev;
    SimtSchedulerCase which = (uintptr_t)data;
    QPCIBar bar0 = qpci_iomap(pdev, 0, NULL);
    QPCIBar bar2 = qpci_iomap(pdev, 2, NULL);

    qpci_device_enable(pdev);
    qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_ENABLE);
    qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);

    if (which == SIMT_MODEL_ABI) {
        g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_DEV_CAPS), ==,
                         GPGPU_ABI_VERSION);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                      GPGPU_REG_SIMT_MODEL_VERSION), ==, 2);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                      GPGPU_REG_RESIDENT_WARPS_PER_SM), ==,
                         GPGPU_RESIDENT_WARPS_MAX);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                          GPGPU_REG_GLOBAL_MEM_LATENCY_CYCLES), ==,
                         GPGPU_GLOBAL_MEM_LATENCY_MAX);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                      GPGPU_REG_MODEL_CLOCK_HZ), ==,
                         GPGPU_MODEL_CLOCK_HZ_DEFAULT);
    } else if (which == SIMT_ZERO_LATENCY ||
               which == SIMT_LOAD_INDEPENDENT) {
        simt_run_load_chain(pdev, bar0, bar2);
        g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_LOAD_ISSUES_LO), ==,
                         1);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_LOAD_COMPLETIONS_LO), ==, 1);
        if (which == SIMT_ZERO_LATENCY) {
            g_assert_cmpuint(perf_read(pdev, bar0,
                                      GPGPU_REG_IDLE_CYCLES_SUM_LO), ==, 0);
        } else {
            g_assert_cmpuint(perf_read(pdev, bar0,
                                      GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==,
                             35);
            g_assert_cmpuint(perf_read(pdev, bar0,
                       GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 30);
            g_assert_cmpuint(perf_read(pdev, bar0,
                                      GPGPU_REG_IDLE_CYCLES_SUM_LO), >, 0);
        }
    } else if (which == SIMT_RAW) {
        const uint32_t program[] = {
            RV_I(0, 10, 2, 5, 0x03), RV_R(0, 0, 5, 0, 7, 0x33),
            RV_S(4, 7, 10, 2), 0x00100073,
        };

        simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
        qpci_io_writel(pdev, bar2, 0x4000, 35);
        qpci_io_writel(pdev, bar2, 0x4004, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 35);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==, 35);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 31);
    } else if (which == SIMT_WAW) {
        const uint32_t gpr_waw[] = {
            RV_I(0, 10, 2, 5, 0x03), RV_I(9, 0, 0, 5, 0x13),
            RV_S(4, 5, 10, 2), 0x00100073,
        };
        const uint32_t fpr_waw[] = {
            RV_I(0, 10, 2, 1, 0x07),
            RV_R(0x78, 0, 0, 0, 1, 0x53),
            RV_R(0x70, 0, 1, 0, 5, 0x53),
            RV_S(4, 5, 10, 2), 0x00100073,
        };
        const uint32_t disjoint_lane_gpr[] = {
            0xf1402373, RV_I(1, 6, 7, 7, 0x13), RV_B(16, 0, 7, 1),
            RV_I(0, 10, 2, 5, 0x03), RV_J(12, 0), 0x00100073,
            RV_I(9, 0, 0, 5, 0x13), 0x00100073,
        };

        simt_upload(pdev, bar2, gpr_waw, G_N_ELEMENTS(gpr_waw));
        qpci_io_writel(pdev, bar2, 0x4000, 77);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 9);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 31);

        qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
        simt_upload(pdev, bar2, fpr_waw, G_N_ELEMENTS(fpr_waw));
        qpci_io_writel(pdev, bar2, 0x4000, 0x3f800000);
        qpci_io_writel(pdev, bar2, 0x4004, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 0);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 31);

        qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
        simt_upload(pdev, bar2, disjoint_lane_gpr,
                    G_N_ELEMENTS(disjoint_lane_gpr));
        simt_dispatch(pdev, bar0, 0x4000, 1, 2);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 0);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==, 35);
    } else if (which == SIMT_X0_F0) {
        const uint32_t program[] = {
            RV_I(0, 10, 2, 0, 0x03), RV_I(4, 10, 2, 0, 0x07),
            RV_R(0x70, 0, 0, 0, 5, 0x53), RV_S(8, 5, 10, 2),
            RV_S(12, 0, 10, 2), 0x00100073,
        };
        const uint32_t bad_x0_load[] = {
            0x200005b7, RV_I(0, 11, 2, 0, 0x03), 0x00100073,
        };
        simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
        qpci_io_writel(pdev, bar2, 0x4000, 0xaaaaaaaa);
        qpci_io_writel(pdev, bar2, 0x4004, 0x3f800000);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x4008), ==, 0x3f800000);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x400c), ==, 0);

        qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
        simt_upload(pdev, bar2, bad_x0_load,
                    G_N_ELEMENTS(bad_x0_load));
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS) &
                        GPGPU_ERR_PAGE_FAULT, ==, GPGPU_ERR_PAGE_FAULT);
        g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_LOAD_ISSUES_LO), ==,
                         0);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_LOAD_COMPLETIONS_LO), ==, 0);
    } else if (which == SIMT_LOAD_WIDTHS) {
        const uint32_t program[] = {
            RV_I(0, 10, 0, 5, 0x03), RV_S(8, 5, 10, 2),
            RV_I(0, 10, 4, 6, 0x03), RV_S(12, 6, 10, 2),
            RV_I(2, 10, 1, 7, 0x03), RV_S(16, 7, 10, 2),
            RV_I(2, 10, 5, 8, 0x03), RV_S(20, 8, 10, 2),
            RV_I(4, 10, 2, 9, 0x03), RV_S(24, 9, 10, 2), 0x00100073,
        };
        simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
        qpci_io_writel(pdev, bar2, 0x4000, 0x8001ff80);
        qpci_io_writel(pdev, bar2, 0x4004, 0x89abcdef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x4008), ==, 0xffffff80);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x400c), ==, 0x80);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x4010), ==, 0xffff8001);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x4014), ==, 0x8001);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x4018), ==, 0x89abcdef);
    } else if (which == SIMT_CROSS_PAGE) {
        const uint32_t bad_program[] = {
            0x000105b7, RV_I(-4, 11, 0, 11, 0x13), 0xf1402373,
            RV_R(0, 6, 6, 0, 12, 0x33),
            RV_R(0, 6, 12, 0, 12, 0x33),
            RV_R(0, 12, 11, 0, 11, 0x33),
            RV_I(0, 11, 2, 5, 0x03), 0x00100073,
        };
        const uint64_t pte = 0x00010000ULL | GPGPU_VM_PTE_VALID |
                             GPGPU_VM_PTE_WRITE | GPGPU_VM_PTE_EXEC |
                             GPGPU_VM_PTE_LEAF;
        qtest_vram_write64(pdev, bar2, 0x00e01008, pte);
        qpci_io_writel(pdev, bar0, GPGPU_REG_VM_CONTEXT_SELECT, 0);
        qpci_io_writel(pdev, bar0, GPGPU_REG_VM_INVALIDATE,
                       GPGPU_VM_INVALIDATE_CONTEXT);
        simt_upload(pdev, bar2, bad_program, G_N_ELEMENTS(bad_program));
        qpci_io_writel(pdev, bar2, 0xfffc, 0x12345678);
        simt_dispatch(pdev, bar0, 0x4000, 1, 2);
        g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS) &
                        GPGPU_ERR_PAGE_FAULT, ==, GPGPU_ERR_PAGE_FAULT);
        g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_LOAD_ISSUES_LO), ==,
                         0);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_LOAD_COMPLETIONS_LO), ==, 0);
    } else if (which == SIMT_MULTI_LOAD || which == SIMT_QUEUE_FULL) {
        const uint32_t multiple[] = {
            RV_I(0, 10, 2, 5, 0x03), RV_I(4, 10, 2, 6, 0x03),
            RV_I(8, 10, 2, 7, 0x03), RV_I(12, 10, 2, 8, 0x03),
            RV_R(0, 6, 5, 0, 11, 0x33), RV_R(0, 8, 7, 0, 12, 0x33),
            RV_R(0, 12, 11, 0, 13, 0x33),
            RV_S(16, 13, 10, 2), 0x00100073,
        };
        const uint32_t queue_full[] = {
            RV_I(0, 10, 2, 5, 0x03), RV_I(4, 10, 2, 6, 0x03),
            RV_I(8, 10, 2, 7, 0x03), RV_I(12, 10, 2, 8, 0x03),
            RV_I(16, 10, 2, 9, 0x03),
            RV_R(0, 6, 5, 0, 11, 0x33), RV_R(0, 8, 7, 0, 12, 0x33),
            RV_R(0, 12, 11, 0, 13, 0x33), RV_R(0, 9, 13, 0, 14, 0x33),
            RV_S(20, 14, 10, 2), 0x00100073,
        };
        const uint32_t *program = which == SIMT_MULTI_LOAD ? multiple :
                                                                  queue_full;
        size_t count = which == SIMT_MULTI_LOAD ? G_N_ELEMENTS(multiple) :
                                                  G_N_ELEMENTS(queue_full);
        unsigned loads = which == SIMT_MULTI_LOAD ? 4 : 5;

        simt_upload(pdev, bar2, program, count);
        for (unsigned i = 0; i < loads; i++) {
            qpci_io_writel(pdev, bar2, 0x4000 + i * 4, i + 1);
        }
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2,
                                      which == SIMT_MULTI_LOAD ? 0x4010 :
                                                                 0x4014),
                         ==, which == SIMT_MULTI_LOAD ? 10 : 15);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_PENDING_LOADS_PEAK_LO), ==, 4);
        g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_LOAD_ISSUES_LO), ==,
                         loads);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_LOAD_COMPLETIONS_LO), ==, loads);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==,
                         which == SIMT_MULTI_LOAD ? 30 : 28);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_IDLE_CYCLES_SUM_LO), ==,
                         which == SIMT_MULTI_LOAD ? 30 : 56);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==,
                         which == SIMT_MULTI_LOAD ? 39 : 67);
    } else if (which == SIMT_FMADD_SELECTOR) {
        const uint32_t selector[] = {
            RV_I(0, 10, 2, 1, 0x07), 0x3f8002b7,
            RV_R(0x78, 0, 5, 0, 2, 0x53),
            RV_R(0x24, 1, 2, 0, 3, 0x53),
            RV_R(0x24, 0, 3, 0, 4, 0x53),
            RV_R(0x70, 0, 4, 0, 6, 0x53),
            RV_S(4, 6, 10, 2), 0x00100073,
        };
        const uint32_t fmadd[] = {
            RV_I(0, 10, 2, 1, 0x07), RV_I(4, 10, 2, 2, 0x07),
            RV_I(8, 10, 2, 3, 0x07),
            (3U << 27) | (2U << 20) | (1U << 15) | (4U << 7) | 0x43U,
            RV_R(0x70, 0, 4, 0, 5, 0x53), RV_S(12, 5, 10, 2),
            0x00100073,
        };

        simt_upload(pdev, bar2, selector, G_N_ELEMENTS(selector));
        qpci_io_writel(pdev, bar2, 0x4000, 0x40400000);
        qpci_io_writel(pdev, bar2, 0x4004, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x4004), ==, 0x3f800000);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 0);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==, 32);

        qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
        simt_upload(pdev, bar2, fmadd, G_N_ELEMENTS(fmadd));
        qpci_io_writel(pdev, bar2, 0x4000, 0x40000000);
        qpci_io_writel(pdev, bar2, 0x4004, 0x40400000);
        qpci_io_writel(pdev, bar2, 0x4008, 0x3f800000);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x400c), ==, 0x40e00000);
        g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_LOAD_ISSUES_LO), ==,
                         3);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_LOAD_COMPLETIONS_LO), ==, 3);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 31);
    } else if (which == SIMT_SHUFFLE) {
        const uint32_t donor_pending[] = {
            0xf1402373, RV_I(1, 6, 7, 7, 0x13), RV_B(16, 0, 7, 1),
            RV_I(0, 10, 2, 1, 0x07), RV_J(16, 0), 0x00100073,
            (1U << 20) | (1U << 15) | (2U << 7) | 0x0bU,
            RV_R(0x70, 0, 2, 0, 5, 0x53), RV_S(4, 5, 10, 2),
            0x00100073,
        };
        const uint32_t local_pending_only[] = {
            0xf1402373, RV_I(1, 6, 7, 7, 0x13), RV_B(20, 0, 7, 1),
            RV_I(0, 10, 2, 1, 0x07),
            (1U << 20) | (1U << 15) | (2U << 7) | 0x0bU,
            RV_R(0x70, 0, 2, 0, 5, 0x53), RV_S(4, 5, 10, 2),
            0x00100073,
        };

        simt_upload(pdev, bar2, donor_pending,
                    G_N_ELEMENTS(donor_pending));
        qpci_io_writel(pdev, bar2, 0x4000, 0x3f800000);
        qpci_io_writel(pdev, bar2, 0x4004, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 4);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x4004), ==, 0x3f800000);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 30);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==, 39);

        qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
        simt_upload(pdev, bar2, local_pending_only,
                    G_N_ELEMENTS(local_pending_only));
        qpci_io_writel(pdev, bar2, 0x4000, 0x3f800000);
        qpci_io_writel(pdev, bar2, 0x4004, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 4);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 0);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 0);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==, 35);
    } else if (which == SIMT_BRANCH_JALR_STORE) {
        const uint32_t branch[] = {
            RV_I(0, 10, 2, 5, 0x03), RV_B(8, 0, 5, 0),
            RV_I(99, 0, 0, 6, 0x13), RV_I(7, 0, 0, 6, 0x13),
            RV_S(4, 6, 10, 2), 0x00100073,
        };
        const uint32_t jalr[] = {
            RV_I(0, 10, 2, 5, 0x03), RV_I(0, 5, 0, 1, 0x67),
            RV_I(99, 0, 0, 6, 0x13), RV_I(7, 0, 0, 6, 0x13),
            RV_S(4, 6, 10, 2), RV_S(8, 1, 10, 2), 0x00100073,
        };
        const uint32_t store[] = {
            RV_I(0, 10, 2, 5, 0x03), RV_I(4, 10, 2, 6, 0x03),
            RV_S(0, 6, 5, 2), 0x00100073,
        };
        const uint32_t invalid_fstore[] = {
            RV_I(0, 10, 2, 1, 0x07),
            (RV_S(8, 1, 10, 0) & ~0x7fU) | 0x27U,
            0x00100073,
        };

        simt_upload(pdev, bar2, branch, G_N_ELEMENTS(branch));
        qpci_io_writel(pdev, bar2, 0x4000, 0);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 7);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 31);

        qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
        simt_upload(pdev, bar2, jalr, G_N_ELEMENTS(jalr));
        qpci_io_writel(pdev, bar2, 0x4000, 12);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 7);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4008), ==, 8);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 31);

        qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
        simt_upload(pdev, bar2, store, G_N_ELEMENTS(store));
        qpci_io_writel(pdev, bar2, 0x4000, 0x4010);
        qpci_io_writel(pdev, bar2, 0x4004, 77);
        qpci_io_writel(pdev, bar2, 0x4010, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4010), ==, 77);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 31);

        simt_upload(pdev, bar2, invalid_fstore,
                    G_N_ELEMENTS(invalid_fstore));
        qpci_io_writel(pdev, bar2, 0x4000, 0x3f800000);
        qpci_io_writel(pdev, bar2, 0x4008, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar2, 0x4008), ==, 0xdeadbeef);
    } else if (which == SIMT_DIVERGENCE) {
        const uint32_t program[] = {
            0xf1402373, RV_I(1, 6, 7, 7, 0x13), RV_B(12, 0, 7, 0),
            RV_I(20, 0, 0, 5, 0x13), RV_J(8, 0),
            RV_I(10, 0, 0, 5, 0x13), RV_I(2, 6, 1, 7, 0x13),
            RV_R(0, 7, 10, 0, 7, 0x33), RV_S(0, 5, 7, 2), 0x00100073,
        };
        simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
        simt_dispatch(pdev, bar0, 0x4000, 1, 4);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4000), ==, 10);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 20);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4008), ==, 10);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x400c), ==, 20);
    } else if (which == SIMT_MIN_PC_BLOCK) {
        const uint32_t program[] = {
            0xf1402373, RV_I(1, 6, 7, 7, 0x13), RV_B(12, 0, 7, 0),
            RV_I(99, 0, 0, 9, 0x13), RV_J(16, 0),
            RV_I(0, 10, 2, 5, 0x03), RV_S(4, 5, 10, 2), RV_J(8, 0),
            RV_S(4, 9, 10, 2), 0x00100073,
        };

        simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
        qpci_io_writel(pdev, bar2, 0x4000, 35);
        qpci_io_writel(pdev, bar2, 0x4004, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 4);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 99);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==, 41);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_IDLE_CYCLES_SUM_LO), ==, 31);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 31);
    } else if (which == SIMT_ISSUE_VALUE) {
        const uint32_t program[] = {
            RV_I(0, 10, 2, 5, 0x03), RV_I(99, 0, 0, 6, 0x13),
            RV_S(0, 6, 10, 2), RV_R(0, 0, 5, 0, 7, 0x33),
            RV_S(4, 7, 10, 2), 0x00100073,
        };

        simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
        qpci_io_writel(pdev, bar2, 0x4000, 35);
        qpci_io_writel(pdev, bar2, 0x4004, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4000), ==, 99);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4004), ==, 35);
        g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_LOAD_ISSUES_LO), ==,
                         1);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_LOAD_COMPLETIONS_LO), ==, 1);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==, 35);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 29);
    } else if (which == SIMT_FAULT_CLEAN) {
        uint32_t generation;
        const uint32_t bad[] = {
            0xf1402373, RV_I(13, 6, 5, 7, 0x13), RV_B(20, 0, 7, 0),
            RV_I(8, 0, 0, 8, 0x13), RV_B(20, 8, 7, 0), 0x00100073,
            0x00100073, RV_I(0, 10, 2, 5, 0x03), 0x00100073,
            0xffffffff,
        };
        const uint32_t good[] = {
            RV_I(23, 0, 0, 5, 0x13), RV_S(0, 5, 10, 2), 0x00100073,
        };
        simt_upload(pdev, bar2, bad, G_N_ELEMENTS(bad));
        qpci_io_writel(pdev, bar2, 0x4000, 41);
        simt_dispatch(pdev, bar0, 0x4000, 9, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_ERROR_STATUS) &
                        GPGPU_ERR_KERNEL_FAULT, ==, GPGPU_ERR_KERNEL_FAULT);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_LOAD_COMPLETIONS_LO), ==, 0);

        /* This is a normal reset after the failed dispatch has drained; it
         * does not claim mid-instruction guest reset preemption. */
        generation = qpci_io_readl(pdev, bar0,
                                   GPGPU_REG_RESET_GENERATION);
        qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                      GPGPU_REG_RESET_GENERATION), ==,
                         generation + 1);
        qtest_vm_bootstrap_bars(pdev, bar0, bar2);
        simt_upload(pdev, bar2, good, G_N_ELEMENTS(good));
        qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL,
                       GPGPU_CTRL_ENABLE);
        qpci_io_writel(pdev, bar2, 0x4000, 0xdeadbeef);
        simt_dispatch(pdev, bar0, 0x4000, 1, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4000), ==, 23);
    } else if (which == SIMT_RING_ONCE) {
        QPCIBar bar4 = qpci_iomap(pdev, 4, NULL);
        const uint32_t program[] = {
            RV_I(0, 10, 2, 5, 0x03), 0x00100073,
        };
        simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
        qpci_io_writel(pdev, bar0, GPGPU_REG_RING_BASE_LO, 0x8000);
        qpci_io_writel(pdev, bar0, GPGPU_REG_RING_SIZE, 4);
        qpci_io_writel(pdev, bar0, GPGPU_REG_RING_CTRL, GPGPU_RING_ENABLE);
        qpci_io_writel(pdev, bar0, GPGPU_REG_IRQ_ENABLE,
                       GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_ERROR);
        ring_write_command(pdev, bar2, 0x8000, 0, 1, GPGPU_CMD_VERSION);
        qpci_io_writel(pdev, bar0, GPGPU_REG_RING_TAIL, 1);
        qpci_io_writel(pdev, bar4, GPGPU_DOORBELL_SUBMIT, 1);
        qtest_wait_reg_mask(pdev, bar0, GPGPU_REG_RING_HEAD, UINT32_MAX, 1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0, GPGPU_REG_RING_HEAD), ==,
                         1);
        g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                      GPGPU_REG_COMPLETED_SEQ_LO), ==, 1);
        g_assert_cmphex(qpci_io_readl(pdev, bar0, GPGPU_REG_IRQ_STATUS), ==,
                        GPGPU_IRQ_KERNEL_DONE);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_PERF_WARP_BATCHES_LO), ==, 1);
        g_assert_cmpuint(perf_read(pdev, bar0, GPGPU_REG_LOAD_ISSUES_LO), ==,
                         1);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_LOAD_COMPLETIONS_LO), ==, 1);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==, 32);
        g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 0);
        qpci_iounmap(pdev, bar4);
    } else if (which == SIMT_SLOT_REUSE || which == SIMT_RESIDENT_MODEL) {
        if (which == SIMT_SLOT_REUSE) {
            const uint32_t reuse[] = {
                0xf1402373, RV_I(13, 6, 5, 5, 0x13),
                RV_I(2, 5, 1, 7, 0x13), RV_R(0, 10, 7, 0, 7, 0x33),
                RV_S(0, 5, 7, 2), 0x00100073,
            };

            g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                                      GPGPU_REG_RESIDENT_WARPS_PER_SM), ==,
                             GPGPU_RESIDENT_WARPS_DEFAULT);
            g_assert_cmpuint(qpci_io_readl(pdev, bar0,
                              GPGPU_REG_GLOBAL_MEM_LATENCY_CYCLES), ==,
                             GPGPU_GLOBAL_MEM_LATENCY_DEFAULT);
            simt_run_resident_workload(pdev, bar0, bar2);
            g_assert_cmpuint(perf_read(pdev, bar0,
                                      GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==,
                             38);
            g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 496);
            qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL,
                           GPGPU_PERF_RESET);
            simt_upload(pdev, bar2, reuse, G_N_ELEMENTS(reuse));
            for (unsigned i = 0; i < 72; i++) {
                qpci_io_writel(pdev, bar2, 0x4000 + i * 4, 0xdeadbeef);
            }
            simt_dispatch(pdev, bar0, 0x4000, 72, 1);
            for (unsigned i = 0; i < 72; i++) {
                g_assert_cmpuint(qpci_io_readl(pdev, bar2, 0x4000 + i * 4),
                                 ==, i);
            }
            g_assert_cmpuint(perf_read(pdev, bar0,
                                      GPGPU_REG_PERF_WARP_JOBS_LO), ==, 72);
            g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_RESIDENT_WARPS_PEAK_LO), ==, 8);
            g_assert_cmpuint(perf_read(pdev, bar0,
                                      GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==,
                             54);
            g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 0);
        } else {
            simt_run_resident_workload(pdev, bar0, bar2);
            g_assert_cmpuint(perf_read(pdev, bar0,
                                      GPGPU_REG_PERF_WARP_JOBS_LO), ==, 16);
            g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_RESIDENT_WARPS_PEAK_LO), ==, 1);
            g_assert_cmpuint(perf_read(pdev, bar0,
                                      GPGPU_REG_DISPATCH_SIM_CYCLES_LO), ==,
                             70);
            g_assert_cmpuint(perf_read(pdev, bar0,
                   GPGPU_REG_SCOREBOARD_STALL_WARP_CYCLES_LO), ==, 496);
        }
    } else if (which == SIMT_PERF_DETERMINISM) {
        const uint32_t program[] = {
            RV_I(0, 10, 2, 5, 0x03), RV_I(7, 0, 0, 6, 0x13),
            RV_R(0, 6, 5, 0, 7, 0x33), 0x00100073,
        };
        uint64_t expected[G_N_ELEMENTS(simt_model_counters)] = { 0 };
        uint64_t observed[G_N_ELEMENTS(simt_model_counters)];

        simt_upload(pdev, bar2, program, G_N_ELEMENTS(program));
        qpci_io_writel(pdev, bar2, 0x4000, 35);
        for (unsigned iteration = 0; iteration < 20; iteration++) {
            qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL,
                           GPGPU_PERF_RESET);
            simt_dispatch(pdev, bar0, 0x4000, 16, 1);
            simt_read_model_counters(pdev, bar0, observed);
            if (!iteration) {
                memcpy(expected, observed, sizeof(expected));
            } else {
                for (size_t counter = 0;
                     counter < G_N_ELEMENTS(simt_model_counters); counter++) {
                    g_assert_cmpuint(observed[counter], ==,
                                     expected[counter]);
                }
            }
        }
        g_assert_cmpuint(expected[4], ==, 16);
        g_assert_cmpuint(expected[5], ==, 16);
        g_assert_cmpuint(expected[7], ==, 2);
        g_assert_cmpuint(expected[8], ==, 2);
        qpci_io_writel(pdev, bar0, GPGPU_REG_GLOBAL_CTRL, GPGPU_CTRL_RESET);
        simt_read_model_counters(pdev, bar0, observed);
        for (size_t counter = 0;
             counter < G_N_ELEMENTS(simt_model_counters); counter++) {
            g_assert_cmpuint(observed[counter], ==, expected[counter]);
        }
        qpci_io_writel(pdev, bar0, GPGPU_REG_PERF_CTRL, GPGPU_PERF_RESET);
        simt_read_model_counters(pdev, bar0, observed);
        for (size_t counter = 0;
             counter < G_N_ELEMENTS(simt_model_counters); counter++) {
            g_assert_cmpuint(observed[counter], ==, 0);
        }
    } else {
        simt_run_load_chain(pdev, bar0, bar2);
        g_assert_cmpuint(perf_read(pdev, bar0,
                                  GPGPU_REG_SM_CYCLES_SUM_LO), >=,
                         perf_read(pdev, bar0,
                                  GPGPU_REG_DISPATCH_SIM_CYCLES_LO));
    }

    qpci_iounmap(pdev, bar0);
    qpci_iounmap(pdev, bar2);
}

static void gpgpu_register_nodes(void)
{
    QOSGraphEdgeOptions opts = {
        .extra_device_opts = "addr=04.0",
    };

    add_qpci_address(&opts, &(QPCIAddress) {
        .devfn = QPCI_DEVFN(4, 0),
        .vendor_id = GPGPU_VENDOR_ID,
        .device_id = GPGPU_DEVICE_ID,
    });

    /* 创建驱动节点 */
    qos_node_create_driver("gpgpu", gpgpu_create);
    qos_node_consumes("gpgpu", "pci-bus", &opts);
    qos_node_produces("gpgpu", "pci-device");

    /* 注册测试用例 */
    qos_add_test("device-id", "gpgpu", gpgpu_test_device_id, NULL);
    qos_add_test("vram-size", "gpgpu", gpgpu_test_vram_size, NULL);
    qos_add_test("global-ctrl", "gpgpu", gpgpu_test_global_ctrl, NULL);
    qos_add_test("dispatch-regs", "gpgpu", gpgpu_test_dispatch_regs, NULL);
    qos_add_test("vram-access", "gpgpu", gpgpu_test_vram_access, NULL);
    qos_add_test("dma-regs", "gpgpu", gpgpu_test_dma_regs, NULL);
    qos_add_test("irq-regs", "gpgpu", gpgpu_test_irq_regs, NULL);
    qos_add_test("trace-malformed-mailbox", "gpgpu",
                 gpgpu_test_trace_malformed_mailbox, NULL);

    /* CTRL 设备测试 (SIMT 上下文) */
    qos_add_test("simt-thread-id", "gpgpu", gpgpu_test_thread_id_regs, NULL);
    qos_add_test("simt-block-id", "gpgpu", gpgpu_test_block_id_regs, NULL);
    qos_add_test("simt-warp-lane", "gpgpu", gpgpu_test_warp_lane_regs, NULL);
    qos_add_test("simt-thread-mask", "gpgpu", gpgpu_test_thread_mask_reg, NULL);
    qos_add_test("simt-reset", "gpgpu", gpgpu_test_simt_reset, NULL);

    /* 内核执行测试 */
    qos_add_test("kernel-exec", "gpgpu", gpgpu_test_kernel_exec, NULL);
    qos_add_test("fp-kernel-exec", "gpgpu", gpgpu_test_fp_kernel_exec, NULL);
    qos_add_test("lp-convert", "gpgpu", gpgpu_test_lp_convert, NULL);
    qos_add_test("lp-convert-e5m2-e2m1", "gpgpu",
                 gpgpu_test_lp_convert_e5m2_e2m1, NULL);
    qos_add_test("lp-convert-saturate", "gpgpu",
                 gpgpu_test_lp_convert_saturate, NULL);
    qos_add_test("kmd-disabled-dispatch", "gpgpu",
                 gpgpu_test_disabled_dispatch, NULL);
    qos_add_test("kmd-invalid-geometry", "gpgpu",
                 gpgpu_test_invalid_geometry, NULL);
    qos_add_test("kmd-ring-lifecycle", "gpgpu",
                 gpgpu_test_ring_lifecycle, NULL);
    qos_add_test("kmd-command-ring", "gpgpu",
                 gpgpu_test_command_ring, NULL);
    qos_add_test("kmd-async-command-ring", "gpgpu",
                 gpgpu_test_async_command_ring, NULL);
    qos_add_test("kmd-dma-copy", "gpgpu",
                 gpgpu_test_dma_copy, NULL);
    qos_add_test("kmd-hang-reset", "gpgpu",
                 gpgpu_test_hang_reset, NULL);
    qos_add_test("kmd-fast-fusion", "gpgpu",
                 gpgpu_test_fast_fusion, NULL);
    qos_add_test("kmd-perf-counters", "gpgpu",
                 gpgpu_test_perf_counters, NULL);
    qos_add_test("kmd-vm-context-tlb", "gpgpu",
                 gpgpu_test_vm_context_tlb, NULL);
    qos_add_test("kmd-vm-range-invalidate", "gpgpu",
                 gpgpu_test_vm_range_invalidate, NULL);
    qos_add_test("kmd-warp-workers", "gpgpu",
                 gpgpu_test_warp_workers, NULL);
    qos_add_test("managed-replay", "gpgpu",
                 gpgpu_test_managed_replay, NULL);
    qos_add_test("managed-store-transaction", "gpgpu",
                 gpgpu_test_managed_store_transaction, NULL);
    qos_add_test("managed-indirect-resume", "gpgpu",
                 gpgpu_test_managed_indirect_resume, NULL);
    qos_add_test("managed-reset-waiting", "gpgpu",
                 gpgpu_test_managed_reset_waiting, NULL);
    qos_add_test("managed-abort", "gpgpu",
                 gpgpu_test_managed_abort, NULL);
    qos_add_test("managed-warp-progress", "gpgpu",
                 gpgpu_test_managed_warp_progress,
                 &(QOSGraphTestOptions) {
                     .before = managed_failure_log_before,
                 });
    qos_add_test("managed-fault-coalesce", "gpgpu",
                 gpgpu_test_managed_fault_coalesce, NULL);
    qos_add_test("managed-fault-serial", "gpgpu",
                 gpgpu_test_managed_fault_serial, NULL);
    qos_add_test("managed-access-groups", "gpgpu",
                 gpgpu_test_managed_access_groups, NULL);
    qos_add_test("managed-waiting-fatal", "gpgpu",
                 gpgpu_test_managed_waiting_fatal, NULL);
    qos_add_test("managed-divergence", "gpgpu",
                 gpgpu_test_managed_divergence, NULL);

#define ADD_SIMT_TEST(name, value) \
    qos_add_test("simt-scheduler-" name, "gpgpu", \
                 gpgpu_test_simt_scheduler, &(QOSGraphTestOptions) { \
                     .arg = (void *)(uintptr_t)(value), \
                 })
    qos_add_test("simt-scheduler-model-abi-properties", "gpgpu",
                 gpgpu_test_simt_scheduler, &(QOSGraphTestOptions) {
                     .arg = (void *)(uintptr_t)SIMT_MODEL_ABI,
                     .edge.extra_device_opts =
                         "resident_warps_per_sm=32,"
                         "global_mem_latency_cycles=1000000",
                 });
    qos_add_test("simt-scheduler-zero-latency", "gpgpu",
                 gpgpu_test_simt_scheduler, &(QOSGraphTestOptions) {
                     .arg = (void *)(uintptr_t)SIMT_ZERO_LATENCY,
                     .edge.extra_device_opts = "global_mem_latency_cycles=0",
                 });
    ADD_SIMT_TEST("static-map-slot-reuse", SIMT_SLOT_REUSE);
    ADD_SIMT_TEST("load-independent-issue", SIMT_LOAD_INDEPENDENT);
    ADD_SIMT_TEST("min-pc-no-skip", SIMT_MIN_PC_BLOCK);
    ADD_SIMT_TEST("raw-scoreboard", SIMT_RAW);
    ADD_SIMT_TEST("waw-scoreboard", SIMT_WAW);
    ADD_SIMT_TEST("x0-f0-semantics", SIMT_X0_F0);
    ADD_SIMT_TEST("load-widths", SIMT_LOAD_WIDTHS);
    ADD_SIMT_TEST("cross-page-permission", SIMT_CROSS_PAGE);
    ADD_SIMT_TEST("multiple-outstanding", SIMT_MULTI_LOAD);
    ADD_SIMT_TEST("completion-queue-full", SIMT_QUEUE_FULL);
    ADD_SIMT_TEST("branch-jalr-store", SIMT_BRANCH_JALR_STORE);
    ADD_SIMT_TEST("fmadd-selector", SIMT_FMADD_SELECTOR);
    ADD_SIMT_TEST("shuffle-donor", SIMT_SHUFFLE);
    ADD_SIMT_TEST("divergence-lane-mask", SIMT_DIVERGENCE);
    ADD_SIMT_TEST("load-store-issue-value", SIMT_ISSUE_VALUE);
    ADD_SIMT_TEST("fault-next-dispatch-clean", SIMT_FAULT_CLEAN);
    ADD_SIMT_TEST("ring-fence-irq-once", SIMT_RING_ONCE);
    ADD_SIMT_TEST("perf-reset-determinism", SIMT_PERF_DETERMINISM);
    qos_add_test("simt-scheduler-resident-one-cycles", "gpgpu",
                 gpgpu_test_simt_scheduler, &(QOSGraphTestOptions) {
                     .arg = (void *)(uintptr_t)SIMT_RESIDENT_MODEL,
                     .edge.extra_device_opts = "resident_warps_per_sm=1",
                 });
#undef ADD_SIMT_TEST
}

libqos_init(gpgpu_register_nodes);

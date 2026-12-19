// SPDX-License-Identifier: GPL-2.0
#include <linux/iommu.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/verification.h>
#include <linux/key.h>
#include <linux/cred.h>
#include <drm/drm_accel.h>
#include <drm/drm_drv.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_gem.h>
#include "tgpu.h"
#include "tgpu_trace.h"

/* Enabled by the development init only. Keep normal probe and reset quiet. */
static bool log_boot;
module_param(log_boot, bool, 0400);
MODULE_PARM_DESC(log_boot, "Report PCI, interrupt and queue setup during probe");

#define tgpu_probe_log(dev, fmt, ...)                            \
    do {                                                         \
        if (log_boot)                                            \
            dev_printk(KERN_DEBUG, dev, fmt, ##__VA_ARGS__);     \
    } while (0)

static int tgpu_exec(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct tgpu_ctx *c = file->driver_priv;
    struct tgpu_card *d = c->card;
    struct tgpu_request *r = data;
    int ret, idx;

    if (r->abi != TGPU_LINUX_ABI || r->flags)
        return -EINVAL;
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;

    mutex_lock(&d->lock);
    r->context = c->id;
    r->generation = c->generation;
    r->seqno = 0;
    if (READ_ONCE(d->stopping) || d->offline || c->generation != d->generation) {
        ret = -EIO;
    } else if (r->op == TGPU_OP_MODEL) {
        ret = capable(CAP_SYS_RAWIO) ? tgpu_map_model(c, r) : -EPERM;
    } else if (r->op == TGPU_OP_PERF) {
        ret = -EPERM;
        if (capable(CAP_SYS_RAWIO)) {
            r->size = rd_pair(d, REG(PERF_FAST_LO));
            r->offset = rd_pair(d, REG(PERF_DOORBELLS_LO));
            r->ticket = rd_pair(d, REG(PERF_EXEC_NS_LO));
            ret = 0;
        }
    } else if (r->op == TGPU_OP_INFO) {
        r->size = (u64)d->npages * PAGE64;
        ret = 0;
    } else if (r->op == TGPU_OP_FAST_BATCH ||
               r->op == TGPU_OP_H2D || r->op == TGPU_OP_D2H ||
               r->op == TGPU_OP_D2D || r->op == TGPU_OP_LAUNCH) {
        ret = tgpu_submit(c, r);
    } else {
        ret = tgpu_memory(c, r);
    }
    mutex_unlock(&d->lock);
    drm_dev_exit(idx);
    return ret;
}

static const struct drm_ioctl_desc tgpu_ioctls[] = {
    DRM_IOCTL_DEF_DRV(TGPU_EXEC, tgpu_exec, DRM_RENDER_ALLOW),
};
DEFINE_DRM_ACCEL_FOPS(tgpu_fops);
static const struct drm_driver tgpu_driver = {
    .driver_features = DRIVER_COMPUTE_ACCEL | DRIVER_GEM,
    .open = tgpu_open,
    .postclose = tgpu_close,
    .ioctls = tgpu_ioctls,
    .num_ioctls = ARRAY_SIZE(tgpu_ioctls),
    .fops = &tgpu_fops,
    .name = "tgpu",
    .desc = "TGPU virtual RV32 SIMT accelerator",
    .major = 1,
};

static void tgpu_free_vectors(void *arg)
{
    pci_free_irq_vectors(arg);
}

static void tgpu_release_fw(void *arg)
{
    release_firmware(arg);
}

/* Reserve before any BO allocation. Only a full pair can be mapped. */
static int tgpu_reserve_blob(struct tgpu_card *d, u64 base, u64 bytes,
                             u32 *phys, u32 *size)
{
    u32 first, pages;

    if (!bytes)
        return 0;
    if (base > U32_MAX || bytes > U32_MAX || !IS_ALIGNED(base, PAGE64) ||
        base + bytes > (u64)d->npages * PAGE64)
        return -EINVAL;
    first = base / PAGE64;
    pages = DIV_ROUND_UP_ULL(bytes, PAGE64);
    if (find_next_bit(d->used, d->npages, first) < first + pages)
        return -EINVAL;
    bitmap_set(d->used, first, pages);
    *phys = base;
    *size = bytes;
    return 0;
}

/*
 * The current submitter holds lock through the last fence or a synchronous
 * reset on timeout. Leave its IRQs live until then. Never take lock from
 * the ISR, and never wait for the ISR with irq_lock held.
 */
static void tgpu_quiesce(struct pci_dev *pci)
{
    struct tgpu_card *d = pci_get_drvdata(pci);
    unsigned long flags;
    u16 command;
    u32 before;
    int i, ret = 0;

    WRITE_ONCE(d->stopping, true);
    mutex_lock(&d->lock);
    if (d->irq_quiesced)
        goto out;

    before = d->generation;
    trace_tgpu_job("stop_drained", pci_dev_id(pci), before, 0, 0, 0, 0, 0, 0);
    d->offline = true;
    spin_lock_irqsave(&d->irq_lock, flags);
    d->irq_quiesced = true;
    if (!pci_channel_offline(pci)) {
        wr(d, REG(IRQ_ENABLE), 0);
        rd(d, REG(IRQ_ENABLE));
    }
    spin_unlock_irqrestore(&d->irq_lock, flags);

    /* An ISR past ACK may still be submitting a Trace mailbox DMA. */
    for (i = 0; i < 4; i++)
        synchronize_irq(pci_irq_vector(pci, i));
    trace_tgpu_job("stop_irqs", pci_dev_id(pci), before, 0, 0, 0, 0, 0, 0);

    if (pci_channel_offline(pci)) {
        ret = -ENODEV;
    } else {
        /* The model joins old workers and cancels both BHs on reset. */
        wr(d, REG(GLOBAL_CTRL), GPGPU_CTRL_RESET);
        d->generation = rd(d, REG(RESET_GENERATION));
        if (d->generation != before + 1 || rd(d, REG(RING_CTRL)) ||
            rd(d, REG(COPY_RING_CTRL)) || rd(d, REG(IRQ_ENABLE)) ||
            (rd(d, REG(GLOBAL_STATUS)) & GPGPU_STATUS_BUSY))
            ret = -EIO;
        pci_clear_master(pci);
        if (pci_read_config_word(pci, PCI_COMMAND, &command) ||
            (command & PCI_COMMAND_MASTER))
            ret = -EIO;
    }
    trace_tgpu_job("stop_done", pci_dev_id(pci), d->generation, 0, 0, 0, 0, 0, ret);
    if (ret)
        dev_err(&pci->dev, "stop unconfirmed: %d\n", ret);
    else
        dev_notice(&pci->dev, "stopped: rings=off IRQ=off BME=0 gen=%u->%u\n",
                   before, d->generation);
out:
    mutex_unlock(&d->lock);
}

/* Sample read-only status before DRM publishes the device to clients. */
static void tgpu_probe_snapshot(struct tgpu_card *d)
{
    struct device *dev = &d->pci->dev;
    struct iommu_group *group;
    u16 command, link;

    if (!log_boot)
        return;
    group = iommu_group_get(dev);
    if (group) {
        tgpu_probe_log(dev, "IOMMU group=%d\n", iommu_group_id(group));
        iommu_group_put(group);
    }
    if (!pci_read_config_word(d->pci, PCI_COMMAND, &command))
        tgpu_probe_log(dev, "PCI_COMMAND=%#x MEM=%d BME=%d\n", command,
                       !!(command & PCI_COMMAND_MEMORY), !!(command & PCI_COMMAND_MASTER));
    if (pci_is_pcie(d->pci) && !pcie_capability_read_word(d->pci, PCI_EXP_LNKSTA, &link))
        tgpu_probe_log(dev, "PCIe LnkSta=%#x speed-code=%u width=x%u\n", link,
                       link & PCI_EXP_LNKSTA_CLS, (link & PCI_EXP_LNKSTA_NLW) >> 4);
    tgpu_probe_log(dev, "device id=%#x version=%#x control=%#x status=%#x\n",
                   rd(d, REG(DEV_ID)), rd(d, REG(DEV_VERSION)),
                   rd(d, REG(GLOBAL_CTRL)), rd(d, REG(GLOBAL_STATUS)));
    tgpu_probe_log(dev, "IRQ enable=%#x pending=%#x\n",
                   rd(d, REG(IRQ_ENABLE)), rd(d, REG(IRQ_STATUS)));
    tgpu_probe_log(dev, "weights VRAM offset=%#x bytes=%u\n", d->weights.phys, d->weights.bytes);
    tgpu_probe_log(dev, "sincos VRAM offset=%#x bytes=%u\n", d->sincos.phys, d->sincos.bytes);
    tgpu_probe_log(dev, "compute ring base=%#llx entries=%u control=%#x\n",
                   rd_pair(d, REG(RING_BASE_LO)), rd(d, REG(RING_SIZE)), rd(d, REG(RING_CTRL)));
    tgpu_probe_log(dev, "compute head=%u tail=%u completed=%llu fault=%llu\n",
                   rd(d, REG(RING_HEAD)), rd(d, REG(RING_TAIL)),
                   rd_pair(d, REG(COMPLETED_SEQ_LO)), rd_pair(d, REG(FAULT_SEQ_LO)));
    tgpu_probe_log(dev, "copy ring base=%#llx entries=%u control=%#x\n",
                   rd_pair(d, REG(COPY_RING_BASE_LO)), rd(d, REG(COPY_RING_SIZE)),
                   rd(d, REG(COPY_RING_CTRL)));
    tgpu_probe_log(dev, "copy head=%u tail=%u completed=%llu fault=%llu\n",
                   rd(d, REG(COPY_RING_HEAD)), rd(d, REG(COPY_RING_TAIL)),
                   rd_pair(d, REG(COPY_COMPLETED_SEQ_LO)), rd_pair(d, REG(COPY_FAULT_SEQ_LO)));
    tgpu_probe_log(dev, "GPUVM selected=%u generation=%u control=%#x\n",
                   rd(d, REG(VM_CONTEXT_SELECT)), rd(d, REG(VM_GENERATION)), rd(d, REG(VM_CONTROL)));
    tgpu_probe_log(dev, "managed fault status=%#x records=%u\n",
                   rd(d, REG(MANAGED_FAULT_STATUS)), rd(d, REG(MANAGED_FAULT_RECORD_COUNT)));
    tgpu_probe_log(dev, "SIMT model=%u workers=%u resident_warps_per_sm=%u\n",
                   rd(d, REG(SIMT_MODEL_VERSION)), rd(d, REG(WARP_WORKERS)),
                   rd(d, REG(RESIDENT_WARPS_PER_SM)));
    tgpu_probe_log(dev, "model clock_hz=%u memory_latency_cycles=%u\n",
                   rd(d, REG(MODEL_CLOCK_HZ)), rd(d, REG(GLOBAL_MEM_LATENCY_CYCLES)));
    tgpu_probe_log(dev, "trace status=%#x mailbox=%s\n", rd(d, REG(TRACE_STATUS)),
                   d->mailbox ? "allocated" : "absent");
}

static int tgpu_probe(struct pci_dev *pci, const struct pci_device_id *id)
{
    struct device *dev = &pci->dev;
    struct tgpu_card *d;
    struct iommu_domain *domain;
    int ret, i;

    tgpu_probe_log(dev, "probe vendor=%04x device=%04x revision=%02x\n",
                   pci->vendor, pci->device, pci->revision);
    domain = iommu_get_domain_for_dev(dev);
    if (!domain || !iommu_is_dma_domain(domain))
        return dev_err_probe(dev, -ENODEV, "translated DMA domain required\n");
    ret = pcim_enable_device(pci);
    if (ret)
        return ret;
    if (pci_resource_len(pci, 0) < SZ_1M || pci_resource_len(pci, 4) < 8 ||
        pci_resource_len(pci, 2) <= VRAM_RESERVED || pci_resource_len(pci, 2) > SZ_4G)
        return -ENODEV;
    ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
    if (ret)
        return ret;
    tgpu_probe_log(dev, "IOMMU domain type=%u DMA mask=%#llx coherent=%#llx\n",
                   domain->type, dma_get_mask(dev), dev->coherent_dma_mask);
    for (i = 0; i <= 4; i += 2)
        tgpu_probe_log(dev, "BAR%d %pR\n", i, &pci->resource[i]);
    d = devm_drm_dev_alloc(dev, &tgpu_driver, struct tgpu_card, drm);
    if (IS_ERR(d))
        return PTR_ERR(d);
    d->pci = pci;
    mutex_init(&d->lock);
    spin_lock_init(&d->irq_lock);
    init_waitqueue_head(&d->wait);
    d->npages = pci_resource_len(pci, 2) / PAGE64;
    bitmap_set(d->used, 0, VRAM_RESERVED / PAGE64);
    d->ctrl = pcim_iomap_region(pci, 0, "tgpu");
    if (IS_ERR(d->ctrl))
        return PTR_ERR(d->ctrl);
    d->vram = pcim_iomap_region(pci, 2, "tgpu");
    if (IS_ERR(d->vram))
        return PTR_ERR(d->vram);
    d->doorbell = pcim_iomap_region(pci, 4, "tgpu");
    if (IS_ERR(d->doorbell))
        return PTR_ERR(d->doorbell);
    if (rd(d, REG(DEV_ID)) != GPGPU_DEV_ID_VALUE ||
        rd(d, REG(DEV_CAPS)) != GPGPU_ABI_VERSION ||
        rd_pair(d, REG(VRAM_SIZE_LO)) != pci_resource_len(pci, 2))
        return -EPROTO;
    tgpu_probe_log(dev, "MMIO verified ABI=%u VRAM pages=%u reserved=%u page_size=%u\n",
                   GPGPU_ABI_VERSION, d->npages, VRAM_RESERVED / PAGE64, PAGE64);
    ret = tgpu_reserve_blob(d, rd_pair(d, REG(PRELOAD_BASE_LO)),
                            rd_pair(d, REG(PRELOAD_SIZE_LO)),
                            &d->weights.phys, &d->weights.bytes);
    if (!ret)
        ret = tgpu_reserve_blob(d, rd(d, REG(SINCOS_BASE_LO)),
                                rd(d, REG(SINCOS_SIZE_LO)),
                                &d->sincos.phys, &d->sincos.bytes);
    if (ret)
        return dev_err_probe(dev, ret, "invalid model preload range\n");
    ret = tgpu_load_firmware(d);
    if (ret)
        return dev_err_probe(dev, ret, "RV32 firmware refused\n");
    tgpu_probe_log(dev, "RV32 PKCS#7 verified bytes=%zu kernels=%u\n",
                   d->fw->size, GPU_KERNEL_COUNT);
    ret = devm_add_action_or_reset(dev, tgpu_release_fw, (void *)d->fw);
    if (ret)
        return ret;
    wr(d, REG(IRQ_ENABLE), 0);
    if (rd(d, REG(TRACE_STATUS)) & GPGPU_TRACE_STATUS_ENABLED) {
        d->mailbox = dmam_alloc_coherent(dev, sizeof(*d->mailbox),
                                         &d->mailbox_dma, GFP_KERNEL);
        if (!d->mailbox)
            return -ENOMEM;
    }
    ret = pci_alloc_irq_vectors(pci, 4, 4, PCI_IRQ_MSIX);
    if (ret < 0)
        return dev_err_probe(dev, ret, "four MSI-X vectors required\n");
    ret = devm_add_action_or_reset(dev, tgpu_free_vectors, pci);
    if (ret)
        return ret;
    for (i = 0; i < 4; i++) {
        ret = devm_request_irq(dev, pci_irq_vector(pci, i), tgpu_irq,
                               0, "tgpu", d);
        if (ret)
            return ret;
        tgpu_probe_log(dev, "MSI-X vector=%d irq=%d registered\n",
                       i, pci_irq_vector(pci, i));
    }
    pci_set_drvdata(pci, d);
    pci_set_master(pci);
    tgpu_init_hw(d);
    tgpu_probe_log(dev, "reset generation=%u firmware VRAM offset=%#x\n",
                   d->generation, CODE_VA);
    tgpu_probe_snapshot(d);
    ret = drm_dev_register(&d->drm, 0);
    if (ret) {
        tgpu_quiesce(pci);
        return ret;
    }
    dev_info(dev, "accel%d, %u MiB, translated DMA, 4 MSI-X, signed RV32\n",
             d->drm.accel->index, d->npages / 16);
    return 0;
}

static void tgpu_remove(struct pci_dev *pci)
{
    struct tgpu_card *d = pci_get_drvdata(pci);

    WRITE_ONCE(d->stopping, true);
    drm_dev_unplug(&d->drm);
    tgpu_quiesce(pci);
}

static const struct pci_device_id tgpu_ids[] = {
    { PCI_DEVICE(GPGPU_VENDOR_ID, GPGPU_DEVICE_ID) },
    {}
};
MODULE_DEVICE_TABLE(pci, tgpu_ids);
static struct pci_driver tgpu_pci = {
    .name = "tgpu",
    .id_table = tgpu_ids,
    .probe = tgpu_probe,
    .remove = tgpu_remove,
    .shutdown = tgpu_quiesce,
    .err_handler = &tgpu_aer,
};
module_pci_driver(tgpu_pci);
MODULE_FIRMWARE("tgpu/rv32.bin");
MODULE_FIRMWARE("tgpu/rv32.p7s");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TGPU Linux PCIe compute accelerator");

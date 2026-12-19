# 第07章　从设备树到 PCI 驱动绑定

Linux 发现六张 TGPU 卡要做两次匹配。第一次在平台总线上，按设备树的 `compatible` 找到 PCIe 主桥驱动。第二次在 PCI 总线上，按每张卡的 Vendor ID 和 Device ID 找到 GPU 驱动。下面用第一张卡的三行启动日志来对照。

```text
pci-host-generic 30000000.pci: PCI host bridge to bus 0000:00
pci 0000:01:00.0: [1234:1337] type 00 class 0x030200 PCIe Endpoint
tgpu 0000:01:00.0: accel0, 4096 MiB, translated DMA, 4 MSI-X, signed RV32
```

## 1. 第一次匹配，找到配置空间的入口

### 1.1 平台总线怎么认识主桥

- **位置**　[平台总线](../../linux-6.18/drivers/base/platform.c) 的 `platform_match` 和通用主桥驱动的 `gen_pci_of_match`。
- **输入**　设备树里的主桥节点。`reg` 给出 ECAM 的地址和大小，`bus-range` 给出总线号范围，`ranges` 指定可分配的资源窗口。
- **作用**　平台总线通过 `of_driver_match_device` 对照匹配表。命中 `pci-host-ecam-generic` 后取出对应的配置空间访问方法。

[`pci-host-generic.c`](../../linux-6.18/drivers/pci/controller/pci-host-generic.c) · 第 61–66 行

```c
static const struct of_device_id gen_pci_of_match[] = {
	{ .compatible = "pci-host-cam-generic",
	  .data = &gen_pci_cfg_cam_bus_ops },

	{ .compatible = "pci-host-ecam-generic",
	  .data = &pci_generic_ecam_ops },
```

再看同一个文件里哪个函数接手这个平台设备。

[`pci-host-generic.c`](../../linux-6.18/drivers/pci/controller/pci-host-generic.c) · 第 81–89 行

```c
static struct platform_driver gen_pci_driver = {
	.driver = {
		.name = "pci-host-generic",
		.of_match_table = gen_pci_of_match,
	},
	.probe = pci_host_common_probe,
	.remove = pci_host_common_remove,
};
module_platform_driver(gen_pci_driver);
```

`pci_host_common_probe` 收到的是主桥。它分配 `pci_host_bridge`，带上匹配表指定的 `pci_generic_ecam_ops`，再交给公共初始化代码。

[`pci-host-common.c`](../../linux-6.18/drivers/pci/controller/pci-host-common.c) · 第 85–94 行

```c
int pci_host_common_probe(struct platform_device *pdev)
{
	const struct pci_ecam_ops *ops;

	ops = of_device_get_match_data(&pdev->dev);
	if (!ops)
		return -ENODEV;

	return pci_host_common_init(pdev, ops);
}
```

### 1.2 主桥怎样读到第一张卡的 ID

ECAM 给一个功能留 4 KiB，一个设备号最多有 8 个功能，一条总线有 32 个设备号。每增加一个总线号，配置窗口就向后移动 1 MiB。本机从总线 0 开始，基址为 `0x30000000`。第一张卡 `01:00.0` 的配置空间就从 `0x30100000` 开始。

```text
Vendor ID     0x30100000     16 位，值为 0x1234
Device ID     0x30100002     16 位，值为 0x1337
BAR0 低位     0x30100010     分配后记录寄存器窗口基址及属性
BAR0 高位     0x30100014     64 位基址的高 32 位
```

读 `0x30100010` 得到 BAR0 的配置值。要读卡里的状态寄存器，应使用 Linux 后来分给 BAR0 的地址，再加寄存器偏移。两次访问分别落在配置空间和设备窗口。

## 2. 第二次匹配，给每张卡绑定驱动

### 2.1 PCI 核心先建立设备对象

`pci_host_common_init` 最后进入 `pci_host_probe`。按下面三个调用读代码。

1. `pci_scan_root_bus_bridge` 扫描根总线及下游总线，为发现的功能建立 `pci_dev`。
2. `pci_assign_unassigned_root_bus_resources` 为还没有地址的 BAR 分配资源。
3. `pci_bus_add_devices` 将设备加入驱动模型，已注册的驱动就可以参与匹配。

[`probe.c`](../../linux-6.18/drivers/pci/probe.c) · 第 3260–3290 行

```c
int pci_host_probe(struct pci_host_bridge *bridge)
{
	struct pci_bus *bus, *child;
	int ret;

	pci_lock_rescan_remove();
	ret = pci_scan_root_bus_bridge(bridge);
	pci_unlock_rescan_remove();
	if (ret < 0) {
		dev_err(bridge->dev.parent, "Scanning root bridge failed");
		return ret;
	}

	bus = bridge->bus;

	/* If we must preserve the resource configuration, claim now */
	if (bridge->preserve_config)
		pci_bus_claim_resources(bus);

	/*
	 * Assign whatever was left unassigned. If we didn't claim above,
	 * this will reassign everything.
	 */
	pci_assign_unassigned_root_bus_resources(bus);

	list_for_each_entry(child, &bus->children, node)
		pcie_bus_configure_settings(child);

	pci_lock_rescan_remove();
	pci_bus_add_devices(bus);
	pci_unlock_rescan_remove();
```

### 2.2 为什么六张卡只需要一张匹配表

[PCI 核心](../../linux-6.18/drivers/pci/pci-driver.c) 调用 `pci_match_device`，把枚举读到的 `1234:1337` 与 `tgpu_ids` 比较。匹配后把这张卡的 `pci_dev` 和命中的表项交给 `tgpu_probe`。

[`tgpu_drv.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) · 第 209–221 行

```c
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
    .err_handler = &tgpu_aer,
};
module_pci_driver(tgpu_pci);
```

这组 ID 来自 QEMU 的 `gpgpu_class_init`。六张卡共用类定义，每次 `gpgpu_realize` 都会初始化一个独立实例。所以同一个 `probe` 会收到六个不同的设备对象。

[`gpgpu.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu.c) · 第 1979–1992 行

```c
static void gpgpu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);

    pc->realize = gpgpu_realize;
    pc->exit = gpgpu_exit;
    pc->config_write = gpgpu_write_config;
    pc->vendor_id = GPGPU_VENDOR_ID;
    pc->device_id = GPGPU_DEVICE_ID;
    pc->revision = GPGPU_REVISION;
    pc->class_id = GPGPU_CLASS_CODE;

    device_class_set_legacy_reset(dc, gpgpu_reset);
```

## 3. tgpu_probe 把卡交给应用前做了什么

第一步检查 DMA 是否经过地址翻译，启用设备，核对各个 BAR 的长度，设置 64 位 DMA 地址能力。BAR4 要容纳两个 32 位门铃，长度至少为 8 字节。

[`tgpu_drv.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) · 第 104–127 行

```c
static int tgpu_probe(struct pci_dev *pci, const struct pci_device_id *id)
{
    struct device *dev = &pci->dev;
    struct tgpu_card *d;
    struct iommu_domain *domain;
    int ret, i;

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
    d = devm_drm_dev_alloc(dev, &tgpu_driver, struct tgpu_card, drm);
    if (IS_ERR(d))
        return PTR_ERR(d);
    d->pci = pci;
    mutex_init(&d->lock);
```

第二步创建 DRM Accel 对象，调用 `pcim_iomap_region` 映射三个窗口，核对 ABI、显存容量并加载已签名的程序包。第三步申请四个 MSI-X 向量，注册中断，打开总线主控，再初始化设备和两条命令环。最后 `drm_dev_register` 才向用户空间提供入口。

[`tgpu_drv.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_drv.c) · 第 167–191 行

```c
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
    }
    pci_set_drvdata(pci, d);
    pci_set_master(pci);
    tgpu_init_hw(d);
    ret = drm_dev_register(&d->drm, 0);
    if (ret) {
        wr(d, REG(IRQ_ENABLE), 0);
        pci_clear_master(pci);
        return ret;
    }
    dev_info(dev, "accel%d, %u MiB, translated DMA, 4 MSI-X, signed RV32\n",
             d->drm.accel->index, d->npages / 16);
    return 0;
}
```

移除时先用 `drm_dev_unplug` 拦住新请求，再停中断、复位设备、关闭总线主控。托管资源随解绑释放。

## 4. 有 PCI 设备却没有 accel 节点

在客体里依次查设备 ID、驱动链接和节点。

```sh
dev=/sys/bus/pci/devices/0000:01:00.0
cat "$dev/vendor" "$dev/device"
ls -l "$dev/driver"
ls -l /dev/accel/
```

在宿主运行 `make test` 后，可对照以下两组日志。六张卡都应出现。若缺少设备身份，回查[根端口与高位窗口](../part-01-boot/02-machine.md)。若已有 ID，日志却显示 `translated DMA domain required`，先查 IOMMU。若只分到一个 MSI-X 向量，也会在注册节点前退出。

```bash
log=build/linux-stack/test-logs/linux.log
grep -F '[1234:1337]' "$log"
grep -F 'translated DMA, 4 MSI-X, signed RV32' "$log"
```

### 4.1 实例　串口提示 id 0x8 找不到映射，为什么六张卡都能工作

默认镜像的启动记录里有这样一行。

```text
OF: /soc/pci@30000000: no iommu-map translation for id 0x8 on (null)
```

看到地址翻译告警，先查这次请求来自哪个 PCI 功能。不能把其中的 8 当成第八张卡，也不能直接拿它去对照 Linux 的 IOMMU 分组号。

1. **查设备位置。** PCI 的 Requester ID 由总线号、设备号、功能号拼成。`00:01.0` 的编号为 `0x0008`，正是 [virt.sh](../../platform/qemu/virt.sh) 挂载的 IOMMU 自己。NVMe 在 `00:02.0`，对应 `0x0010`。第一张 GPU 在 `01:00.0`，对应 `0x0100`。
2. **查设备树。** 在宿主机读取本轮制盘使用的表。每四个数是一组，依次为起始 RID、IOMMU 的 phandle、映射起点、覆盖数量。命令按十六进制打印。

```bash
fdtget -tx build/linux-stack/virt.dtb /soc/pci@30000000 iommu-map
```

```text
0 8000 0 8 9 8000 9 fff7
```

3. **解释结果。** [QEMU 生成设备树](../../qemu-10.2.50/hw/riscv/virt.c)时把范围拆成了两段。第一段覆盖 0～7，第二段从 9 开始，恰好跳过 IOMMU 本身。NVMe 和六个 GPU 的 RID 均落在第二段。
4. **回到驱动确认。** 在同一份日志中搜索 `tgpu 0000:01:00.0: accel0`，可以看到 `translated DMA`。这才是该卡通过驱动检查的证据。若报错 ID 指向 `0x0100`，就需要检查该端点的映射和探测结果，不能照搬上面的判断。

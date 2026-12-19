# VirtualGPGPU · 从 RISC-V 启动到六卡推理

整套系统分三个阶段运行。先由固件选定启动槽并加载 Linux，再由 Linux 发现六张 PCIe 卡并装好驱动，最后由应用分配显存、提交计算、取回结果。第一次阅读可以按这个顺序走一遍。已经有报错时，可以直接从最后一条正常日志往下查。

## 1. 从上电到进入 Linux

[第 03 章　从复位到 Linux 串口](part-01-boot/03-boot.md) 按一轮开机的先后顺序讲解。第一次阅读，可以先在宿主机按[第 01 章](part-01-boot/01-first-run.md)构建并执行 `make run`，把这三段日志和屏幕上的输出逐段对起来。

1. **启动准备**　从 `TGPU BROM` 读到 `U-Boot 2025.10`。第 1.1～1.6 节介绍 BROM、SE、PM、SPL、OpenSBI 和 U-Boot 各自在哪里运行，怎样把下一段代码交给 CPU。想查公钥和固件包的位置，参照[第 04 章](part-02-security/04-trust.md)。
2. **系统加载**　从 `S1 misc committed` 读到 `Starting kernel`。第 2.1 节按两个槽的实际状态推演选择过程。第 2.2 节跟踪 S2 怎样验镜像、组装 ramdisk 和设备树，再由 `booti` 进入 Linux。核对实物可以查看[设备树](part-01-boot/02-machine.md)和[磁盘布局](part-02-security/05-slots.md)。
3. **用户空间初始化**　从 `/init` 读到 `OS slot A confirmed` 或 `OS slot B confirmed`。第 3 节用一次 `system_a` 读取解释动态分区和块校验，再跟着 `/sbin/init` 看哪一项检查会阻止系统确认成功。第 4 节对照异常串口，完整复现实验见[第 06 章](part-02-security/06-security-tests.md)。

QEMU 10.2.50 在宿主机上运行，虚拟机里是 RV64 Linux 6.18。宿主命令从仓库根目录执行，客体命令等开发镜像出现串口 shell 后再输入。只跑向量加无需下载模型。

## 2. 从应用提交到取回结果

按[第 01 章](part-01-boot/01-first-run.md)在卡 0 上运行 `tgpu-vec-add 0`。最后一个线程从 A 取 31，从 B 取 63，写入 94。再运行 `tgpu-vec-add 0 managed`，结果相同，但第一次访问三个数组时会多出三次缺页。对照两次执行可以查清下面六件事。

| 要回答的问题 | 去哪里看 | 亲手验证 |
| --- | --- | --- |
| 进程怎样找到卡 0 | [两次设备匹配](part-03-pcie/07-enumeration.md) | 把串口里的 `01:00.0` 和 `accel0` 对上 |
| 谁收到命令，谁搬运数据 | [C-model 总图](part-03-pcie/08-c-model.md) | 区分一次 BAR 写入和一次主存 DMA |
| 第 31 个线程算了什么 | [RV32 向量加](part-06-simt/20-warp.md) | 找出两次读和一次写用到的 `0x7c` 偏移 |
| 在哪里等计算结束 | [MSI-X 与 Fence](part-03-pcie/11-completion.md)、[跨流依赖](part-05-runtime/18-events.md) | 分清设备完成序号、流的 ticket 和回读完成 |
| 为什么只取 128 字节却要搬一整页 | [Managed 迁移图](part-04-gpuvm/15-managed.md) | 对比两次运行的缺页记录与最后一个结果 |
| 如何证明是同一笔工作 | [事件关联](part-07-trace/23-timeline.md) | 在日志中分开序号相同的 Compute 和 Copy |

## 3. 根据现象定位源码

- **六张卡没有全部出现**　先确认[根端口和资源窗口](part-01-boot/02-machine.md)，再看[主桥和端点分别匹配到哪个驱动](part-03-pcie/07-enumeration.md)。日志中已有 `1234:1337` 时，优先查看 `tgpu_probe` 返回的错误。
- **上传失败或计算报缺页**　传主存数据查 [PCI DMA 和 IOMMU](part-03-pcie/09-dma.md)，程序执行读写显存查 [GPU 页表](part-04-gpuvm/13-translation.md)。先定位发起访问的一端，再查相应地址。
- **结果正确但耗时变长**　用[时间线](part-07-trace/25-perfetto.md)区分排队、执行和唤醒。RV32 指令等待看[模型周期](part-07-trace/24-cycle.md)，Qwen 则看[算子批量提交](part-08-inference/28-host-fast.md)和[跨卡拷贝](part-08-inference/29-sharding.md)。

每段源码上方的文件名可打开对应文件。终端中也可以执行 `make where TOPIC=缺页` 或 `make where TOPIC=tgpu_submit` 查路径和行号。章节里的地址、序号和时间样本用于演算，复现时以自己这一轮的设备和日志为准。

## 第一单元 · 启动一台六卡 Linux 主机

- [第01章　编译系统，跑通向量加](part-01-boot/01-first-run.md)
- [第02章　QEMU virt 与六卡拓扑](part-01-boot/02-machine.md)
- [第03章　从复位到 Linux 串口](part-01-boot/03-boot.md)

## 第二单元 · 安全启动与系统回退

- [第04章　OTP、GBI 与固件验签](part-02-security/04-trust.md)
- [第05章　NVMe 双槽与 dm-verity](part-02-security/05-slots.md)
- [第06章　驱动签名与安全启动实验](part-02-security/06-security-tests.md)

## 第三单元 · PCIe 与内核驱动

- [第07章　从设备树到 PCI 驱动绑定](part-03-pcie/07-enumeration.md)
- [第08章　GPGPU C-model 与三个 BAR](part-03-pcie/08-c-model.md)
- [第09章　PCIe DMA 与 IOMMU](part-03-pcie/09-dma.md)
- [第10章　双命令环与 Doorbell](part-03-pcie/10-ring.md)
- [第11章　MSI-X、Fence 与单卡复位](part-03-pcie/11-completion.md)

## 第四单元 · GPU 内存与缺页恢复

- [第12章　Context、BO 与显存分配](part-04-gpuvm/12-context.md)
- [第13章　两级 GPU 页表与 TLB](part-04-gpuvm/13-translation.md)
- [第14章　VM_BIND 与访问权限](part-04-gpuvm/14-bind.md)
- [第15章　Managed 缺页、迁移与重试](part-04-gpuvm/15-managed.md)

## 第五单元 · 用户态 Runtime

- [第16章　从 tgpu 接口到 ioctl](part-05-runtime/16-ioctl.md)
- [第17章　Stream 队列与异步提交](part-05-runtime/17-streams.md)
- [第18章　Event 依赖与同步范围](part-05-runtime/18-events.md)

## 第六单元 · SIMT 执行与调度

- [第19章　固件装载与 DISPATCH](part-06-simt/19-dispatch.md)
- [第20章　RV32 向量加与分支重汇合](part-06-simt/20-warp.md)
- [第21章　线程块划分与 Warp Shuffle](part-06-simt/21-cta.md)
- [第22章　Worker 调度与 Scoreboard](part-06-simt/22-worker.md)

## 第七单元 · Trace 与性能分析

- [第23章　跟踪一次提交的时间线](part-07-trace/23-timeline.md)
- [第24章　从模型周期分析 Warp 等待](part-07-trace/24-cycle.md)
- [第25章　用 Perfetto 定位一次缺页](part-07-trace/25-perfetto.md)

## 第八单元 · Qwen 推理与系统验收

- [第26章　Qwen 权重与显存布局](part-08-inference/26-weights.md)
- [第27章　从输入 token 到下一次解码](part-08-inference/27-decode.md)
- [第28章　Host Fast、AVX2 与批量提交](part-08-inference/28-host-fast.md)
- [第29章　六卡分层与跨卡传输](part-08-inference/29-sharding.md)
- [第30章　系统验收与推理实测](part-08-inference/30-results.md)

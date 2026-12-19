# 第01章　编译系统，跑通向量加

第一次运行工程要做三件事。先在宿主机上编译固件和 Linux，接着开机检查六张卡有没有注册成功，最后在客体上跑一次向量加。整个过程只需要一台 x86-64 Linux 主机，向量加用不到模型权重。

## 1. 编译和开机

### 1.1 哪些程序跑在宿主机上

- **位置**　[Makefile](../../Makefile) 提供命令入口，[tgpu-linux.sh](../../scripts/tgpu-linux.sh) 决定每个目标编译什么。
- **宿主机**　运行 QEMU、签名工具和制盘工具。QEMU 进程里有六个虚拟 GPU 设备。
- **客体**　运行 RV64 Linux、驱动和测试程序。GPU 收到计算命令后，向量加走 RV32 指令解释器。
- **关键点**　这三处用到的代码不同。改了 RV32 汇编，要更新固件包。改了 QEMU 解释器，要重新编译宿主机上的 QEMU。

在 Ubuntu 宿主机的仓库根目录执行以下命令。仓库根目录下的 `u-boot-2025.10/`、`linux-6.18/` 和 `qemu-10.2.50/` 分别存放启动程序、内核和模拟器源码。首次构建还会下载 BusyBox 1.37.0 和 AOSP avbtool，使用前校验 SHA-256。

```bash
sudo apt install build-essential gcc-riscv64-linux-gnu binutils-riscv64-linux-gnu \
    libc6-dev-riscv64-cross python3 python3-venv python3-cryptography python3-setuptools \
    ninja-build pkg-config libglib2.0-dev libpixman-1-dev zlib1g-dev libssl-dev \
    libelf-dev libgmp-dev libzstd-dev flex bison bc device-tree-compiler xxd openssl swig libgnutls28-dev \
    curl xz-utils bzip2 gzip fdisk e2fsprogs util-linux
JOBS=8 make all
```

#### 1.1.1 一次 make all 会生成哪些文件

以默认输出目录 `build/linux-stack/` 为例。在这一步，宿主机先准备程序，最后才把程序放进虚拟机能读到的介质。下面按构建脚本的实际调用顺序看。

1. `sources` 校验下载的 BusyBox 和 avbtool。`build_qemu` 生成 `qemu/qemu-system-riscv64`。后面的制盘脚本还会运行一次这个程序，取回这台机器的设备树。
2. `build_kernel` 先调用 `firmware`。它把 [RV32 向量加](../../firmware/rv32/vec_add.S) 等程序按固定顺序装进 `fw/rv32.bin`，生成分离签名 `fw/rv32.p7s`，并把签名证书转换为 `kernel/certs/tgpu.der`。先准备证书，驱动编译时才能嵌入它。
3. Linux 依据 [virt.config](../../platform/linux/virt.config) 生成 `kernel/.config`，再编译 `kernel/arch/riscv/boot/Image` 和模块。构建脚本给 GPU 模块签名，输出顶层的 `tgpu.ko`。
4. `build_uboot` 生成 SPL、U-Boot 主程序和制作用的 `mkimage`。`build_busybox` 与 `build_userspace` 分别生成串口环境需要的工具和测试程序。
5. `build_image` 把内核、两个 ramdisk、设备树和系统分区装入 `nvme.img`。它还生成 `brom.elf`、`otp.bin` 和 `flash.bin`。QEMU 启动时同时使用这些文件。

**怎样确认准备好了？** 在宿主机检查本轮打包清单，接着启动虚拟机。

```bash
(cd build/linux-stack && sha256sum -c SHA256SUMS)
make run
```

如果清单里某项显示 `FAILED`，先查这个产物是在哪一步更新的。清单只覆盖打包时列出的文件。`nvme.img` 会随开机次数和成功状态发生变化，未列入清单。要判断这块盘最近选过哪个槽，可以按[第 05 章](../part-02-security/05-slots.md)直接读取 `misc`。

### 1.2 怎样判断已经进入客体

`make run` 启动 QEMU，当前终端随后接到客体串口。开机时先出现固件日志。等到 `Run tgpu-vec-add` 和 shell 提示符出现，再输入下面的命令。最后一行关闭的是虚拟机。

```sh
ls /dev/accel/
tgpu-vec-add 0
tgpu-vec-add 0 managed
tgpu-vec-add 5
poweroff -f
```

- `/dev/accel/` 下应有 `accel0` 到 `accel5`。这里只确认驱动创建设备节点成功。
- 第二、三条命令使用同一张卡，分别走普通显存和 Managed 内存。先确认两种路径得到相同的结果。
- 第四条换到卡 5。程序把卡号加进输入，因此换卡后结果也要改变。

```text
accel0 dma RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94
accel0 managed RV32 vec_add: 32/32 lanes, C[0]=1 C[31]=94
accel5 dma RV32 vec_add: 32/32 lanes, C[0]=6 C[31]=99
```

## 2. 一次向量加怎么跑起来

### 2.1 建立 Context，分配四个缓冲区

程序入口在 [tests/linux/vec_add.c](../../tests/linux/vec_add.c)。Context 记录本次打开的设备和它管理的对象。两个 Stream 分别负责上传和计算，`ready` 负责把输入准备好的消息传给计算流。

数组只有 A、B、C 三个，为什么申请四块内存？第四块保存参数表。CPU 把前三块的 GPU 虚拟地址写进 `args`，GPU 程序再从参数表读出三个地址。开启 Managed 时只有 A、B、C 改用按需迁移，参数表仍然按普通方式上传。

[`vec_add.c`](../../tests/linux/vec_add.c) · 第 12–34 行

```c
TgpuContext c = NULL;
TgpuStream upload, compute;
TgpuEvent ready;
TgpuMemory buffers[4];
uint64_t va[4];
uint32_t a[32], b[32], sum[32] = {0}, args[3];
const uint32_t grid[] = {1, 1, 1}, block[] = {32, 1, 1};
int card = argc > 1 ? atoi(argv[1]) : 0;
int managed = argc > 2 && !strcmp(argv[2], "managed");
int result = 1;

TRY(tgpuContextCreateOnDevice(&c, card));
TRY(tgpuStreamCreate(c, &upload));
TRY(tgpuStreamCreate(c, &compute));
TRY(tgpuEventCreate(c, &ready));
for (int i = 0; i < 4; i++) {
    if (managed && i < 3)
        TRY(tgpuManagedAlloc(c, &buffers[i], &va[i], sizeof(a)));
    else
        TRY(tgpuMalloc(c, &buffers[i], &va[i], sizeof(a)));
    if (i < 3)
        args[i] = va[i];
}
```

### 2.2 提交三次上传、一次计算和一次回读

1. 上传流依次提交 A、B 和参数表。每个输入数组有 32 个整数，占 128 字节，参数表只有 12 字节。
2. `tgpuEventRecord` 记住上传流此刻的进度。计算流等到这个位置，就可以读取参数和输入。
3. `tgpuLaunchKernel` 选择 `GPU_KERNEL_VEC_ADD`。本次只有一个线程块，里面 32 个线程各算一项。
4. 回读命令排在计算之后。CPU 等 `tgpuDeviceSynchronize` 返回成功，才逐个比较 32 项。

[`vec_add.c`](../../tests/linux/vec_add.c) · 第 35–55 行

```c
for (unsigned i = 0; i < 32; i++) {
    a[i] = i + card;
    b[i] = 2 * i + 1;
}
TRY(tgpuMemcpyAsync(c, buffers[0], 0, a, sizeof(a), TGPU_MEMCPY_HOST_TO_DEVICE, upload));
TRY(tgpuMemcpyAsync(c, buffers[1], 0, b, sizeof(b), TGPU_MEMCPY_HOST_TO_DEVICE, upload));
TRY(tgpuMemcpyAsync(c, buffers[3], 0, args, sizeof(args), TGPU_MEMCPY_HOST_TO_DEVICE, upload));
TRY(tgpuEventRecord(c, ready, upload));
TRY(tgpuStreamWaitEvent(c, compute, ready, 0));
TRY(tgpuLaunchKernel(c, compute, GPU_KERNEL_VEC_ADD, buffers[3], 0, grid, block, 0));
TRY(tgpuMemcpyAsync(c, buffers[2], 0, sum, sizeof(sum), TGPU_MEMCPY_DEVICE_TO_HOST, compute));
TRY(tgpuDeviceSynchronize());
for (unsigned i = 0; i < 32; i++) {
    if (sum[i] != a[i] + b[i]) {
        fprintf(stderr, "lane %u: %u != %u\n", i, sum[i], a[i] + b[i]);
        goto out;
    }
}
printf("accel%d %s RV32 vec_add: 32/32 lanes, C[0]=%u C[31]=%u\n",
       card, managed ? "managed" : "dma", sum[0], sum[31]);
result = 0;
```

拿卡 0 的第 31 项来算。A 是 31，B 是 63，结果应为 94。换成卡 5，只有 A 增加了 5，所以最后一项变成 99。串口只打印首尾值，`32/32 lanes` 表示中间各项也核对过。

**修改输入做一次验证。** 在独立实验副本里把 `b[i] = 2 * i + 1` 改成 `b[i] = 2 * i + 7`，在宿主执行 `make image` 和 `make run`，进入串口再运行 `tgpu-vec-add 0`。下面是手算的预期值。恢复原输入并重做镜像后，再跑固定验收用例。

```text
i =  0    A =  0    B =  7    C =  7
i = 31    A = 31    B = 69    C = 100
```

## 3. 修改源码后重建哪一层

`make run` 直接使用已有产物。`make image` 会重建开发盘和 A/B 记录。需要保留旧盘时，先备份，或者在独立终端设 `export OUT="$PWD/build/experiment"`，从 `make all` 开始。旧版系统 FIT 迁移到当前分阶段启动时，应先执行 `make kernel uboot image`，让内核支持 bootconfig、U-Boot 支持 libavb。

| 修改位置 | 最短重建命令 |
| --- | --- |
| Linux / KMD / 内核配置 | `make kernel image` |
| QEMU 或设备树布局 | `make qemu image` |
| `u-boot-2025.10/`、S1 或 `platform/boot/include/` | `make uboot image` |
| 用户库、示例、RV32 汇编、BootROM、SE、PM、S2、init | `make image` |
| 设备与内核共用 ABI | `make qemu kernel image` |

单独运行 `make uboot` 可以检查启动程序能否编译。默认输出目录是 `build/linux-stack/uboot/`，其中有 `spl/u-boot-spl.bin`、`u-boot.bin` 和 `tools/mkimage`。改源码时请编辑仓库根目录下的文件。旧版构建留下的 `build/linux-stack/u-boot-2025.10/` 已不参与编译。

下面是目标和构建函数的对应关系。需要定位函数时可以执行 `make where TOPIC=build_kernel`。

[`tgpu-linux.sh`](../../scripts/tgpu-linux.sh) · 第 251–266 行

```bash
case ${1:-all} in
    sources) sources ;;
    qemu) build_qemu ;;
    qtest) run_qtest ;;
    bench) benchmark ;;
    kernel) build_kernel ;;
    firmware) firmware ;;
    uboot) build_uboot ;;
    busybox) build_busybox ;;
    userspace) build_userspace ;;
    image) firmware; build_userspace; build_image ;;
    test|security|trace) source platform/env.sh; OUT="$out" exec python3 tests/linux/check.py "$1" ;;
    run) OUT="$out" exec bash platform/qemu/virt.sh ;;
    all) sources; build_qemu; build_kernel; build_uboot; build_busybox; build_userspace; build_image ;;
    *) echo "Unknown target: $1" >&2; exit 2 ;;
esac
```

### 3.1 已经重新编译驱动，为什么重启后还是旧代码

先在宿主核对本次打包清单，以下示例使用默认输出目录。

```bash
cd build/linux-stack
sha256sum -c SHA256SUMS
```

如果 `tgpu.ko` 校验失败，就留在该目录继续比较。

```bash
grep '  tgpu.ko$' SHA256SUMS
sha256sum tgpu.ko vendor.dir/lib/modules/tgpu.ko
```

顶层模块是编译产物，`vendor.dir` 里的模块是制盘时的副本。如果副本和清单一致，只有顶层模块更新了，说明还需要重做镜像。若镜像正常但找不到六张卡，接下来查[虚拟 PCIe 拓扑](02-machine.md)。

# 第19章　固件装载与 DISPATCH

应用提交向量加时只传入程序编号 17。指令代码早在驱动初始化时就装进了显存。要从这个编号找到第一条指令，依次看构建脚本怎样排程序、驱动怎样计算入口、QEMU 怎样设置每个线程的 PC。

## 1. 构建时把汇编程序做成固件

### 1.1 程序编号由谁规定

- **位置**　构建脚本的 `names` 决定写入顺序，用户与内核共用的 `tgpu_kernel_id` 枚举决定调用编号。
- **作用**　21 个程序各自编译和链接，`objcopy` 取出代码段。每份代码必须非空、长度按 4 字节对齐，并且不超过 64 KiB。
- **打包方法**　每个程序补齐到 64 KiB，顺次拼成 `rv32.bin`，最后给整包签名。

[`tgpu-linux.sh`](../../scripts/tgpu-linux.sh) · 第 101–118 行

```bash
local names=(argmax broadcast_add divergence embedding_lookup fmadd gemm
    pv pv_decode qkt_decode qkt_scale rmsnorm rope shuffle silu softmax
    softmax16 softmax_decode vec_add vexp vmul memcpy_dev)
local name
: > "$out/fw/rv32.bin"
for name in "${names[@]}"; do
    "${CROSS_COMPILE}gcc" -march=rv32imf_zicsr_zifencei -mabi=ilp32f \
        -no-pie -nostdlib -Wl,--build-id=none -Wl,-Ttext=0x0 \
        -o "$out/fw/$name.elf" "firmware/rv32/$name.S"
    "${CROSS_COMPILE}objcopy" -O binary -j .text "$out/fw/$name.elf" "$out/fw/$name.bin"
    local bytes=$(stat -c%s "$out/fw/$name.bin")
    ((bytes > 0 && bytes <= 65536 && bytes % 4 == 0)) || exit 1
    truncate -s 65536 "$out/fw/$name.bin"
    cat "$out/fw/$name.bin" >> "$out/fw/rv32.bin"
done
openssl cms -sign -binary -md sha256 -nosmimecap -outform DER \
    -in "$out/fw/rv32.bin" -signer "$out/keys/fw.crt" \
    -inkey "$out/keys/fw.key" -out "$out/fw/rv32.p7s"
```

[`tgpu_uapi.h`](../../userspace/include/abi/tgpu_uapi.h) · 第 34–42 行

```c
enum tgpu_kernel_id {
    GPU_KERNEL_ARGMAX, GPU_KERNEL_BROADCAST_ADD, GPU_KERNEL_DIVERGENCE,
    GPU_KERNEL_EMBEDDING_LOOKUP, GPU_KERNEL_FMADD, GPU_KERNEL_GEMM,
    GPU_KERNEL_PV, GPU_KERNEL_PV_DECODE, GPU_KERNEL_QKT_DECODE,
    GPU_KERNEL_QKT_SCALE, GPU_KERNEL_RMSNORM, GPU_KERNEL_ROPE,
    GPU_KERNEL_SHUFFLE, GPU_KERNEL_SILU, GPU_KERNEL_SOFTMAX,
    GPU_KERNEL_SOFTMAX16, GPU_KERNEL_SOFTMAX_DECODE, GPU_KERNEL_VEC_ADD,
    GPU_KERNEL_VEXP, GPU_KERNEL_VMUL, GPU_KERNEL_MEMCPY_DEV, GPU_KERNEL_COUNT
};
```

编号从 0 开始。把打包数组中的两个程序交换，签名仍可以正确生成，但调用者可能启动另一个程序。添加新算子时，要同时核对枚举、打包顺序和应用传入的编号。

### 1.2 如何确认第 17 号槽装的是向量加

在宿主运行 `stat -c %s build/linux-stack/fw/rv32.bin`，应得到 1376256 字节。再从头跳过 17 个槽，取出后面一个槽，与独立编译出的 `vec_add.bin` 比较。

```bash
out="$PWD/build/linux-stack"
source platform/env.sh
cd "$out/fw"
dd if=rv32.bin bs=65536 skip=17 count=1 status=none | cmp - vec_add.bin
riscv64-linux-gnu-objdump -d vec_add.elf
```

`cmp` 返回成功且无差异输出才表示两者相同。反汇编中 `_start` 从 0 开始，这是链接时指定的地址。对应到设备上的取指地址，还要加上下一节算出的程序入口。

## 2. 驱动在什么时候写入 VRAM

[初始化设备](../../linux-6.18/drivers/gpu/tgpu/tgpu_hw.c) 时，驱动已经验证程序包，通过 `memcpy_toio` 从 BAR2 偏移 `0x10000` 开始写入。每次卡复位后要重新执行这一步。随后[创建 Context](../../linux-6.18/drivers/gpu/tgpu/tgpu_gpuvm.c) 时，驱动为这些程序页授予读和执行权限。

向量加的入口等于 `0x10000 + 17 × 0x10000 = 0x120000`。如果反汇编中一条指令位于 `0x20`，在本次 Cycle Trace 里就应该查 `0x120020`。

### 2.1 从固件文件追到设备的第一条指令

只看 `GPU_KERNEL_VEC_ADD=17` 还不知道设备会读哪四个字节。下面依次从固件、显存和执行器三个位置确认。

1. **固件文件。** 第 17 号槽在 `rv32.bin` 内的起点为 `17 × 65536 = 0x110000`。链接时程序从 0 开始，ELF 反汇编的 `_start` 也在 0。固件包只收集每个程序的 `.text`，这里跳过的是前 17 个定长槽。
2. **显存。** 整个包从显存的 `0x10000` 开始，向量加的首字节因此在 `0x120000`。创建 Context 时，驱动把这段程序按相同数值的 GPU 地址映射成可读、可执行。
3. **执行器。** Worker 把本条 DISPATCH 的 `kernel_addr` 交给 Warp 初始化函数。首次取指会用命令所属的 Context 检查这页的执行权限。随后，第一条 `lw` 才使用 `a0` 读取参数表。

在宿主机仓库根目录执行下面的命令，对比打包后的第一个指令字和链接时的反汇编。

```bash
(
    out="$PWD/build/linux-stack"
    . platform/env.sh
    od -An -tx1 -j $((17 * 65536)) -N4 "$out/fw/rv32.bin"
    "${CROSS_COMPILE}objdump" -d "$out/fw/vec_add.elf" | grep -A1 '<_start>:'
)
```

本轮固件读出 `83 25 05 00`。按小端序组成 `0x00052583`，对应 `lw a1,0(a0)`。如果这四个字节都不一致，先查程序编号和打包顺序。若首条指令正确却触发数据缺页，下一步应检查 `a0` 指向的参数页。

## 3. 发起一次 DISPATCH

### 3.1 驱动怎样填写描述符

`tgpu_dispatch` 检查程序编号、参数对象读权限、参数偏移和线程布局。再用程序编号算出入口，用参数对象的 GPU 地址加偏移得到参数表地址。先看操作码，才能解释下面这些字段。

[`tgpu_queue.c`](../../linux-6.18/drivers/gpu/tgpu/tgpu_queue.c) · 第 168–195 行

```c
static int tgpu_dispatch(struct tgpu_ctx *c, struct tgpu_bo *bo,
                         struct tgpu_request *r, GPGPUCommand *cmd)
{
    u64 threads = 1, blocks = 1;
    int i;

    if (r->kernel_id >= GPU_KERNEL_COUNT || r->offset >= bo->size ||
        (r->shared_bytes > GPGPU_MAX_SHARED_MEM && !tgpu_fast_valid(c, r, bo)) ||
        !(bo->permissions & TGPU_READ) || r->offset % 4)
        return -EINVAL;
    *cmd = (GPGPUCommand) {
        .version = GPGPU_CMD_VERSION, .opcode = GPGPU_CMD_DISPATCH,
        .kernel_addr = CODE_VA + r->kernel_id * PAGE64,
        .kernel_args = bo->va + r->offset,
        .shared_mem_size = r->shared_bytes,
        .flags = GPGPU_CMD_FLAG_VM | c->id,
    };
    for (i = 0; i < 3; i++) {
        threads *= r->block[i];
        blocks *= r->grid[i];
        if (!threads || threads > GPGPU_MAX_THREADS_PER_BLOCK ||
            !blocks || blocks > GPGPU_MAX_GRID_BLOCKS)
            return -EINVAL;
        cmd->block_dim[i] = r->block[i];
        cmd->grid_dim[i] = r->grid[i];
    }
    return 0;
}
```

| 字段 | 向量加 DISPATCH | 普通 DMA |
| --- | --- | --- |
| `kernel_addr` | 程序入口 GPUVA | 主存 DMA 地址 |
| `kernel_args` | 参数表 GPUVA | 本卡显存偏移 |
| `grid_dim[0]` | x 方向的线程块数 | 这一段传输的字节数 |

例如把参数偏移填成 1，会因未按 4 字节对齐被直接拒绝。若偏移合法，但参数表里 C 的地址没有映射，命令仍可能进入设备，到执行写指令时才出错。

### 3.2 设备怎样开始执行第一条指令

向量加使用一个线程块、32 个线程。Worker 初始化 Warp，把 `kernel_addr` 设为取指起点，把同一个 `kernel_args` 放进每个 lane 的 `gpr[10]`，即 `a0`。线程读到同一张参数表，靠自己的编号选择数组元素。

[`gpgpu_core.c`](../../qemu-10.2.50/hw/gpgpu/gpgpu_core.c) · 第 1150–1169 行

```c
    uint64_t generation = slot->slot_generation + 1;

    memset(slot, 0, sizeof(*slot));
    slot->occupied = true;
    slot->fault_group = UINT16_MAX;
    qatomic_set(&slot->run_state, GPGPU_WARP_SLOT_RUNNABLE);
    slot->linear_warp = linear_warp;
    slot->slot_generation = generation;
    gpgpu_core_init_warp(&slot->warp, (uint32_t)dispatch->kernel_addr,
                         thread_id_base, block_id, num_threads,
                         warp_id, block_linear);
    for (unsigned lane = 0; lane < GPGPU_WARP_SIZE; lane++) {
        slot->warp.lanes[lane].gpr[10] = (uint32_t)dispatch->kernel_args;
        slot->warp.lanes[lane].gpr[0] = 0;
    }
    worker->jobs++;
    cycle_slot(worker, GPGPU_CYCLE_RESIDENT, slot,
               (uint32_t)dispatch->kernel_addr, 0,
               worker->sim_cycle, worker->sim_cycle);
}
```

Qwen 还有另一种 DISPATCH。驱动核对模型映射、参数和算子后，设备根据 `shared_mem_size` 中的 `GPGPU_FAST_KERNEL_MAGIC` 和算子编号选择[宿主 C 函数](../part-08-inference/28-host-fast.md)。只有走 RV32 的命令才按上面的方法初始化 Warp、逐条取指。

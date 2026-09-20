#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/vram.h>

extern const u8 _binary_vec_add_bin_start[];
extern const u8 _binary_vec_add_bin_end[];

#define VEC_COUNT 32
typedef struct {
    u32 a_offset;
    u32 b_offset;
    u32 c_offset;
} VecAddArgs;

static GPGPUCommand ras_command;
static u64 ras_output_offset;

static void verify_kernel_upload(u64 kernel_offset, size_t kernel_size)
{
    u8 downloaded[128];
    if (kernel_size > sizeof(downloaded)) {
        panic("vec_add kernel unexpectedly large");
    }

    gpu_download(gpu_device_get(0), downloaded, kernel_offset, kernel_size);
    for (size_t index = 0; index < kernel_size; index++) {
        if (downloaded[index] != _binary_vec_add_bin_start[index]) {
            panic("vec_add kernel upload mismatch");
        }
    }
}

void test_vec_add(void)
{
    static GPGPUCommand batch[64];
    size_t kernel_size = (size_t)_binary_vec_add_bin_end
                       - (size_t)_binary_vec_add_bin_start;
    u32 input_a[VEC_COUNT];
    u32 input_b[VEC_COUNT];
    u32 output[VEC_COUNT];
    const u32 grid[3] = { 1, 1, 1 };
    const u32 block[3] = { VEC_COUNT, 1, 1 };
    u64 kernel_offset = vram_alloc_ctrl(gpu_device_get(0), kernel_size);
    u64 args_offset = vram_alloc_ctrl(gpu_device_get(0), sizeof(VecAddArgs));
    u64 a_offset = vram_alloc_ctrl(gpu_device_get(0), sizeof(input_a));
    u64 b_offset = vram_alloc_ctrl(gpu_device_get(0), sizeof(input_b));
    u64 c_offset = vram_alloc_ctrl(gpu_device_get(0), sizeof(output));

    if (kernel_offset == VRAM_ALLOC_FAIL || args_offset == VRAM_ALLOC_FAIL ||
        a_offset == VRAM_ALLOC_FAIL || b_offset == VRAM_ALLOC_FAIL ||
        c_offset == VRAM_ALLOC_FAIL) {
        panic("vec_add arena allocation failed");
    }
    VecAddArgs args = {
        (u32)a_offset, (u32)b_offset, (u32)c_offset
    };

    printk("VEC_ADD kernel_size=%d\n", (int)kernel_size);
    gpu_upload(gpu_device_get(0), kernel_offset, _binary_vec_add_bin_start, kernel_size);
    verify_kernel_upload(kernel_offset, kernel_size);

    for (int index = 0; index < VEC_COUNT; index++) {
        input_a[index] = index;
        input_b[index] = VEC_COUNT - index;
    }
    gpu_upload(gpu_device_get(0), a_offset, input_a, sizeof(input_a));
    gpu_upload(gpu_device_get(0), b_offset, input_b, sizeof(input_b));
    gpu_upload(gpu_device_get(0), args_offset, &args, sizeof(args));

    for (int launch = 0; launch < 2; launch++) {
        for (int index = 0; index < VEC_COUNT; index++) {
            output[index] = 0;
        }
        gpu_upload(gpu_device_get(0), c_offset, output, sizeof(output));

        if (gpu_launch(gpu_device_get(0), kernel_offset, args_offset,
                       grid, block, 0) != 0 ||
            gpu_wait_done(gpu_device_get(0), GPU_TIMEOUT_SPINS) != 0) {
            panic("vec_add launch failed");
        }

        gpu_download(gpu_device_get(0), output, c_offset, sizeof(output));
        for (int index = 0; index < VEC_COUNT; index++) {
            if (output[index] != VEC_COUNT) {
                printk("VEC_ADD fail launch=%d index=%d value=%d\n",
                       launch + 1, index, output[index]);
                panic("vec_add result mismatch");
            }
        }
        printk("VEC_ADD PASS launch=%d elements=%d value=%d\n",
               launch + 1, VEC_COUNT, VEC_COUNT);
    }

    for (int index = 0; index < VEC_COUNT; index++) {
        output[index] = 0;
    }
    gpu_upload(gpu_device_get(0), c_offset, output, sizeof(output));
    for (int job = 0; job < 64; job++) {
        batch[job].version = GPGPU_CMD_VERSION;
        batch[job].opcode = GPGPU_CMD_DISPATCH;
        batch[job].seqno = 0;
        batch[job].kernel_addr = kernel_offset;
        batch[job].kernel_args = args_offset;
        batch[job].grid_dim[0] = 1;
        batch[job].grid_dim[1] = 1;
        batch[job].grid_dim[2] = 1;
        batch[job].block_dim[0] = VEC_COUNT;
        batch[job].block_dim[1] = 1;
        batch[job].block_dim[2] = 1;
        batch[job].shared_mem_size = 0;
        batch[job].flags = 0;
    }
    GpuFence batch_fence;
    if (gpu_submit_batch(gpu_device_get(0), batch, 64, &batch_fence) != 0 ||
        gpu_wait_fence(gpu_device_get(0), &batch_fence, GPU_TIMEOUT_SPINS) != 0) {
        panic("vec_add batch submit failed");
    }
    gpu_download(gpu_device_get(0), output, c_offset, sizeof(output));
    for (int index = 0; index < VEC_COUNT; index++) {
        if (output[index] != VEC_COUNT) {
            panic("vec_add batch result mismatch");
        }
    }
    printk("GPU RING BATCH PASS jobs=64 seq=%lx value=%d\n",
           batch_fence.seqno, VEC_COUNT);
    ras_command = batch[0];
    ras_output_offset = c_offset;
    gpu_dump_stats(gpu_device_get(0));
}

void test_gpu_ras(void)
{
    GpuFence hung_fence;
    GpuFence recovery_fence;
    u32 output[VEC_COUNT];
    u32 old_generation;

    if (!ras_command.version || !ras_output_offset) {
        panic("GPU RAS command unavailable");
    }
    gpu_inject_hang_next(gpu_device_get(0));
    if (gpu_submit_batch(gpu_device_get(0), &ras_command, 1, &hung_fence) != 0) {
        panic("GPU hang injection submit failed");
    }
    old_generation = hung_fence.generation;
    if (gpu_wait_fence(gpu_device_get(0), &hung_fence, 10000) != -3 ||
        gpu_wait_fence(gpu_device_get(0), &hung_fence, 1) != -4) {
        panic("GPU watchdog/generation test failed");
    }

    if (gpu_submit_batch(gpu_device_get(0), &ras_command, 1, &recovery_fence) != 0 ||
        gpu_wait_fence(gpu_device_get(0), &recovery_fence, GPU_TIMEOUT_SPINS) != 0) {
        panic("GPU post-reset submission failed");
    }
    gpu_download(gpu_device_get(0), output, ras_output_offset, sizeof(output));
    for (int index = 0; index < VEC_COUNT; index++) {
        if (output[index] != VEC_COUNT) {
            panic("GPU post-reset result mismatch");
        }
    }
    printk("GPU RAS PASS hang_seq=%lx old_generation=%d new_generation=%d "
           "old_fence=-4 post_reset_seq=%lx\n",
           hung_fence.seqno, old_generation, recovery_fence.generation,
           recovery_fence.seqno);
}

int gpu_scheduler_wait_selftest(void)
{
    GpuFence fence;
    u32 output[VEC_COUNT];
    u64 blocks_before = task_block_count();
    u64 wakes_before = task_wake_count();
    u64 switches_before = task_switch_count();

    if (!task_scheduler_started() || !ras_command.version ||
        !ras_output_offset) {
        return -1;
    }
    memset(output, 0, sizeof(output));
    gpu_upload(gpu_device_get(0), ras_output_offset, output, sizeof(output));
    /* Normal Graph traffic uses a one-nanosecond deferred callback for
     * throughput.  This one-shot test window makes the next batch remain
     * pending long enough for the guest to enter Blocked and prove IRQ wake. */
    gpu_delay_next_async_batch(gpu_device_get(0), 1000000U);
    if (gpu_submit_batch(gpu_device_get(0), &ras_command, 1, &fence) != 0 ||
        gpu_wait_fence(gpu_device_get(0), &fence, GPU_TIMEOUT_SPINS) != 0) {
        return -2;
    }
    gpu_download(gpu_device_get(0), output, ras_output_offset, sizeof(output));
    for (int index = 0; index < VEC_COUNT; index++) {
        if (output[index] != VEC_COUNT) {
            return -3;
        }
    }
    u64 blocks = task_block_count() - blocks_before;
    u64 wakes = task_wake_count() - wakes_before;
    u64 switches = task_switch_count() - switches_before;
    /*
     * Other UMD streams may complete while this task is blocked.  The local
     * contract is therefore at least one block/wake/switch, not a globally
     * exclusive wake count.
     */
    if (!blocks || !wakes || !switches) {
        printk("GPU SCHED WAIT FAIL blocks=%lx wakes=%lx switches=%lx\n",
               blocks, wakes, switches);
        return -4;
    }
    printk("GPU SCHED WAIT PASS seq=%lx blocks=%lx wakes=%lx switches=%lx\n",
           fence.seqno, blocks, wakes, switches);
    return 0;
}

#ifndef RVOS_GPGPU_H
#define RVOS_GPGPU_H

#include <rvos/types.h>
#include <rvos/gpgpu_abi.h>

#define GPU_CONTROL_WINDOW_SIZE (16UL * 1024 * 1024)
#define GPU_TIMEOUT_SPINS 100000000ULL

typedef struct GpuFence {
    u64 seqno;
    u32 generation;
    int status;
} GpuFence;

int gpu_init(void);
int gpu_enable_async_ring(void);
int gpu_vm_system_init(void);
int gpu_vm_context_program(u32 context_id, u64 root, u32 generation,
                           bool enable);
void gpu_vm_context_invalidate(u32 context_id);
int gpu_vm_range_invalidate(u32 context_id, u64 va_start, u32 page_count);
void gpu_umd_vm_restore(void);
void gpu_umd_progress(void);
int gpu_umd_managed_fault_service(u32 context_id, u32 va, u32 access,
                                  u32 reset_generation, u64 dispatch_id);
int gpu_umd_managed_cpu_fault(u64 va, bool write);
int gpu_umd_init(void);
void gpuva_selftest(void);
void gpu_upload(u64 offset, const void *source, size_t size);
void gpu_write_pte(u64 offset, u64 entry);
void gpu_download(void *destination, u64 offset, size_t size);
int gpu_launch(u64 kernel_offset, u64 args_offset,
               const u32 grid[3], const u32 block[3], u32 shared_memory);
int gpu_wait_done(u64 timeout_spins);
int gpu_submit_batch(const GPGPUCommand *commands, u32 count,
                     GpuFence *fence);
int gpu_submit_indirect(u64 ib_guest_pa, u32 command_count,
                        u32 context_id, GpuFence *fence);
int gpu_submit_dma(u64 guest_pa, u64 vram_offset, u32 length,
                   bool from_vram, u32 context_id, GpuFence *fence);
int gpu_wait_fence(GpuFence *fence, u64 timeout_spins);
int gpu_query_fence(GpuFence *fence);
u32 gpu_reset_generation(void);
int gpu_dma_copy(u64 guest_pa, u64 vram_offset, u32 length,
                 bool to_vram, u64 timeout_spins);
void gpu_handle_irq(void);
void gpu_handle_timer_tick(void);
void gpu_irq_selftest(void);
void gpu_inject_hang_next(void);
void test_gpu_ras(void);
void gpu_dump_stats(void);
void test_gpu_dma(void);
void test_vec_add(void);
void test_float_ops(void);
void test_gemm(void);
int gpu_scheduler_wait_selftest(void);
void gpu_delay_next_async_batch(u32 nanoseconds);
int gpu_umd_syscall(u32 operation, u64 user_request, size_t request_size);

#endif

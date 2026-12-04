#ifndef RVOS_GPGPU_H
#define RVOS_GPGPU_H

#include <rvos/types.h>
#include <rvos/gpgpu_abi.h>
#include <rvos/pci.h>

#define GPU_CONTROL_WINDOW_SIZE (16UL * 1024 * 1024)
#define GPU_TIMEOUT_SPINS 100000000ULL

typedef struct GpuFence {
    struct GpuDevice *device;
    u64 seqno;
    u32 generation;
    u32 engine;
    u32 context_id;
    int status;
} GpuFence;

typedef struct GpuDevice GpuDevice;
typedef struct TaskControlBlock TaskControlBlock;

typedef struct GpuTraceIdentity {
    u64 dispatch_id;
    u64 task_id;
    u64 work_id;
    u32 context_id;
    u32 stream_id;
    u32 node_index;
} GpuTraceIdentity;

typedef struct GpuTraceNodeList {
    const GpuTraceIdentity *identities;
    u32 count;
} GpuTraceNodeList;

GpuDevice *gpu_device_get(u32 ordinal);
GpuDevice *gpu_device_probe_slot(u32 ordinal);
u32 gpu_device_count(void);
u32 gpu_device_ordinal(const GpuDevice *device);

int gpu_init(GpuDevice *device, const PciDevice *pci, u32 ordinal);
void gpu_probe_cleanup(GpuDevice *device);
int gpu_enable_async_ring(GpuDevice *device);
int gpu_vm_system_init(GpuDevice *device);
int gpu_vm_context_program(GpuDevice *device, u32 context_id, u64 root, u32 generation,
                           bool enable);
int gpu_vm_range_invalidate(GpuDevice *device, u32 context_id, u64 va_start, u32 page_count);
int gpu_umd_vm_restore(GpuDevice *device);
void gpu_finish_deferred_recovery(GpuDevice *device);
void gpu_umd_progress(void);
int gpu_umd_managed_fault_service(GpuDevice *device, u32 context_id, u32 va, u32 access,
                                  u32 reset_generation, u64 dispatch_id);
int gpu_umd_managed_cpu_fault(u64 va, bool write);
int gpu_umd_init(void);
void gpu_umd_task_exit(TaskControlBlock *owner);
void gpuva_selftest(void);
void gpu_upload(GpuDevice *device, u64 offset, const void *source, size_t size);
void gpu_write_pte(GpuDevice *device, u64 offset, u64 entry);
void gpu_download(GpuDevice *device, void *destination, u64 offset, size_t size);
int gpu_launch(GpuDevice *device, u64 kernel_offset, u64 args_offset,
               const u32 grid[3], const u32 block[3], u32 shared_memory);
int gpu_wait_done(GpuDevice *device, u64 timeout_spins);
int gpu_submit_batch(GpuDevice *device, const GPGPUCommand *commands, u32 count,
                     GpuFence *fence);
int gpu_submit_batch_traced(GpuDevice *device,
                            const GPGPUCommand *commands,
                            const GpuTraceIdentity *identities, u32 count,
                            GpuFence *fence);
int gpu_submit_batch_nodes_traced(GpuDevice *device,
                                  const GPGPUCommand *commands,
                                  const GpuTraceIdentity *identities,
                                  const GpuTraceNodeList *nodes, u32 count,
                                  GpuFence *fence);
int gpu_submit_indirect(GpuDevice *device, u64 ib_guest_pa, u32 command_count,
                        u32 context_id, GpuFence *fence);
int gpu_submit_indirect_traced(GpuDevice *device, u64 ib_guest_pa,
                               u32 command_count, u32 context_id,
                               const GpuTraceIdentity *identity,
                               GpuFence *fence);
int gpu_wait_fence(GpuDevice *device, GpuFence *fence, u64 timeout_spins);
int gpu_query_fence(GpuDevice *device, GpuFence *fence);
u32 gpu_reset_generation(GpuDevice *device);
int gpu_dma_copy(GpuDevice *device, u64 guest_pa, u64 vram_offset, u32 length,
                 bool to_vram, u64 timeout_spins);
void gpu_handle_irq(GpuDevice *device);
void gpu_handle_irq_ordinal(u32 ordinal);
bool gpu_irq_pending(GpuDevice *device);
void gpu_trace_migration(GpuDevice *device, bool begin, bool to_device,
                         const GpuTraceIdentity *identity, u64 bytes,
                         int status);
bool gpu_trace_resolve_dispatch(GpuDevice *device, u64 dispatch_id,
                                GpuTraceIdentity *identity);
void gpu_trace_syscall_begin(GpuDevice *device, u32 context_id,
                             u32 stream_id, u32 operation,
                             u64 user_request, u64 request_size);
void gpu_trace_syscall_end(int status);
bool gpu_trace_marker_begin(GpuDevice *device, u32 context_id,
                            u32 stream_id, u32 operation,
                            u64 user_request, u64 request_size,
                            u64 user_tick);
bool gpu_trace_enabled(GpuDevice *device);
void gpu_trace_work_identity(GpuDevice *device, u32 context_id,
                             u32 stream_id, u64 work_id, u32 node_index,
                             GpuTraceIdentity *identity);
void gpu_trace_stream_enqueue(GpuDevice *device,
                              const GpuTraceIdentity *identity,
                              const GPGPUCommand *command);
void gpu_handle_timer_tick(void);
void gpu_irq_selftest(GpuDevice *device);
void gpu_multidevice_reset_selftest(void);
void gpu_shared_irq_selftest(void);
#if RVOS_IOMMU_FIXTURE
void gpu_iommu_dma_fixture(void);
#endif
void gpu_inject_hang_next(GpuDevice *device);
void test_gpu_ras(void);
void gpu_dump_stats(GpuDevice *device);
void test_gpu_dma(void);
void test_vec_add(void);
void test_float_ops(void);
void test_gemm(void);
int gpu_scheduler_wait_selftest(void);
void gpu_delay_next_async_batch(GpuDevice *device, u32 nanoseconds);
#if RVOS_SHARED_HOST_FIXTURE
u64 gpu_umd_shared_host_test_control(u64 action, u64 user_ptr, u64 mask);
#endif
int gpu_umd_syscall(u32 operation, u64 user_request, size_t request_size);

#endif

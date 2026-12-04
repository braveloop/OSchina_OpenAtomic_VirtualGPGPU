#include "types.h"
#include <stddef.h>

/* syscall */
uint64_t __SYSCALL(size_t syscall_id, reg_t arg1, reg_t arg2, reg_t arg3);

#define __NR_read 63
#define __NR_write 64
#define __NR_sched_yield 124
#define __NR_exit 93
#define __NR_gettimeofday 169
#define __NR_gpu_wait_test 451
#define __NR_gpu 452
#define __NR_task_barrier 453
#define __NR_gpu_stats 454
#define GPU_WAIT_SHARED_HOST_HOLD 1U
#define GPU_WAIT_SHARED_HOST_SNAPSHOT 2U
#define GPU_WAIT_SHARED_HOST_RELEASE 3U
#define GPU_WAIT_SHARED_HOST_FORCE_PREPUB_ERROR 4U
#define GPU_WAIT_SHARED_HOST_FORCE_SUBMIT_ERROR 5U



uint64_t sys_write(size_t fd, const char* buf, size_t len);
uint64_t sys_yield();
uint64_t sys_gettime();
void sys_exit(int status) __attribute__((noreturn));
uint64_t sys_boot_gate_complete(uint32_t participant, int success);
uint64_t sys_boot_gate_wait(void);
#define BOOT_GATE_CUDA 1U
#define BOOT_GATE_UMD 2U
uint64_t sys_gpu_dump_stats();
int sys_read(size_t fd, char* buf, size_t len);
int sys_gpu_wait_test(void);
int sys_gpu(size_t operation, void *request, size_t request_size);
char getchar();

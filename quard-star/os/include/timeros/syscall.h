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



uint64_t sys_write(size_t fd, const char* buf, size_t len);
uint64_t sys_yield();
uint64_t sys_gettime();
int sys_read(size_t fd, char* buf, size_t len);
int sys_gpu_wait_test(void);
int sys_gpu(size_t operation, void *request, size_t request_size);
char getchar();

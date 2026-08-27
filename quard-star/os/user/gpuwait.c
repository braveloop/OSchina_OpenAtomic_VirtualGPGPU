#include <rvos/types.h>
#include <rvos/syscall.h>
#include <rvos/string.h>

int main(void)
{
    int status = sys_gpu_wait_test();

    if (status == 0) {
        printf("GPUWAIT USER PASS status=%d\n", status);
    } else {
        printf("GPUWAIT USER FAIL status=%d\n", status);
    }
    while (1) {
        sys_yield();
    }
    return status;
}

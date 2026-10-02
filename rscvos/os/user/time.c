#include <rvos/types.h>
#include <rvos/syscall.h>
#include <rvos/string.h>
int main()
{
    uint64_t current_timer = 0;

    while (1)
    {
        current_timer = sys_gettime();
        (void)current_timer;
        sys_yield();
    }
    
    
    return 0;
}

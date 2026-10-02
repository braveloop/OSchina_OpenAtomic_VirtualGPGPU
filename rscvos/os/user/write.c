#include <rvos/types.h>
#include <rvos/syscall.h>
#include <rvos/string.h>
int main()
{

    while (1)
    {
        char data;
        if (sys_read(stdin, &data, 1) == 1) {
            printf("%c", data);
        }
        sys_yield();
    }
    return 0;
}

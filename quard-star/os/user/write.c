#include <timeros/types.h>
#include <timeros/syscall.h>
#include <timeros/string.h>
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

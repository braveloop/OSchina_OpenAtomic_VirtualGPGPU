/* Historical user-level observation fixture, not an S01 implementation. */
#include "tutorial.h"

/* rscvos/userspace/lib/app.c exports this wrapper; syscall.h does not declare it. */
uint64_t syscall(size_t id, reg_t arg1, reg_t arg2, reg_t arg3);

int tutorial_lesson_01(void)
{
    unsigned long before = sys_gettime();
    unsigned long yielded = sys_yield();
    unsigned long after = sys_gettime();
    uint64_t unknown = syscall(0xffffU, 0, 0, 0);

    if (yielded != 0 || after < before || unknown != (uint64_t)-1) {
        printf("CH01 FAIL yield=%ld unknown=%lx time=%ld..%ld\n",
               yielded, unknown, before, after);
        return -1;
    }
    printf("CH01 CHECK yield=%ld unknown=%lx time=%ld..%ld\n",
           yielded, unknown, before, after);
    return 0;
}

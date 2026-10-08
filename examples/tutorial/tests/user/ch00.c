/* Historical user-level observation fixture, not an S00 implementation. */
#include "tutorial.h"

int tutorial_lesson_00(void)
{
    static const char message[] = "RVOS tutorial: user write works\n";
    unsigned long before = sys_gettime();
    unsigned long status = sys_write(1, message, sizeof(message) - 1);
    unsigned long after = sys_gettime();

    if (status != 0 || after < before) {
        printf("CH00 FAIL write=%ld time=%ld..%ld\n", status, before, after);
        return -1;
    }
    printf("CH00 CHECK write=%ld time=%ld..%ld\n", status, before, after);
    return 0;
}

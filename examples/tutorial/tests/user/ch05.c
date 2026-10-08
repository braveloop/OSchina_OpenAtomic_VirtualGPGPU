/* Historical user-level observation fixture, not an S05 implementation. */
#include "tutorial.h"

/* The lesson-03 implementation owns the exact same vector-add lifecycle.
 * Reuse it so the statistics exercise changes only the observation point. */
#define tutorial_lesson_03 tutorial_vecadd_for_statistics
#include "ch03.c"
#undef tutorial_lesson_03

int tutorial_lesson_05(void)
{
    int result = tutorial_vecadd_for_statistics();
    unsigned long status;

    if (result != 0) return result;
    status = sys_gpu_dump_stats();
    if (status != 0) {
        printf("CH05 FAIL GPU stats=%ld\n", status);
        return -1;
    }
    printf("CH05 CHECK vector result and device statistics requested\n");
    return 0;
}

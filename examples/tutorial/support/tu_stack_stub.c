#include <rvos/os.h>

/* Early stages have no user tasks, so there are no per-task stacks to map. */
void proc_mapstacks(PageTable *page_table)
{
    (void)page_table;
}

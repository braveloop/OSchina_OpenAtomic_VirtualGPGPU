#include "task.h"
#include "trap.h"

void tu_user_trap(void)
{
    panic("TODO: U-mode trap dispatcher");
}

_Noreturn void tu_user_return(void)
{
    panic("TODO: U-mode trampoline return");
    __builtin_unreachable();
}

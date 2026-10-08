#include "operators.h"

int main(int slot)
{
    (void)slot;
    return tu_user_yield() == TU_UAPI_OK ? 0 : 1;
}

#include "tu_userlib.h"

TuS64 tu_gpu_request(TuU64 operation, void *request, TuU64 bytes)
{
    register TuU64 a0 __asm__("a0") = operation;
    register TuU64 a1 __asm__("a1") = (TuU64)(unsigned long)request;
    register TuU64 a2 __asm__("a2") = bytes;
    register TuU64 a7 __asm__("a7") = TU_UAPI_SYSCALL;

    __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) :
                     "memory");
    return (TuS64)a0;
}

TuS64 tu_user_yield(void)
{
    register TuU64 a0 __asm__("a0") = 0;
    register TuU64 a1 __asm__("a1") = 0;
    register TuU64 a2 __asm__("a2") = 0;
    register TuU64 a7 __asm__("a7") = TU_UAPI_YIELD;

    __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) :
                     "memory");
    return (TuS64)a0;
}

_Noreturn void tu_user_exit(int status)
{
    register TuU64 a0 __asm__("a0") = (TuU64)(TuS64)status;
    register TuU64 a1 __asm__("a1") = 0;
    register TuU64 a2 __asm__("a2") = 0;
    register TuU64 a7 __asm__("a7") = TU_UAPI_EXIT;

    __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) :
                     "memory");
    __builtin_trap(); /* A returning EXIT is a failed private dispatcher. */
}

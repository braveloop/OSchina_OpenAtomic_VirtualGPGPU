#include "operators.h"

int main(int slot)
{
    TuGemvShape shape = {
        .k = 7U, .n = 33U, .with_bias = 1U,
        .weight = {0x40000U, 7U * 33U * 4U},
        .input = {0x50000U, 7U * 4U},
        .bias = {0x60000U, 33U * 4U},
        .output = {0x70000U, 33U * 4U},
    };

    (void)slot;
    if (tu_user_yield() != TU_UAPI_OK ||
        tu_operator_gemv_validate(&shape) != TU_UAPI_OK)
        return 1;
    shape.output.bytes -= 4U;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 2;
    shape.output.bytes += 4U;
    shape.output.address = shape.input.address;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 3;
    shape.output.address = 0x70002U;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 4;
    shape.output.address = 0x70000U;
    shape.weight.address = 0xffffff00U;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 5;
    shape.weight.address = 0x40000U;
    shape.k = 0U;
    if (tu_operator_gemv_validate(&shape) != TU_UAPI_INVALID)
        return 6;
    return 0;
}

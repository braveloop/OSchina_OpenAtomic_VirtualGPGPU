#include "qemu/osdep.h"
#include "fpu/softfloat.h"
#include "tu_fp.h"
#if TU_STAGE >= 24
#include <math.h>
#endif

static void tu_fp_status_init(float_status *status)
{
    set_float_rounding_mode(float_round_nearest_even, status);
    set_float_detect_tininess(false, status);
    set_flush_inputs_to_zero(false, status);
    set_flush_to_zero(false, status);
    set_default_nan_mode(true, status);
    set_float_default_nan_pattern(0x40, status);
}

static uint32_t tu_fp_riscv_flags(int flags)
{
    return ((flags & float_flag_inexact) ? 1U : 0U) |
           ((flags & float_flag_underflow) ? 2U : 0U) |
           ((flags & float_flag_overflow) ? 4U : 0U) |
           ((flags & float_flag_divbyzero) ? 8U : 0U) |
           ((flags & float_flag_invalid) ? 16U : 0U);
}

bool tu_fp_binary(uint32_t funct7, uint32_t left, uint32_t right,
                  uint32_t *result, uint32_t *riscv_flags)
{
    float_status status = {0};
    float32 value;
    int flags;

    if (!result || !riscv_flags)
        return false;
    tu_fp_status_init(&status);

    switch (funct7) {
    case 0x00U: value = float32_add(make_float32(left),
                                    make_float32(right), &status); break;
    case 0x04U: value = float32_sub(make_float32(left),
                                    make_float32(right), &status); break;
    case 0x08U: value = float32_mul(make_float32(left),
                                    make_float32(right), &status); break;
#if TU_STAGE >= 23
    case 0x0cU: value = float32_div(make_float32(left),
                                    make_float32(right), &status); break;
    case 0x2cU: value = float32_sqrt(make_float32(left), &status); break;
#endif
    default: return false;
    }
    *result = float32_val(value);
    flags = get_float_exception_flags(&status);
    *riscv_flags = tu_fp_riscv_flags(flags);
    return true;
}

#if TU_STAGE >= 24
bool tu_fp_less(uint32_t left, uint32_t right, uint32_t *result,
                uint32_t *riscv_flags)
{
    float_status status = {0};
    if (!result || !riscv_flags)
        return false;
    tu_fp_status_init(&status);
    *result = float32_lt(make_float32(left), make_float32(right), &status);
    *riscv_flags = tu_fp_riscv_flags(get_float_exception_flags(&status));
    return true;
}

uint32_t tu_fp_exp_host(uint32_t raw)
{
    float input, output;
    uint32_t bits;
    memcpy(&input, &raw, sizeof(input));
    output = expf(input);
    memcpy(&bits, &output, sizeof(bits));
    return bits;
}
#endif

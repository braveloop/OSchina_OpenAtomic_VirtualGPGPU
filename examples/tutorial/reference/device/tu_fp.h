#ifndef TU_FP_H
#define TU_FP_H

#include <stdbool.h>
#include <stdint.h>

/* Raw RV32F register bits. Each operation has its own SoftFloat status. */
bool tu_fp_binary(uint32_t funct7, uint32_t left, uint32_t right,
                  uint32_t *result, uint32_t *riscv_flags);
#if TU_STAGE >= 24
bool tu_fp_less(uint32_t left, uint32_t right, uint32_t *result,
                uint32_t *riscv_flags);
uint32_t tu_fp_exp_host(uint32_t raw);
#endif

#endif

#ifndef TU_FP_H
#define TU_FP_H

#include <stdbool.h>
#include <stdint.h>

bool tu_fp_binary(uint32_t funct7, uint32_t left, uint32_t right,
                  uint32_t *result, uint32_t *riscv_flags);

#endif

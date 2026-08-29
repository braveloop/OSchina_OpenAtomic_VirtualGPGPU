/*
 * QEMU GPGPU - RISC-V SIMT Core Implementation
 *
 * Copyright (c) 2024-2025
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

/*
 * OP-FP (opcode 0x53) funct7 allocation table
 *
 * Standard RV32F:
 *   0x00 fadd.s          0x04 fsub.s          0x08 fmul.s          0x0c fdiv.s
 *   0x10 fsgnj{,n,x}.s   0x14 fmin/fmax.s     0x2c fsqrt.s
 *   0x50 fcmp (feq/flt/fle)
 *   0x60 fcvt.{w,wu}.s   0x68 fcvt.s.{w,wu}
 *   0x70 fmv.x.w / fclass.s
 *   0x78 fmv.w.x
 *
 * Custom (project-specific):
 *   0x7c vexp.s          (rs2=0, funct3=0) — exp(x), uses host expf()
 *
 * Reserved for future custom ops:
 *   0x18, 0x1c, 0x24, 0x28, 0x30-0x4f, 0x54-0x5f, 0x64, 0x6c, 0x74
 *
 * RULE: before adding a new custom op, verify funct7 is in "Reserved" above.
 * Past bug: 0x60 was used for a custom op despite being fcvt.w.s in spec —
 * silently shadowed the standard instruction. Default case in this function
 * now logs unhandled funct7/funct3 to catch future shadowing.
 */

#include "gpgpu_core.h"
#include "gpgpu.h"
#include "qemu/atomic.h"
#include "qemu/log.h"
#include "qemu/osdep.h"
#include <math.h>
#include <stdint.h>

static void gpgpu_set_error(GPGPUState *s, uint32_t bit_mask) {
    s->error_status |= bit_mask;
}

static inline float u32_to_float(uint32_t v) {
    union {
        uint32_t u;
        float f;
    } x = {.u = v};
    return x.f;
}

static inline uint32_t float_to_u32(float v) {
    union {
        uint32_t u;
        float f;
    } x = {.f = v};
    return x.u;
}

static uint8_t f32_to_e4m3(uint32_t f32) {
    uint32_t sign = (f32 >> 31) & 0x1;
    int32_t fp32_exp = (f32 >> 23) & 0xFF;
    uint32_t mant = (f32 >> 20) & 0x7; // 尾数高3位

    int32_t e4m3_exp = fp32_exp - 120; // rebias

    // 处理边界
    if (e4m3_exp <= 0)
        return (sign << 7); // 下溢，返回±0
                            // 上溢，钳位到最大
    if (e4m3_exp > 15) {
        e4m3_exp = 15;
        mant = 6; // 尾数也要全1
    }

    return (uint8_t)((sign << 7) | (e4m3_exp << 3) | mant);
}

static uint8_t f32_to_e5m2(uint32_t f32) {
    uint32_t sign = (f32 >> 31) & 0x1;
    int32_t fp32_exp = (f32 >> 23) & 0xFF;
    uint32_t mant = (f32 >> 21) & 0x3; // 尾数高3位

    int32_t e4m3_exp = fp32_exp - 112; // rebias

    // 处理边界
    if (e4m3_exp <= 0)
        return (sign << 7); // 下溢，返回±0
    if (e4m3_exp > 31)
        e4m3_exp = 31; // 上溢，钳位到最大

    return (uint8_t)((sign << 7) | (e4m3_exp << 2) | mant);
}

static uint8_t f32_to_e2m1(uint32_t f32) {
    uint32_t sign = (f32 >> 31) & 0x1;
    int32_t fp32_exp = (f32 >> 23) & 0xFF;
    uint32_t mant = (f32 >> 22) & 0x1; // 尾数高3位

    int32_t e4m3_exp = fp32_exp - 126; // rebias

    // 处理边界
    if (e4m3_exp <= 0)
        return (sign << 7); // 下溢，返回±0
    if (e4m3_exp > 3) {
        e4m3_exp = 3; // 上溢，钳位到最大
        mant = 1;
    }

    return (uint8_t)((sign << 7) | (e4m3_exp << 1) | mant);
}

static uint32_t e4m3_to_f32(uint8_t u8) {
    uint32_t sign = (u8 >> 7) & 0x1;
    int32_t fp8_exp = (u8 >> 3) & 0xF;
    uint32_t mant = u8 & 0x7;

    // 零值
    if (fp8_exp == 0 && mant == 0)
        return sign << 31;

    int32_t f32_exp = fp8_exp + 120; // rebias

    if (f32_exp > 255)
        f32_exp = 255; // 上溢钳位

    return (sign << 31) | ((uint32_t)f32_exp << 23) | (mant << 20);
}

static uint32_t e2m1_to_f32(uint8_t u8) {
    uint32_t sign = (u8 >> 3) & 0x1;
    int32_t fp8_exp = (u8 >> 1) & 0x3;
    uint32_t mant = u8 & 0x1;

    // 零值
    if (fp8_exp == 0 && mant == 0)
        return sign << 31;

    int32_t f32_exp = fp8_exp + 126; // rebias

    if (f32_exp > 255)
        f32_exp = 255; // 上溢钳位

    return (sign << 31) | ((uint32_t)f32_exp << 23) | (mant << 22);
}

static uint32_t e5m2_to_f32(uint8_t u8) {
    uint32_t sign = (u8 >> 7) & 0x1;
    int32_t fp8_exp = (u8 >> 2) & 0x1F;
    uint32_t mant = u8 & 0x3;

    // 零值
    if (fp8_exp == 0 && mant == 0)
        return sign << 31;

    int32_t f32_exp = fp8_exp + 112; // rebias

    if (f32_exp > 255)
        f32_exp = 255; // 上溢钳位

    return (sign << 31) | ((uint32_t)f32_exp << 23) | (mant << 21);
}

static inline void exec_fp(GPGPULane *lane, uint32_t insn) {
    uint32_t rd = (insn >> 7) & 0x1F;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    uint32_t rs2 = (insn >> 20) & 0x1F;
    uint32_t funct7 = (insn >> 25) & 0x7F;
    uint32_t funct3 = (insn >> 12) & 0x07;

    if (funct7 == 0x68) {
        lane->fpr[rd] =
            float_to_u32((float)(int32_t)lane->gpr[rs1]); /* fcvt.s.w */
    } else if (funct7 == 0x60) {
        lane->gpr[rd] = (int32_t)u32_to_float(lane->fpr[rs1]); /* fcvt.w.s */
    } else if (funct7 == 0x00) {
        float result =
            u32_to_float(lane->fpr[rs1]) + u32_to_float(lane->fpr[rs2]);
        lane->fpr[rd] = float_to_u32(result); /* fadd.s */
    } else if (funct7 == 0x08) {
        float result =
            u32_to_float(lane->fpr[rs1]) * u32_to_float(lane->fpr[rs2]);
        lane->fpr[rd] = float_to_u32(result); /* fmul.s */
    } else if (funct7 == 0x22) {
        if (rs2 == 1)
            lane->fpr[rd] = lane->fpr[rs1] >> 16; /* fcvt.bf16.s */
        if (rs2 == 0)
            lane->fpr[rd] = lane->fpr[rs1] << 16; /* fcvt.s.bf16 */
    } else if (funct7 == 0x24) {
        if (rs2 == 1)
            lane->fpr[rd] = (uint32_t)f32_to_e4m3(lane->fpr[rs1]);
        if (rs2 == 0)
            lane->fpr[rd] = e4m3_to_f32((uint8_t)lane->fpr[rs1]);
        if (rs2 == 3)
            lane->fpr[rd] = (uint32_t)f32_to_e5m2(lane->fpr[rs1]);
        if (rs2 == 2)
            lane->fpr[rd] = e5m2_to_f32((uint8_t)lane->fpr[rs1]);
    } else if (funct7 == 0x26) {
        if (rs2 == 1)
            lane->fpr[rd] = (uint32_t)f32_to_e2m1(lane->fpr[rs1]);
        if (rs2 == 0)
            lane->fpr[rd] = e2m1_to_f32((uint8_t)lane->fpr[rs1]);
    } else if (funct7 == 0x78) {
        lane->fpr[rd] = lane->gpr[rs1]; /* fmv.w.x */
    } else if (funct7 == 0x04) {
        lane->fpr[rd] = float_to_u32(u32_to_float(lane->fpr[rs1]) -
                                     u32_to_float(lane->fpr[rs2]));
    } else if (funct7 == 0x0C) {
        lane->fpr[rd] = float_to_u32(u32_to_float(lane->fpr[rs1]) /
                                     u32_to_float(lane->fpr[rs2]));
    } else if (funct7 == 0x2C) {
        if (rs2 == 0) {
            lane->fpr[rd] = float_to_u32(sqrtf(u32_to_float(lane->fpr[rs1])));
        }
    } else if (funct7 == 0x14) {
        if (funct3 == 0x0) {
            lane->fpr[rd] = float_to_u32(fmin(u32_to_float(lane->fpr[rs1]),
                                              u32_to_float(lane->fpr[rs2])));
        }
        if (funct3 == 0x1) {
            lane->fpr[rd] = float_to_u32(fmax(u32_to_float(lane->fpr[rs1]),
                                              u32_to_float(lane->fpr[rs2])));
        }
    } else if (funct7 == 0x50) {
        if (funct3 == 0x1)
            lane->gpr[rd] =
                u32_to_float(lane->fpr[rs1]) < u32_to_float(lane->fpr[rs2]) ? 1
                                                                            : 0;
        else if (funct3 == 0x2)
            lane->gpr[rd] =
                u32_to_float(lane->fpr[rs1]) == u32_to_float(lane->fpr[rs2])
                    ? 1
                    : 0;
    } else if (funct7 == 0x10) {
        /* fsgnj.s / fsgnjn.s / fsgnjx.s */
        uint32_t a = lane->fpr[rs1];
        uint32_t b = lane->fpr[rs2];
        if (funct3 == 0x0) {
            /* fsgnj.s: rd = {sign(rs2), rest(rs1)} */
            lane->fpr[rd] = (a & 0x7FFFFFFF) | (b & 0x80000000);
        } else if (funct3 == 0x1) {
            /* fsgnjn.s: rd = {!sign(rs2), rest(rs1)} */
            lane->fpr[rd] = (a & 0x7FFFFFFF) | ((~b) & 0x80000000);
        } else if (funct3 == 0x2) {
            /* fsgnjx.s: rd = {sign(rs1)^sign(rs2), rest(rs1)} */
            lane->fpr[rd] = a ^ (b & 0x80000000);
        }
    } else if (funct7 == 0x7c) {
        /* vexp.s: rd = expf(rs1) — custom unary FP op */
        uint32_t a = lane->fpr[rs1];
        float fa;
        memcpy(&fa, &a, 4);
        float fr = expf(fa);
        uint32_t r;
        memcpy(&r, &fr, 4);
        lane->fpr[rd] = r;
    } else if (funct7 == 0x70 ) {
        // fmv.x.s rd, rs1: gpr[rd] = fpr[rs1] (raw bit pattern, no IEEE interpretation)
        if(funct3 == 0x0)
            lane->gpr[rd] = lane->fpr[rs1];
    }
    else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gpgpu: unhandled OP-FP funct7=0x%02x funct3=0x%x rd=%d "
                      "rs1=%d rs2=%d\n",
                      funct7, funct3, rd, rs1, rs2);
    }
}

// 每个函数只管一类指令，参数统一
static inline bool exec_load(GPGPUState *s, GPGPULane *lane, uint32_t insn) {
    uint32_t rd = (insn >> 7) & 0x1F;
    uint32_t funct3 = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    int32_t imm = (int32_t)insn >> 20;
    uint32_t addr = lane->gpr[rs1] + imm;

    switch (funct3) {
    case 0x0: {
        int8_t value;
        if (!gpgpu_vm_read(s, addr, &value, sizeof(value),
                           GPGPU_VM_ACCESS_READ)) return false;
        lane->gpr[rd] = value;
        break; /* lb  */
    }
    case 0x4: {
        uint8_t value;
        if (!gpgpu_vm_read(s, addr, &value, sizeof(value),
                           GPGPU_VM_ACCESS_READ)) return false;
        lane->gpr[rd] = value;
        break; /* lbu */
    }
    case 0x2: {
        uint32_t value;
        if (!gpgpu_vm_read(s, addr, &value, sizeof(value),
                           GPGPU_VM_ACCESS_READ)) return false;
        lane->gpr[rd] = value;
        break; /* lw  */
    }
    }
    return true;
}

static inline bool exec_store(GPGPUState *s, GPGPULane *lane, uint32_t insn) {
    uint32_t funct3 = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    uint32_t rs2 = (insn >> 20) & 0x1F;
    int32_t imm = ((int32_t)(insn & 0xFE000000) >> 20) | ((insn >> 7) & 0x1F);
    uint32_t addr = lane->gpr[rs1] + imm;

    switch (funct3) {
    case 0x0:
        { uint8_t value = lane->gpr[rs2];
          if (!gpgpu_vm_write(s, addr, &value, sizeof(value))) return false; }
        break; /* sb */
    case 0x2:
        if (!gpgpu_vm_write(s, addr, &lane->gpr[rs2], sizeof(uint32_t)))
            return false;
        break; /* sw */
    }
    return true;
}

static inline void exec_op_imm(GPGPULane *lane, uint32_t insn) {
    uint32_t rd = (insn >> 7) & 0x1F;
    uint32_t funct3 = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    uint32_t rs2 = (insn >> 20) & 0x1F; /* shamt */
    int32_t imm = (int32_t)insn >> 20;
    uint32_t funct7 = (insn >> 25) & 0x7F;

    switch (funct3) {
    case 0x0:
        lane->gpr[rd] = lane->gpr[rs1] + imm;
        break; /* addi  */
    case 0x1:
        lane->gpr[rd] = lane->gpr[rs1] << rs2;
        break; /* slli  */
    case 0x2:
        lane->gpr[rd] = (int32_t)lane->gpr[rs1] < imm;
        break; /* slti  */
    case 0x3:
        lane->gpr[rd] = lane->gpr[rs1] < (uint32_t)imm;
        break; /* sltiu */
    case 0x4:
        lane->gpr[rd] = lane->gpr[rs1] ^ imm;
        break; /* xori  */
    case 0x6:
        lane->gpr[rd] = lane->gpr[rs1] | imm;
        break; /* ori   */
    case 0x7:
        lane->gpr[rd] = lane->gpr[rs1] & imm;
        break; /* andi  */
    case 0x5:
        if (funct7 == 0x00)
            lane->gpr[rd] = lane->gpr[rs1] >> rs2; /* srli */
        else
            lane->gpr[rd] = (int32_t)lane->gpr[rs1] >> rs2; /* srai */
        break;
    }
}

static inline void exec_op(GPGPULane *lane, uint32_t insn) {
    uint32_t rd = (insn >> 7) & 0x1F;
    uint32_t funct3 = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    uint32_t rs2 = (insn >> 20) & 0x1F;
    uint32_t funct7 = (insn >> 25) & 0x7F;

    switch (funct3) {
    case 0x0:
        if (funct7 == 0x00)
            lane->gpr[rd] = lane->gpr[rs1] + lane->gpr[rs2]; /* add  */
        else if (funct7 == 0x20)
            lane->gpr[rd] = lane->gpr[rs1] - lane->gpr[rs2]; /* sub  */
        else if (funct7 == 0x01)
            lane->gpr[rd] = lane->gpr[rs1] * lane->gpr[rs2]; /* mul  */
        break;
    case 0x1:
        lane->gpr[rd] = lane->gpr[rs1] << (lane->gpr[rs2] & 0x1F);
        break; /* sll  */
    case 0x2:
        lane->gpr[rd] = (int32_t)lane->gpr[rs1] < (int32_t)lane->gpr[rs2];
        break; /* slt  */
    case 0x3:
        lane->gpr[rd] = lane->gpr[rs1] < lane->gpr[rs2];
        break; /* sltu */
    case 0x4:
        if (funct7 == 0x00)
            lane->gpr[rd] = lane->gpr[rs1] ^ lane->gpr[rs2]; /* xor */
        else if (funct7 == 0x01)
            lane->gpr[rd] =
                (int32_t)lane->gpr[rs1] / (int32_t)lane->gpr[rs2]; /* div */
        break;
    case 0x5:
        if (funct7 == 0x00)
            lane->gpr[rd] = lane->gpr[rs1] >> (lane->gpr[rs2] & 0x1F); /* srl */
        else
            lane->gpr[rd] =
                (int32_t)lane->gpr[rs1] >> (lane->gpr[rs2] & 0x1F); /* sra  */
        break;
    case 0x6:
        if (funct7 == 0x00)
            lane->gpr[rd] = lane->gpr[rs1] | lane->gpr[rs2]; /* or */
        else if (funct7 == 0x01)
            lane->gpr[rd] =
                (int32_t)lane->gpr[rs1] % (int32_t)lane->gpr[rs2]; /* rem */
        break;
    case 0x7:
        lane->gpr[rd] = lane->gpr[rs1] & lane->gpr[rs2];
        break; /* and  */
    }
}

static inline void exec_branch(GPGPULane *lane, uint32_t *active_mask,
                               uint32_t lane_idx, uint32_t insn) {
    uint32_t funct3 = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    uint32_t rs2 = (insn >> 20) & 0x1F;
    int32_t imm = ((int32_t)(insn & 0x80000000) >> 19) |
                  ((insn & 0x00000080) << 4) | ((insn >> 20) & 0x7E0) |
                  ((insn >> 7) & 0x1E);

    int taken = 0;
    switch (funct3) {
    case 0x0: taken = (lane->gpr[rs1] == lane->gpr[rs2]); break;        /* beq  */
    case 0x1: taken = (lane->gpr[rs1] != lane->gpr[rs2]); break;        /* bne  */
    case 0x4: taken = ((int32_t)lane->gpr[rs1] <  (int32_t)lane->gpr[rs2]); break;  /* blt  */
    case 0x5: taken = ((int32_t)lane->gpr[rs1] >= (int32_t)lane->gpr[rs2]); break;  /* bge  */
    case 0x6: taken = (lane->gpr[rs1] <  lane->gpr[rs2]); break;        /* bltu */
    case 0x7: taken = (lane->gpr[rs1] >= lane->gpr[rs2]); break;        /* bgeu */
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                    "gpgpu: unhandled BRANCH funct3=0x%x pc=0x%x insn=0x%08x\n",
                    funct3, lane->pc, insn);
        break;
    }

    if (taken)
        lane->pc += imm; /* 跳转：pc 加偏移，外层不再 +4 */
    else
        lane->pc += 4; /* 不跳：正常 +4 */
}

static inline void exec_jal(GPGPULane *lane, uint32_t insn) {
    uint32_t rd = (insn >> 7) & 0x1F;
    int32_t imm = 0;
    imm |= (insn & 0x80000000) >> 11; // imm[20]
    imm |= (insn & 0x000FF000);       // imm[19:12]
    imm |= (insn & 0x00100000) >> 9;  // imm[11]
    imm |= (insn & 0x7FE00000) >> 20; // imm[10:1]

    // 符号扩展 bit20
    if (imm & (1 << 20))
        imm |= 0xFFE00000;

    if (rd > 0)
        lane->gpr[rd] = lane->pc + 4;
    lane->pc += imm;
}

static inline void exec_jalr(GPGPULane *lane, uint32_t insn) {
    uint32_t rd = (insn >> 7) & 0x1F;
    uint32_t funct3 = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    int32_t imm = (int32_t)insn >> 20; // 算术右移自带符号扩展

    if (funct3 != 0x0) {
        // 非法 jalr，可按你的模拟器设计处理
        return;
    }

    uint32_t next_pc = lane->pc + 4;
    uint32_t target = (lane->gpr[rs1] + imm) & ~1u;

    lane->pc = target;

    if (rd != 0)
        lane->gpr[rd] = next_pc;
}

static inline bool exec_fload(GPGPUState *s, GPGPULane *lane, uint32_t insn) {
    uint32_t rd = (insn >> 7) & 0x1F;
    uint32_t funct3 = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    int32_t imm = (int32_t)insn >> 20;
    uint32_t addr = lane->gpr[rs1] + imm;

    if (funct3 == 0x2) { /* flw */
        if (!gpgpu_vm_read(s, addr, &lane->fpr[rd], sizeof(uint32_t),
                           GPGPU_VM_ACCESS_READ)) return false;
    }
    return true;
}

static inline bool exec_fstore(GPGPUState *s, GPGPULane *lane, uint32_t insn) {
    uint32_t funct3 = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    uint32_t rs2 = (insn >> 20) & 0x1F;
    int32_t imm = ((int32_t)(insn & 0xFE000000) >> 20) | ((insn >> 7) & 0x1F);

    uint32_t addr = lane->gpr[rs1] + imm;

    if (funct3 == 0x2) {
        if (!gpgpu_vm_write(s, addr, &lane->fpr[rs2], sizeof(uint32_t)))
            return false;
    }
    return true;
}

static inline void exec_fmadd(GPGPULane *lane, uint32_t insn) {
    uint32_t rd = (insn >> 7) & 0x1F;
    // uint32_t rm  = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    uint32_t rs2 = (insn >> 20) & 0x1F;
    // uint32_t fmt = (insn >> 25) & 0x3;
    uint32_t rs3 = (insn >> 27) & 0x1F;

    lane->fpr[rd] = float_to_u32(u32_to_float(lane->fpr[rs1]) *
                                     u32_to_float(lane->fpr[rs2]) +
                                 u32_to_float(lane->fpr[rs3]));
}

static inline void exec_vshfl(GPGPUWarp *warp, uint32_t current_mask,
                              uint32_t insn) {
    uint32_t rd = (insn >> 7) & 0x1F;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    uint32_t laneMask = (insn >> 20) & 0x1F;

    uint32_t snapshot[GPGPU_WARP_SIZE];
    for (int i = 0; i < GPGPU_WARP_SIZE; i++) {
        snapshot[i] = warp->lanes[i].fpr[rs1];
    }

    for (int i = 0; i < GPGPU_WARP_SIZE; i++) {
        if (!(current_mask & (1u << i)))
            continue;
        uint32_t src_lane = i ^ laneMask;
        warp->lanes[i].fpr[rd] = snapshot[src_lane];
    }
}

/* TODO: Implement warp initialization */
void gpgpu_core_init_warp(GPGPUWarp *warp, uint32_t pc, uint32_t thread_id_base,
                          const uint32_t block_id[3], uint32_t num_threads,
                          uint32_t warp_id, uint32_t block_id_linear) {
    for (int i = 0; i < GPGPU_WARP_SIZE; i++) {
        memset(warp->lanes[i].gpr, 0, sizeof(warp->lanes[i].gpr));
        memset(warp->lanes[i].fpr, 0, sizeof(warp->lanes[i].fpr));
        warp->lanes[i].pc = pc;
        warp->lanes[i].active = (i < num_threads);
        warp->lanes[i].mhartid =
            MHARTID_ENCODE(block_id_linear, warp_id, thread_id_base + i);
    }
    warp->warp_id = warp_id;
    warp->thread_id_base = thread_id_base;
    memcpy(warp->block_id, block_id, sizeof(warp->block_id));
    uint32_t mask = 0;
    for (int i = 0; i < num_threads; i++) {
        mask |= 1u << i;
    }
    warp->active_mask = mask;
}

/* TODO: Implement warp execution (RV32I + RV32F interpreter) */
int gpgpu_core_exec_warp(GPGPUState *s, GPGPUWarp *warp, uint32_t max_cycles) {
    uint32_t cycles = 0;
    GPGPUWarpWorker *worker = gpgpu_vm_current_worker(s);

    while (warp->active_mask && cycles < max_cycles) {
        if (worker && qatomic_read(&s->warp_scheduler.cancelled)) {
            return -1;
        }
        cycles++;

        // 取指
        uint32_t min_pc = 0xFFFFFFFF;
        uint32_t current_mask = 0;
        uint32_t temp_mask = warp->active_mask;
        while (temp_mask) {
            uint32_t lane = __builtin_ctz(temp_mask);
            uint32_t pc = warp->lanes[lane].pc;
            if (pc < min_pc) {
                min_pc = pc;
                current_mask = 1u
                               << lane; // 重置：发现更小的 PC，之前积累的都作废
            } else if (pc == min_pc) {
                current_mask |= 1u
                                << lane; // 累加：和当前 min_pc 相等的也加进来
            }
            temp_mask &= temp_mask - 1;
        }

        uint32_t first = __builtin_ctz(current_mask);
        uint32_t insn;
        if (worker) {
            worker->simt_instructions++;
            worker->lane_instructions += __builtin_popcount(current_mask);
        }
        if (!gpgpu_vm_read(s, warp->lanes[first].pc, &insn, sizeof(insn),
                           GPGPU_VM_ACCESS_EXEC)) {
            return -1;
        }

        // 对每个活跃 lane 执行
        for (int i = 0; i < GPGPU_WARP_SIZE; i++) {
            if (!(current_mask & (1u << i)))
                continue;

            GPGPULane *lane = &warp->lanes[i];

            // 译码
            uint32_t opcode = insn & 0x7F;
            int taken_branch = 0;
            switch (opcode) {
            case 0x03:
                if (!exec_load(s, lane, insn)) return -1;
                break;
            case 0x07:
                if (!exec_fload(s, lane, insn)) return -1;
                break;
            case 0x0B:
                if (i ==
                    __builtin_ctz(current_mask)) { // 只让第一个活跃 lane 触发
                    exec_vshfl(warp, current_mask, insn);
                }
                break;
            case 0x13:
                exec_op_imm(lane, insn);
                break;
            case 0x23:
                if (!exec_store(s, lane, insn)) return -1;
                break;
            case 0x27:
                if (!exec_fstore(s, lane, insn)) return -1;
                break;
            case 0x33:
                exec_op(lane, insn);
                break;
            case 0x37:
                lane->gpr[(insn >> 7) & 0x1F] = insn & 0xFFFFF000;
                break; /* lui  */
            case 0x43:
                exec_fmadd(lane, insn);
                break;
            case 0x53:
                exec_fp(lane, insn);
                break;
            case 0x63:
                exec_branch(lane, &warp->active_mask, i, insn);
                taken_branch = 1;
                break;
            case 0x6F:
                exec_jal(lane, insn);
                taken_branch = 1;
                break;
            case 0x67:
                exec_jalr(lane, insn);
                taken_branch = 1;
                break;
            case 0x73:
                if (insn == 0x00100073) { /* ebreak */
                    warp->active_mask &= ~(1u << i);
                    taken_branch = 1; /* ebreak 不加 pc，直接跳过 +4 */
                } else if (((insn >> 12) & 0x7) == 0x2) { /* csrrs */
                    uint32_t csr = (insn >> 20) & 0xFFF;
                    uint32_t rd = (insn >> 7) & 0x1F;
                    if (csr == CSR_MHARTID)
                        lane->gpr[rd] = lane->mhartid;
                }
                break;
            default:
                qemu_log_mask(LOG_GUEST_ERROR,
                              "gpgpu: illegal RV32 opcode=0x%02x pc=0x%x "
                              "insn=0x%08x\n", opcode, lane->pc, insn);
                if (worker) {
                    worker->vm.error_bits |= GPGPU_ERR_KERNEL_FAULT;
                }
                return -1;
            }

            if (!taken_branch)
                lane->pc += 4;
        }
    }

    if (warp->active_mask) {
        if (worker) {
            worker->vm.error_bits |= GPGPU_ERR_ENGINE_HANG;
        }
        return -1;
    }
    return 0;
}

bool gpgpu_dispatch_validate(GPGPUState *s) {
    uint64_t block_threads;
    uint64_t grid_blocks;

    if (s->kernel.kernel_addr > UINT32_MAX ||
        !gpgpu_vm_span(s, s->kernel.kernel_addr, sizeof(uint32_t),
                       GPGPU_VM_ACCESS_EXEC)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gpgpu: dispatch refused, kernel_addr=0x%lx out of vram "
                      "(size=0x%lx)\n",
                      s->kernel.kernel_addr, s->vram_size);
        gpgpu_set_error(s, GPGPU_ERR_INVALID_CMD);
        return false;
    }
    /* args 起始至少要在 VRAM 内(具体 size 未知,只能下限检查) */
    if (s->kernel.kernel_args > UINT32_MAX ||
        !gpgpu_vm_span(s, s->kernel.kernel_args, sizeof(uint32_t),
                       GPGPU_VM_ACCESS_READ)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gpgpu: dispatch refused, kernel_args=0x%lx out of vram "
                      "(size=0x%lx)\n",
                      s->kernel.kernel_args, s->vram_size);
        gpgpu_set_error(s, GPGPU_ERR_INVALID_CMD);
        return false;
    }
    if (!s->kernel.grid_dim[0] || !s->kernel.grid_dim[1] ||
        !s->kernel.grid_dim[2] || !s->kernel.block_dim[0] ||
        !s->kernel.block_dim[1] || !s->kernel.block_dim[2]) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gpgpu: dispatch refused, zero grid/block dimension\n");
        gpgpu_set_error(s, GPGPU_ERR_INVALID_CMD);
        return false;
    }
    block_threads = (uint64_t)s->kernel.block_dim[0] *
                    s->kernel.block_dim[1] * s->kernel.block_dim[2];
    grid_blocks = (uint64_t)s->kernel.grid_dim[0] *
                  s->kernel.grid_dim[1] * s->kernel.grid_dim[2];
    if (block_threads > GPGPU_MAX_THREADS_PER_BLOCK ||
        grid_blocks > GPGPU_MAX_GRID_BLOCKS) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gpgpu: dispatch refused, launch geometry too large\n");
        gpgpu_set_error(s, GPGPU_ERR_INVALID_CMD);
        return false;
    }
    if ((s->kernel.shared_mem_size & GPGPU_FAST_KERNEL_MASK) !=
            GPGPU_FAST_KERNEL_MAGIC &&
        s->kernel.shared_mem_size > GPGPU_MAX_SHARED_MEM) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gpgpu: dispatch refused, shared memory too large\n");
        gpgpu_set_error(s, GPGPU_ERR_INVALID_CMD);
        return false;
    }
    return true;
}
static void worker_vm_begin_batch(GPGPUWarpWorker *worker)
{
    worker->vm.tlb_hits = 0;
    worker->vm.tlb_misses = 0;
    worker->vm.page_walks = 0;
    worker->vm.vm_faults = 0;
    worker->vm.fault_valid = false;
    worker->vm.fault_addr = 0;
    worker->vm.fault_context = 0;
    worker->vm.fault_access = 0;
    worker->vm.error_bits = 0;
    worker->jobs = 0;
    worker->simt_instructions = 0;
    worker->lane_instructions = 0;
    worker->busy_ns = 0;
}

static void scheduler_update_parallelism(GPGPUWarpScheduler *scheduler,
                                         int running)
{
    int observed = qatomic_read(&scheduler->max_running_workers);

    while (running > observed &&
           qatomic_cmpxchg(&scheduler->max_running_workers,
                           observed, running) != observed) {
        observed = qatomic_read(&scheduler->max_running_workers);
    }
}

static int worker_execute_warp(GPGPUWarpWorker *worker, uint32_t linear_warp)
{
    GPGPUState *s = worker->device;
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    const GPGPUKernelParams *dispatch = &scheduler->dispatch;
    uint32_t block_linear = linear_warp / scheduler->warps_per_block;
    uint32_t warp_id = linear_warp % scheduler->warps_per_block;
    uint32_t blocks_xy = dispatch->grid_dim[0] * dispatch->grid_dim[1];
    uint32_t block_id[3] = {
        block_linear % dispatch->grid_dim[0],
        (block_linear / dispatch->grid_dim[0]) % dispatch->grid_dim[1],
        block_linear / blocks_xy,
    };
    uint32_t thread_id_base = warp_id * GPGPU_WARP_SIZE;
    uint32_t remaining = scheduler->block_threads - thread_id_base;
    uint32_t num_threads = MIN(remaining, (uint32_t)GPGPU_WARP_SIZE);
    GPGPUWarp warp;

    gpgpu_core_init_warp(&warp, (uint32_t)dispatch->kernel_addr,
                         thread_id_base, block_id, num_threads,
                         warp_id, block_linear);
    for (unsigned lane = 0; lane < GPGPU_WARP_SIZE; lane++) {
        warp.lanes[lane].gpr[10] = (uint32_t)dispatch->kernel_args;
    }
    return gpgpu_core_exec_warp(s, &warp, 100000);
}

static gpointer gpgpu_warp_worker_thread(gpointer opaque)
{
    GPGPUWarpWorker *worker = opaque;
    GPGPUState *s = worker->device;
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    for (;;) {
        g_mutex_lock(&scheduler->lock);
        while (!scheduler->stopping &&
               worker->seen_epoch == scheduler->epoch) {
            g_cond_wait(&scheduler->start_cond, &scheduler->lock);
        }
        if (scheduler->stopping) {
            g_mutex_unlock(&scheduler->lock);
            break;
        }
        worker->seen_epoch = scheduler->epoch;
        if (worker->id >= scheduler->active_workers) {
            g_mutex_unlock(&scheduler->lock);
            continue;
        }
        g_mutex_unlock(&scheduler->lock);

        gpgpu_vm_worker_enter(worker);
        while (!qatomic_read(&scheduler->cancelled)) {
            uint32_t linear_warp = qatomic_fetch_inc(&scheduler->next_warp);
            int running;
            int64_t started_ns;
            int result;

            if (linear_warp >= scheduler->total_warps) {
                break;
            }
            running = qatomic_fetch_inc(&scheduler->running_workers) + 1;
            scheduler_update_parallelism(scheduler, running);
            started_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
            worker->jobs++;
            result = worker_execute_warp(worker, linear_warp);
            worker->busy_ns += qemu_clock_get_ns(QEMU_CLOCK_HOST) - started_ns;
            qatomic_fetch_dec(&scheduler->running_workers);
            if (result < 0) {
                g_mutex_lock(&scheduler->lock);
                if (!scheduler->result) {
                    scheduler->result = -1;
                    scheduler->fault_valid = worker->vm.fault_valid;
                    scheduler->fault_addr = worker->vm.fault_addr;
                    scheduler->fault_context = worker->vm.fault_context;
                    scheduler->fault_access = worker->vm.fault_access;
                    scheduler->error_bits = worker->vm.error_bits;
                }
                qatomic_set(&scheduler->cancelled, 1);
                g_mutex_unlock(&scheduler->lock);
                break;
            }
        }
        gpgpu_vm_worker_leave();

        g_mutex_lock(&scheduler->lock);
        if (--scheduler->pending_workers == 0) {
            scheduler->active = false;
            g_cond_broadcast(&scheduler->done_cond);
        }
        g_mutex_unlock(&scheduler->lock);
    }
    return NULL;
}

void gpgpu_core_pool_init(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    g_mutex_init(&scheduler->lock);
    g_cond_init(&scheduler->start_cond);
    g_cond_init(&scheduler->done_cond);
    scheduler->initialized = true;
    for (unsigned i = 0; i < GPGPU_WARP_POOL_SIZE; i++) {
        GPGPUWarpWorker *worker = &scheduler->workers[i];
        g_autofree char *name = g_strdup_printf("gpgpu-warp-%u", i);

        worker->device = s;
        worker->id = i;
        worker->thread = g_thread_new(name, gpgpu_warp_worker_thread, worker);
    }
}

void gpgpu_core_pool_reset(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    if (!scheduler->initialized) {
        return;
    }
    g_mutex_lock(&scheduler->lock);
    qatomic_set(&scheduler->cancelled, 1);
    while (scheduler->active) {
        g_cond_wait(&scheduler->done_cond, &scheduler->lock);
    }
    for (unsigned i = 0; i < GPGPU_WARP_POOL_SIZE; i++) {
        memset(scheduler->workers[i].vm.tlb, 0,
               sizeof(scheduler->workers[i].vm.tlb));
        scheduler->workers[i].vm.tlb_clock = 0;
    }
    g_mutex_unlock(&scheduler->lock);
}

void gpgpu_core_pool_cleanup(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    if (!scheduler->initialized) {
        return;
    }
    gpgpu_core_pool_reset(s);
    g_mutex_lock(&scheduler->lock);
    scheduler->stopping = true;
    g_cond_broadcast(&scheduler->start_cond);
    g_mutex_unlock(&scheduler->lock);
    for (unsigned i = 0; i < GPGPU_WARP_POOL_SIZE; i++) {
        g_thread_join(scheduler->workers[i].thread);
        scheduler->workers[i].thread = NULL;
    }
    g_cond_clear(&scheduler->done_cond);
    g_cond_clear(&scheduler->start_cond);
    g_mutex_clear(&scheduler->lock);
    scheduler->initialized = false;
}

int gpgpu_core_exec_kernel(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    uint64_t block_threads;
    uint64_t grid_blocks;

    if (!gpgpu_dispatch_validate(s) || !scheduler->initialized) {
        return -1;
    }
    block_threads = (uint64_t)s->kernel.block_dim[0] *
                    s->kernel.block_dim[1] * s->kernel.block_dim[2];
    grid_blocks = (uint64_t)s->kernel.grid_dim[0] *
                  s->kernel.grid_dim[1] * s->kernel.grid_dim[2];

    g_mutex_lock(&scheduler->lock);
    g_assert(!scheduler->active);
    scheduler->dispatch = s->kernel;
    scheduler->block_threads = block_threads;
    scheduler->warps_per_block =
        (block_threads + GPGPU_WARP_SIZE - 1) / GPGPU_WARP_SIZE;
    scheduler->total_warps = grid_blocks * scheduler->warps_per_block;
    scheduler->active_workers = s->warp_workers;
    scheduler->pending_workers = s->warp_workers;
    scheduler->next_warp = 0;
    scheduler->dispatch_reset_generation = s->reset_generation;
    scheduler->result = 0;
    scheduler->fault_valid = false;
    scheduler->error_bits = 0;
    qatomic_set(&scheduler->cancelled, 0);
    qatomic_set(&scheduler->running_workers, 0);
    qatomic_set(&scheduler->max_running_workers, 0);
    for (unsigned i = 0; i < s->warp_workers; i++) {
        worker_vm_begin_batch(&scheduler->workers[i]);
    }
    scheduler->active = true;
    scheduler->epoch++;
    g_cond_broadcast(&scheduler->start_cond);
    while (scheduler->active) {
        g_cond_wait(&scheduler->done_cond, &scheduler->lock);
    }

    s->perf.warp_batches++;
    s->perf.max_parallel_workers = MAX(s->perf.max_parallel_workers,
        (uint32_t)qatomic_read(&scheduler->max_running_workers));
    for (unsigned i = 0; i < s->warp_workers; i++) {
        GPGPUWarpWorker *worker = &scheduler->workers[i];

        s->perf.warp_jobs += worker->jobs;
        s->perf.simt_instructions += worker->simt_instructions;
        s->perf.lane_instructions += worker->lane_instructions;
        s->perf.warp_worker_busy_ns += worker->busy_ns;
        s->perf.tlb_hits += worker->vm.tlb_hits;
        s->perf.tlb_misses += worker->vm.tlb_misses;
        s->perf.page_walks += worker->vm.page_walks;
        s->perf.vm_faults += worker->vm.vm_faults;
    }
    if (scheduler->result < 0) {
        s->error_status |= scheduler->error_bits;
        if (scheduler->fault_valid) {
            s->vm_fault_addr = scheduler->fault_addr;
            s->vm_fault_context = scheduler->fault_context;
            s->vm_fault_access = scheduler->fault_access;
        }
    }
    int result = scheduler->result;
    g_mutex_unlock(&scheduler->lock);
    return result;
}

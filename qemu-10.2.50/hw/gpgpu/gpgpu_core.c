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

static inline void cycle_slot_mask(GPGPUWarpWorker *worker,
                                   GPGPUCycleEvent event,
                                   GPGPUWarpSlot *slot,
                                   uint32_t pc, uint32_t insn,
                                   uint32_t lane_mask,
                                   uint64_t begin, uint64_t end)
{
    if (!worker->device->trace.cycle_enabled) {
        return;
    }
    gpgpu_trace_cycle_emit(worker->device, worker->id, event,
        slot ? slot - worker->slots : 0,
        slot ? slot->slot_generation : 0,
        slot ? slot->linear_warp : 0, pc, insn, lane_mask, begin, end);
}

static inline void cycle_slot(GPGPUWarpWorker *worker,
                              GPGPUCycleEvent event, GPGPUWarpSlot *slot,
                              uint32_t pc, uint32_t insn,
                              uint64_t begin, uint64_t end)
{
    cycle_slot_mask(worker, event, slot, pc, insn,
                    slot ? slot->warp.active_mask : 0, begin, end);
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
static size_t store_width(uint32_t funct3, bool fpr)
{
    return funct3 == 2 ? 4 : !fpr && funct3 == 0 ? 1 : 0;
}

static inline bool exec_store(GPGPUState *s, GPGPULane *lane,
                              uint32_t insn, bool fpr) {
    uint32_t funct3 = (insn >> 12) & 0x7;
    uint32_t rs1 = (insn >> 15) & 0x1F;
    uint32_t rs2 = (insn >> 20) & 0x1F;
    int32_t imm = ((int32_t)(insn & 0xFE000000) >> 20) | ((insn >> 7) & 0x1F);
    size_t width = store_width(funct3, fpr);
    uint32_t addr = lane->gpr[rs1] + imm;
    const uint32_t *value = fpr ? &lane->fpr[rs2] : &lane->gpr[rs2];

    return !width || gpgpu_vm_write(s, addr, value, width);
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

/* A replayable fault must not leave stores from earlier lanes visible.  Probe
 * the complete min-PC mask, including any 64 KiB boundary crossing, before
 * the first write.  Publishing remains safe because issue holds this worker's
 * VM-access lock, while page-table and VRAM ownership changes acquire every
 * worker VM-access lock in ascending worker-id order. */
static bool preflight_store_mask(GPGPUState *s, GPGPUWarp *warp,
                                 uint32_t mask, uint32_t insn, bool fpr)
{
    uint32_t funct3 = (insn >> 12) & 7;
    uint32_t rs1 = (insn >> 15) & 0x1f;
    int32_t imm = ((int32_t)(insn & 0xfe000000) >> 20) |
                  ((insn >> 7) & 0x1f);
    size_t width = store_width(funct3, fpr);

    if (!width) {
        return true;
    }
    for (unsigned lane = 0; lane < GPGPU_WARP_SIZE; lane++) {
        uint32_t address;

        if (!(mask & (1U << lane))) {
            continue;
        }
        address = warp->lanes[lane].gpr[rs1] + imm;
        if (!gpgpu_vm_probe(s, address, width, GPGPU_VM_ACCESS_WRITE)) {
            return false;
        }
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

typedef struct GPGPUInsnDeps {
    uint32_t gpr_sources;
    uint32_t fpr_sources;
    int8_t gpr_dest;
    int8_t fpr_dest;
    bool shuffle;
    bool load;
} GPGPUInsnDeps;

static uint32_t warp_min_pc_mask(const GPGPUWarp *warp)
{
    uint32_t min_pc = UINT32_MAX;
    uint32_t current_mask = 0;
    uint32_t remaining = warp->active_mask;

    while (remaining) {
        uint32_t lane = __builtin_ctz(remaining);
        uint32_t pc = warp->lanes[lane].pc;

        if (pc < min_pc) {
            min_pc = pc;
            current_mask = 1U << lane;
        } else if (pc == min_pc) {
            current_mask |= 1U << lane;
        }
        remaining &= remaining - 1;
    }
    return current_mask;
}

static bool decode_dependencies(uint32_t insn, GPGPUInsnDeps *deps)
{
    uint32_t opcode = insn & 0x7f;
    uint32_t rd = (insn >> 7) & 0x1f;
    uint32_t rs1 = (insn >> 15) & 0x1f;
    uint32_t rs2 = (insn >> 20) & 0x1f;
    uint32_t funct7 = (insn >> 25) & 0x7f;

    *deps = (GPGPUInsnDeps) { .gpr_dest = -1, .fpr_dest = -1 };
    switch (opcode) {
    case 0x03:
        if (((insn >> 12) & 7) != 0 && ((insn >> 12) & 7) != 1 &&
            ((insn >> 12) & 7) != 2 && ((insn >> 12) & 7) != 4 &&
            ((insn >> 12) & 7) != 5) {
            return false;
        }
        deps->gpr_sources = 1U << rs1;
        deps->gpr_dest = rd;
        deps->load = true;
        break;
    case 0x07:
        if (((insn >> 12) & 7) != 2) {
            return false;
        }
        deps->gpr_sources = 1U << rs1;
        deps->fpr_dest = rd;
        deps->load = true;
        break;
    case 0x0b:
        deps->fpr_sources = 1U << rs1;
        deps->fpr_dest = rd;
        deps->shuffle = true;
        break;
    case 0x13:
        deps->gpr_sources = 1U << rs1;
        deps->gpr_dest = rd;
        break;
    case 0x23:
        deps->gpr_sources = (1U << rs1) | (1U << rs2);
        break;
    case 0x27:
        deps->gpr_sources = 1U << rs1;
        deps->fpr_sources = 1U << rs2;
        break;
    case 0x33:
        deps->gpr_sources = (1U << rs1) | (1U << rs2);
        deps->gpr_dest = rd;
        break;
    case 0x37:
    case 0x6f:
        deps->gpr_dest = rd;
        break;
    case 0x43:
        deps->fpr_sources = (1U << rs1) | (1U << rs2) |
                            (1U << ((insn >> 27) & 0x1f));
        deps->fpr_dest = rd;
        break;
    case 0x53:
        switch (funct7) {
        case 0x60:
        case 0x70:
            deps->fpr_sources = 1U << rs1;
            deps->gpr_dest = rd;
            break;
        case 0x68:
        case 0x78:
            deps->gpr_sources = 1U << rs1;
            deps->fpr_dest = rd;
            break;
        case 0x22:
        case 0x24:
        case 0x26:
        case 0x2c:
        case 0x7c:
            deps->fpr_sources = 1U << rs1;
            deps->fpr_dest = rd;
            break;
        case 0x50:
            deps->fpr_sources = (1U << rs1) | (1U << rs2);
            deps->gpr_dest = rd;
            break;
        default:
            deps->fpr_sources = (1U << rs1) | (1U << rs2);
            deps->fpr_dest = rd;
            break;
        }
        break;
    case 0x63:
        deps->gpr_sources = (1U << rs1) | (1U << rs2);
        break;
    case 0x67:
        deps->gpr_sources = 1U << rs1;
        deps->gpr_dest = rd;
        break;
    case 0x73:
        if (insn != 0x00100073) {
            if (((insn >> 12) & 7) != 2) {
                return false;
            }
            if (rs1) {
                deps->gpr_sources = 1U << rs1;
            }
            deps->gpr_dest = rd;
        }
        break;
    default:
        return false;
    }
    return true;
}

static bool scoreboard_blocked(const GPGPUWarpSlot *slot,
                               const GPGPUInsnDeps *deps,
                               uint32_t current_mask, uint32_t insn)
{
    uint32_t registers = deps->gpr_sources;

    while (registers) {
        uint32_t reg = __builtin_ctz(registers);

        if (slot->pending_gpr[reg] & current_mask) {
            return true;
        }
        registers &= registers - 1;
    }
    registers = deps->fpr_sources;
    while (registers) {
        uint32_t reg = __builtin_ctz(registers);

        /* Shuffle consumes the XOR-selected donor lane, not this lane. */
        if (!deps->shuffle && (slot->pending_fpr[reg] & current_mask)) {
            return true;
        }
        registers &= registers - 1;
    }
    if (deps->gpr_dest > 0 &&
        (slot->pending_gpr[deps->gpr_dest] & current_mask)) {
        return true;
    }
    if (deps->fpr_dest >= 0 &&
        (slot->pending_fpr[deps->fpr_dest] & current_mask)) {
        return true;
    }
    if (deps->shuffle) {
        uint32_t rs1 = (insn >> 15) & 0x1f;
        uint32_t selector = (insn >> 20) & 0x1f;

        for (unsigned lane = 0; lane < GPGPU_WARP_SIZE; lane++) {
            if ((current_mask & (1U << lane)) &&
                (slot->pending_fpr[rs1] & (1U << (lane ^ selector)))) {
                return true;
            }
        }
    }
    return false;
}

static GPGPULoadCompletion *load_queue_entry(GPGPUWarpSlot *slot)
{
    for (unsigned i = 0; i < GPGPU_MAX_LOAD_COMPLETIONS; i++) {
        if (!slot->loads[i].valid) {
            return &slot->loads[i];
        }
    }
    return NULL;
}

typedef enum GPGPUSlotState {
    GPGPU_SLOT_FAULT = -1,
    GPGPU_SLOT_DRAIN,
    GPGPU_SLOT_SCOREBOARD,
    GPGPU_SLOT_QUEUE_FULL,
    GPGPU_SLOT_READY,
} GPGPUSlotState;

typedef struct GPGPUIssue {
    GPGPUInsnDeps deps;
    uint32_t current_mask;
    uint32_t insn;
} GPGPUIssue;

static bool read_load_value(GPGPUState *s, GPGPULane *lane, uint32_t insn,
                            bool fpr, uint32_t *value)
{
    uint32_t funct3 = (insn >> 12) & 7;
    uint32_t rs1 = (insn >> 15) & 0x1f;
    uint32_t address = lane->gpr[rs1] + ((int32_t)insn >> 20);
    uint8_t bytes[4];
    size_t width;

    if (fpr || funct3 == 2) {
        width = 4;
    } else if (funct3 == 0 || funct3 == 4) {
        width = 1;
    } else {
        width = 2;
    }
    if (!gpgpu_vm_read(s, address, bytes, width, GPGPU_VM_ACCESS_READ)) {
        return false;
    }
    if (width == 1) {
        *value = funct3 == 0 ? (uint32_t)(int32_t)(int8_t)bytes[0] : bytes[0];
    } else if (width == 2) {
        uint16_t raw = (uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8);

        *value = funct3 == 1 ? (uint32_t)(int32_t)(int16_t)raw : raw;
    } else {
        *value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
                 ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
    }
    return true;
}

static int issue_load(GPGPUWarpWorker *worker, GPGPUWarpSlot *slot,
                      uint32_t current_mask, uint32_t insn, bool fpr,
                      uint32_t pc)
{
    GPGPULoadCompletion *completion = load_queue_entry(slot);
    uint32_t values[GPGPU_WARP_SIZE] = { 0 };
    uint32_t rd = (insn >> 7) & 0x1f;

    if (!completion) {
        return 0;
    }
    for (unsigned lane = 0; lane < GPGPU_WARP_SIZE; lane++) {
        if ((current_mask & (1U << lane)) &&
            !read_load_value(worker->device, &slot->warp.lanes[lane], insn,
                             fpr, &values[lane])) {
            return -1;
        }
    }
    *completion = (GPGPULoadCompletion) {
        .valid = true,
        .fpr = fpr,
        .rd = rd,
        .pc = pc,
        .insn = insn,
        .lane_mask = current_mask,
        .ready_cycle = worker->sim_cycle +
                       worker->device->global_mem_latency_cycles,
        .dispatch_epoch = worker->dispatch_epoch,
        .slot_generation = slot->slot_generation,
        .reset_generation = worker->dispatch_reset_generation,
    };
    memcpy(completion->values, values, sizeof(values));
    if (fpr) {
        slot->pending_fpr[rd] |= current_mask;
    } else if (rd) {
        slot->pending_gpr[rd] |= current_mask;
    }
    for (unsigned lane = 0; lane < GPGPU_WARP_SIZE; lane++) {
        if (current_mask & (1U << lane)) {
            slot->warp.lanes[lane].pc += 4;
        }
    }
    worker->load_issues++;
    cycle_slot_mask(worker, GPGPU_CYCLE_LOAD_ISSUE, slot, pc, insn,
                    current_mask, worker->sim_cycle,
                    worker->sim_cycle + 1);
    return 1;
}

/* Decode once so scheduling and issue agree on the exact dependency state. */
static GPGPUSlotState gpgpu_core_prepare_slot(GPGPUWarpWorker *worker,
                                              GPGPUWarpSlot *slot,
                                              GPGPUIssue *issue)
{
    GPGPUWarp *warp = &slot->warp;
    uint32_t first;

    memset(issue, 0, sizeof(*issue));
    issue->current_mask = warp_min_pc_mask(warp);
    if (!issue->current_mask) {
        return GPGPU_SLOT_DRAIN;
    }
    if (slot->issued >= GPGPU_WARP_ISSUE_BUDGET) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gpgpu: managed hang reason=issue-budget worker=%u "
                      "slot=%td warp=%u issued=%" PRIu64 " pc=%08x "
                      "run_state=%d\n",
                      worker->id, slot - worker->slots, slot->linear_warp,
                      slot->issued,
                      warp->lanes[__builtin_ctz(issue->current_mask)].pc,
                      qatomic_read(&slot->run_state));
        worker->vm.error_bits |= GPGPU_ERR_ENGINE_HANG;
        return GPGPU_SLOT_FAULT;
    }
    first = __builtin_ctz(issue->current_mask);
    if (!gpgpu_vm_read(worker->device, warp->lanes[first].pc,
                       &issue->insn, sizeof(issue->insn),
                       GPGPU_VM_ACCESS_EXEC)) {
        return GPGPU_SLOT_FAULT;
    }
    if (!decode_dependencies(issue->insn, &issue->deps)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gpgpu: illegal RV32 opcode=0x%02x pc=0x%x "
                      "insn=0x%08x\n", issue->insn & 0x7f,
                      warp->lanes[first].pc, issue->insn);
        worker->vm.error_bits |= GPGPU_ERR_KERNEL_FAULT;
        return GPGPU_SLOT_FAULT;
    }
    if (scoreboard_blocked(slot, &issue->deps, issue->current_mask,
                           issue->insn)) {
        return GPGPU_SLOT_SCOREBOARD;
    }
    if (issue->deps.load && !load_queue_entry(slot)) {
        return GPGPU_SLOT_QUEUE_FULL;
    }
    return GPGPU_SLOT_READY;
}

/* Issue exactly the min-PC instruction prepared by this scheduling cycle. */
static int gpgpu_core_issue_slot(GPGPUWarpWorker *worker,
                                 GPGPUWarpSlot *slot,
                                 const GPGPUIssue *issue)
{
    GPGPUState *s = worker->device;
    GPGPUWarp *warp = &slot->warp;
    uint32_t current_mask = issue->current_mask;
    uint32_t insn = issue->insn;
    uint32_t pc = warp->lanes[__builtin_ctz(current_mask)].pc;
    uint32_t opcode = insn & 0x7f;

    if (issue->deps.load) {
        int result = issue_load(worker, slot, current_mask, insn,
                                opcode == 0x07, pc);
        if (result < 0) {
            return result;
        }
        g_assert(result > 0);
    } else {
        if ((opcode == 0x23 || opcode == 0x27) &&
            !preflight_store_mask(s, warp, current_mask, insn,
                                  opcode == 0x27)) {
            return -1;
        }
        if (issue->deps.shuffle) {
            exec_vshfl(warp, current_mask, insn);
        }
        for (unsigned i = 0; i < GPGPU_WARP_SIZE; i++) {
            GPGPULane *lane;
            bool pc_written = false;

            if (!(current_mask & (1U << i))) {
                continue;
            }
            lane = &warp->lanes[i];
            switch (opcode) {
            case 0x0b:
                break;
            case 0x13:
                exec_op_imm(lane, insn);
                break;
            case 0x23:
                if (!exec_store(s, lane, insn, false)) {
                    return -1;
                }
                break;
            case 0x27:
                if (!exec_store(s, lane, insn, true)) {
                    return -1;
                }
                break;
            case 0x33:
                exec_op(lane, insn);
                break;
            case 0x37:
                lane->gpr[(insn >> 7) & 0x1f] = insn & 0xfffff000;
                break;
            case 0x43:
                exec_fmadd(lane, insn);
                break;
            case 0x53:
                exec_fp(lane, insn);
                break;
            case 0x63:
                exec_branch(lane, &warp->active_mask, i, insn);
                pc_written = true;
                break;
            case 0x6f:
                exec_jal(lane, insn);
                pc_written = true;
                break;
            case 0x67:
                exec_jalr(lane, insn);
                pc_written = true;
                break;
            case 0x73:
                if (insn == 0x00100073) {
                    warp->active_mask &= ~(1U << i);
                    lane->active = false;
                    pc_written = true;
                } else {
                    uint32_t csr = (insn >> 20) & 0xfff;
                    uint32_t rd = (insn >> 7) & 0x1f;

                    if (csr == CSR_MHARTID) {
                        lane->gpr[rd] = lane->mhartid;
                    }
                }
                break;
            default:
                g_assert_not_reached();
            }
            lane->gpr[0] = 0;
            if (!pc_written) {
                lane->pc += 4;
            }
        }
    }
    slot->issued++;
    cycle_slot_mask(worker, GPGPU_CYCLE_ISSUE, slot, pc, insn,
                    current_mask, worker->sim_cycle,
                    worker->sim_cycle + 1);
    worker->simt_instructions++;
    worker->lane_instructions += __builtin_popcount(current_mask);
    return 1;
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
    worker->vm.fault_replayable = false;
    worker->vm.fault_addr = 0;
    worker->vm.fault_context = 0;
    worker->vm.fault_access = 0;
    worker->vm.error_bits = 0;
    worker->jobs = 0;
    worker->simt_instructions = 0;
    worker->lane_instructions = 0;
    worker->busy_ns = 0;
    worker->rr_cursor = 0;
    worker->last_issued_slot = -1;
    worker->sim_cycle = 0;
    worker->idle_cycles = 0;
    worker->scoreboard_stall_warp_cycles = 0;
    worker->load_issues = 0;
    worker->load_completions = 0;
    worker->warp_switches = 0;
    worker->resident_warps_peak = 0;
    worker->pending_loads_peak = 0;
    worker->fault_wait_warp_cycles = 0;
    memset(worker->slots, 0, sizeof(worker->slots));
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

static unsigned worker_resident_count(const GPGPUWarpWorker *worker)
{
    unsigned count = 0;

    for (unsigned i = 0; i < worker->resident_slots; i++) {
        count += worker->slots[i].occupied;
    }
    return count;
}

static unsigned worker_pending_count(const GPGPUWarpWorker *worker)
{
    unsigned count = 0;

    for (unsigned slot = 0; slot < worker->resident_slots; slot++) {
        for (unsigned load = 0; load < GPGPU_MAX_LOAD_COMPLETIONS; load++) {
            count += worker->slots[slot].loads[load].valid;
        }
    }
    return count;
}

static bool slot_has_pending(const GPGPUWarpSlot *slot)
{
    for (unsigned i = 0; i < GPGPU_MAX_LOAD_COMPLETIONS; i++) {
        if (slot->loads[i].valid) {
            return true;
        }
    }
    return false;
}

static void worker_init_slot(GPGPUWarpWorker *worker, GPGPUWarpSlot *slot,
                             uint32_t linear_warp)
{
    GPGPUWarpScheduler *scheduler = &worker->device->warp_scheduler;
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
    uint64_t generation = slot->slot_generation + 1;

    memset(slot, 0, sizeof(*slot));
    slot->occupied = true;
    slot->fault_group = UINT16_MAX;
    qatomic_set(&slot->run_state, GPGPU_WARP_SLOT_RUNNABLE);
    slot->linear_warp = linear_warp;
    slot->slot_generation = generation;
    gpgpu_core_init_warp(&slot->warp, (uint32_t)dispatch->kernel_addr,
                         thread_id_base, block_id, num_threads,
                         warp_id, block_linear);
    for (unsigned lane = 0; lane < GPGPU_WARP_SIZE; lane++) {
        slot->warp.lanes[lane].gpr[10] = (uint32_t)dispatch->kernel_args;
        slot->warp.lanes[lane].gpr[0] = 0;
    }
    worker->jobs++;
    cycle_slot(worker, GPGPU_CYCLE_RESIDENT, slot,
               (uint32_t)dispatch->kernel_addr, 0,
               worker->sim_cycle, worker->sim_cycle);
}

static void worker_fill_slots(GPGPUWarpWorker *worker)
{
    GPGPUWarpScheduler *scheduler = &worker->device->warp_scheduler;

    for (unsigned i = 0; i < worker->resident_slots; i++) {
        GPGPUWarpSlot *slot = &worker->slots[i];

        if (slot->occupied && !slot->warp.active_mask &&
            !slot_has_pending(slot)) {
            cycle_slot(worker, GPGPU_CYCLE_RETIRE, slot, 0, 0,
                       worker->sim_cycle, worker->sim_cycle);
            slot->occupied = false;
        }
        if (!slot->occupied && worker->next_linear_warp <
                               scheduler->total_warps) {
            worker_init_slot(worker, slot, worker->next_linear_warp);
            worker->next_linear_warp += GPGPU_WARP_POOL_SIZE;
        }
    }
    worker->resident_warps_peak = MAX(worker->resident_warps_peak,
                                      worker_resident_count(worker));
    worker->pending_loads_peak = MAX(worker->pending_loads_peak,
                                     worker_pending_count(worker));
}

static void worker_complete_loads(GPGPUWarpWorker *worker)
{
    GPGPUState *s = worker->device;

    for (unsigned i = 0; i < worker->resident_slots; i++) {
        GPGPUWarpSlot *slot = &worker->slots[i];

        for (unsigned j = 0; j < GPGPU_MAX_LOAD_COMPLETIONS; j++) {
            GPGPULoadCompletion *completion = &slot->loads[j];

            if (!completion->valid || completion->ready_cycle >
                                      worker->sim_cycle) {
                continue;
            }
            if (!qatomic_read(&s->warp_scheduler.cancelled) &&
                completion->dispatch_epoch == worker->dispatch_epoch &&
                completion->reset_generation ==
                    worker->dispatch_reset_generation &&
                completion->reset_generation == s->reset_generation &&
                completion->slot_generation == slot->slot_generation) {
                for (unsigned lane = 0; lane < GPGPU_WARP_SIZE; lane++) {
                    if (!(completion->lane_mask & (1U << lane))) {
                        continue;
                    }
                    if (completion->fpr) {
                        slot->warp.lanes[lane].fpr[completion->rd] =
                            completion->values[lane];
                    } else if (completion->rd) {
                        slot->warp.lanes[lane].gpr[completion->rd] =
                            completion->values[lane];
                    }
                    slot->warp.lanes[lane].gpr[0] = 0;
                }
                if (completion->fpr) {
                    slot->pending_fpr[completion->rd] &=
                        ~completion->lane_mask;
                } else if (completion->rd) {
                    slot->pending_gpr[completion->rd] &=
                        ~completion->lane_mask;
                }
                worker->load_completions++;
                cycle_slot(worker, GPGPU_CYCLE_LOAD_COMPLETE, slot,
                           completion->pc, completion->insn,
                           worker->sim_cycle, worker->sim_cycle);
            }
            memset(completion, 0, sizeof(*completion));
        }
    }
}

static uint64_t worker_next_completion(const GPGPUWarpWorker *worker)
{
    uint64_t ready = UINT64_MAX;

    for (unsigned i = 0; i < worker->resident_slots; i++) {
        for (unsigned j = 0; j < GPGPU_MAX_LOAD_COMPLETIONS; j++) {
            const GPGPULoadCompletion *completion =
                &worker->slots[i].loads[j];

            if (completion->valid) {
                ready = MIN(ready, completion->ready_cycle);
            }
        }
    }
    return ready;
}

static void worker_cancel_slots(GPGPUWarpWorker *worker)
{
    for (unsigned i = 0; i < worker->resident_slots; i++) {
        GPGPUWarpSlot *slot = &worker->slots[i];

        if (slot->occupied && qatomic_read(&slot->run_state) ==
                              GPGPU_WARP_SLOT_WAITING_FAULT) {
            cycle_slot(worker, GPGPU_CYCLE_FAULT_ABORT, slot, 0, 0,
                       worker->sim_cycle, worker->sim_cycle);
        }

        memset(slot->pending_gpr, 0, sizeof(slot->pending_gpr));
        memset(slot->pending_fpr, 0, sizeof(slot->pending_fpr));
        memset(slot->loads, 0, sizeof(slot->loads));
        slot->fault_group = UINT16_MAX;
        qatomic_set(&slot->run_state, GPGPU_WARP_SLOT_RUNNABLE);
        slot->occupied = false;
    }
}

static void worker_clear_fault(GPGPUWarpWorker *worker)
{
    worker->vm.fault_valid = false;
    worker->vm.fault_replayable = false;
    worker->vm.fault_addr = 0;
    worker->vm.fault_context = 0;
    worker->vm.fault_access = 0;
    worker->vm.error_bits = 0;
}

static unsigned worker_waiting_count(const GPGPUWarpWorker *worker)
{
    unsigned count = 0;

    for (unsigned i = 0; i < worker->resident_slots; i++) {
        count += worker->slots[i].occupied &&
                 qatomic_read(&worker->slots[i].run_state) ==
                     GPGPU_WARP_SLOT_WAITING_FAULT;
    }
    return count;
}

static bool worker_fault_waiting_only(const GPGPUWarpWorker *worker)
{
    unsigned resident = worker_resident_count(worker);

    return resident && worker_waiting_count(worker) == resident;
}

/* NVIDIA UVM's public replayable-fault flow records and coalesces faults
 * before replay.  This model keeps that policy boundary, but the key and
 * token are deliberately our own compact ABI rather than a vendor packet. */
static bool scheduler_queue_fault(GPGPUWarpWorker *worker,
                                  GPGPUWarpSlot *slot)
{
    GPGPUState *s = worker->device;
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    uint32_t page = worker->vm.fault_addr & ~GPGPU_VM_PAGE_MASK;
    int free_group = -1;
    int group_index = -1;

    g_mutex_lock(&scheduler->lock);
    if (qatomic_read(&scheduler->cancelled)) {
        g_mutex_unlock(&scheduler->lock);
        return false;
    }
    for (unsigned i = 0; i < GPGPU_MAX_FAULT_GROUPS; i++) {
        GPGPUFaultGroup *group = &scheduler->fault_groups[i];

        if (!group->active) {
            if (free_group < 0) {
                free_group = i;
            }
            continue;
        }
        if (group->dispatch_epoch == worker->dispatch_epoch &&
            group->context_id == worker->vm.fault_context &&
            group->page_va == page && group->access == worker->vm.fault_access) {
            group_index = i;
            break;
        }
    }
    if (group_index < 0) {
        GPGPUFaultGroup *group;

        if (free_group < 0) {
            g_mutex_unlock(&scheduler->lock);
            return false;
        }
        group_index = free_group;
        group = &scheduler->fault_groups[group_index];
        memset(group, 0, sizeof(*group));
        group->active = true;
        group->sequence = ++scheduler->next_fault_sequence;
        group->dispatch_epoch = worker->dispatch_epoch;
        group->context_id = worker->vm.fault_context;
        group->page_va = page;
        group->access = worker->vm.fault_access;
        scheduler->pending_fault_groups++;
    }
    scheduler->fault_groups[group_index].slot_masks[worker->id] |=
        1U << (slot - worker->slots);
    slot->fault_group = group_index;
    qatomic_set(&slot->run_state, GPGPU_WARP_SLOT_WAITING_FAULT);
    cycle_slot(worker, GPGPU_CYCLE_FAULT_WAIT, slot,
               (uint32_t)worker->vm.fault_addr, 0,
               worker->sim_cycle, worker->sim_cycle);
    scheduler->waiting_warps++;
    g_mutex_unlock(&scheduler->lock);

    worker_clear_fault(worker);
    qemu_bh_schedule(s->ring_bh);
    return true;
}

static void worker_trace_waiters(GPGPUWarpWorker *worker,
                                 const GPGPUIssue *issues,
                                 const bool *scoreboard_slots,
                                 const bool *full_slots, uint64_t duration)
{
    if (!worker->device->trace.cycle_enabled) {
        return;
    }
    for (unsigned index = 0; index < worker->resident_slots; index++) {
        GPGPUWarpSlot *slot = &worker->slots[index];
        GPGPUCycleEvent event;
        uint32_t mask;

        if (!scoreboard_slots[index] && !full_slots[index]) {
            continue;
        }
        event = scoreboard_slots[index] ? GPGPU_CYCLE_SCOREBOARD_WAIT
                                        : GPGPU_CYCLE_LOAD_FULL_WAIT;
        mask = issues[index].current_mask;
        cycle_slot(worker, event, slot,
                   mask ? slot->warp.lanes[__builtin_ctz(mask)].pc : 0,
                   issues[index].insn, worker->sim_cycle,
                   worker->sim_cycle + duration);
    }
}

static int worker_run_scheduler(GPGPUWarpWorker *worker)
{
    GPGPUWarpScheduler *scheduler = &worker->device->warp_scheduler;

    worker_fill_slots(worker);
    while (worker_resident_count(worker)) {
        GPGPUIssue issues[GPGPU_MAX_RESIDENT_WARPS];
        int ready_index = -1;
        int fault_index = -1;
        unsigned scoreboard_waiters = 0;
        bool scoreboard_slots[GPGPU_MAX_RESIDENT_WARPS] = { 0 };
        bool full_slots[GPGPU_MAX_RESIDENT_WARPS] = { 0 };
        unsigned waiting;
        bool fatal = false;

        if (qatomic_read(&scheduler->cancelled)) {
            worker_cancel_slots(worker);
            return GPGPU_EXEC_FAILED;
        }
        worker_complete_loads(worker);
        worker_fill_slots(worker);
        if (!worker_resident_count(worker)) {
            break;
        }
        g_mutex_lock(&worker->vm_access_lock);
        for (unsigned offset = 0; offset < worker->resident_slots; offset++) {
            unsigned index = (worker->rr_cursor + offset) %
                             worker->resident_slots;
            GPGPUWarpSlot *slot = &worker->slots[index];
            GPGPUSlotState state;

            if (!slot->occupied ||
                qatomic_read(&slot->run_state) != GPGPU_WARP_SLOT_RUNNABLE) {
                continue;
            }
            if (qatomic_xchg(&slot->trace_resume_pending, false)) {
                cycle_slot(worker, GPGPU_CYCLE_FAULT_RESUME, slot, 0, 0,
                           worker->sim_cycle, worker->sim_cycle);
                slot->trace_retry_pending = true;
            }
            worker_clear_fault(worker);
            state = gpgpu_core_prepare_slot(worker, slot, &issues[index]);
            if (slot->trace_retry_pending &&
                (state == GPGPU_SLOT_READY || state == GPGPU_SLOT_FAULT)) {
                uint32_t retry_mask = issues[index].current_mask;

                cycle_slot(worker, GPGPU_CYCLE_FAULT_RETRY, slot,
                           retry_mask ?
                           slot->warp.lanes[__builtin_ctz(retry_mask)].pc : 0,
                           issues[index].insn,
                           worker->sim_cycle, worker->sim_cycle);
                slot->trace_retry_pending = false;
            }
            if (state == GPGPU_SLOT_FAULT) {
                fault_index = index;
                fatal = !worker->vm.fault_valid ||
                        !worker->vm.fault_replayable;
                break;
            }
            if (state == GPGPU_SLOT_SCOREBOARD) {
                scoreboard_waiters++;
                scoreboard_slots[index] = true;
            } else if (state == GPGPU_SLOT_QUEUE_FULL) {
                full_slots[index] = true;
            } else if (state == GPGPU_SLOT_READY && ready_index < 0) {
                ready_index = index;
            }
        }
        if (fault_index >= 0) {
            g_mutex_unlock(&worker->vm_access_lock);
            if (!fatal && scheduler_queue_fault(
                    worker, &worker->slots[fault_index])) {
                continue;
            }
            worker_cancel_slots(worker);
            return GPGPU_EXEC_FAILED;
        }
        waiting = worker_waiting_count(worker);
        if (ready_index >= 0) {
            int result;

            worker_clear_fault(worker);
            result = gpgpu_core_issue_slot(worker,
                                           &worker->slots[ready_index],
                                           &issues[ready_index]);
            if (result < 0) {
                bool replayable = worker->vm.fault_valid &&
                                  worker->vm.fault_replayable;

                g_mutex_unlock(&worker->vm_access_lock);
                if (replayable && scheduler_queue_fault(
                        worker, &worker->slots[ready_index])) {
                    continue;
                }
                worker_cancel_slots(worker);
                return GPGPU_EXEC_FAILED;
            }
            worker_trace_waiters(worker, issues, scoreboard_slots,
                                 full_slots, 1);
            g_mutex_unlock(&worker->vm_access_lock);
            if (worker->last_issued_slot >= 0 &&
                worker->last_issued_slot != ready_index) {
                worker->warp_switches++;
            }
            worker->last_issued_slot = ready_index;
            worker->rr_cursor = (ready_index + 1) % worker->resident_slots;
            worker->scoreboard_stall_warp_cycles += scoreboard_waiters;
            worker->fault_wait_warp_cycles += waiting;
            worker->sim_cycle++;
            worker->pending_loads_peak = MAX(worker->pending_loads_peak,
                                             worker_pending_count(worker));
        } else {
            uint64_t ready = worker_next_completion(worker);
            uint64_t delta;

            g_mutex_unlock(&worker->vm_access_lock);
            if (ready == UINT64_MAX) {
                if (waiting) {
                    return GPGPU_EXEC_WAITING;
                }
                qemu_log_mask(LOG_GUEST_ERROR,
                              "gpgpu: managed hang reason=no-ready "
                              "worker=%u resident=%u waiting=%u "
                              "scoreboard=%u pending=%u rr=%u\n",
                              worker->id, worker_resident_count(worker),
                              waiting, scoreboard_waiters,
                              worker_pending_count(worker), worker->rr_cursor);
                worker->vm.error_bits |= GPGPU_ERR_ENGINE_HANG;
                worker_cancel_slots(worker);
                return GPGPU_EXEC_FAILED;
            }
            delta = MAX(ready, worker->sim_cycle + 1) - worker->sim_cycle;
            worker_trace_waiters(worker, issues, scoreboard_slots,
                                 full_slots, delta);
            worker->idle_cycles += delta;
            cycle_slot(worker, GPGPU_CYCLE_IDLE, NULL, 0, 0,
                       worker->sim_cycle, worker->sim_cycle + delta);
            worker->scoreboard_stall_warp_cycles +=
                (uint64_t)scoreboard_waiters * delta;
            worker->fault_wait_warp_cycles += (uint64_t)waiting * delta;
            worker->sim_cycle += delta;
        }
    }
    return GPGPU_EXEC_DONE;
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
        cycle_slot(worker, GPGPU_CYCLE_WORKER_BEGIN, NULL, 0, 0,
                   worker->sim_cycle, worker->sim_cycle);
        for (;;) {
            int running = qatomic_fetch_inc(&scheduler->running_workers) + 1;
            int64_t started_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            int result;

            scheduler_update_parallelism(scheduler, running);
            result = worker_run_scheduler(worker);
            worker->busy_ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - started_ns;
            qatomic_fetch_dec(&scheduler->running_workers);
            if (result == GPGPU_EXEC_WAITING) {
                g_mutex_lock(&scheduler->lock);
                while (scheduler->active &&
                       !qatomic_read(&scheduler->cancelled) &&
                       worker_fault_waiting_only(worker)) {
                    g_cond_wait(&scheduler->work_cond, &scheduler->lock);
                }
                g_mutex_unlock(&scheduler->lock);
                continue;
            }
            if (result < 0 && !qatomic_read(&scheduler->cancelled)) {
                g_mutex_lock(&scheduler->lock);
                if (scheduler->result >= 0) {
                    scheduler->result = GPGPU_EXEC_FAILED;
                    scheduler->fatal_valid = worker->vm.fault_valid;
                    scheduler->fatal_addr = worker->vm.fault_addr;
                    scheduler->fatal_context = worker->vm.fault_context;
                    scheduler->fatal_access = worker->vm.fault_access;
                    scheduler->error_bits = worker->vm.error_bits;
                }
                qatomic_set(&scheduler->cancelled, 1);
                g_cond_broadcast(&scheduler->work_cond);
                g_mutex_unlock(&scheduler->lock);
            }
            break;
        }
        gpgpu_vm_worker_leave();
        cycle_slot(worker, GPGPU_CYCLE_WORKER_END, NULL, 0, 0,
                   worker->sim_cycle, worker->sim_cycle);

        g_mutex_lock(&scheduler->lock);
        if (--scheduler->pending_workers == 0) {
            scheduler->active = false;
            if (scheduler->result >= 0) {
                scheduler->result = qatomic_read(&scheduler->cancelled)
                                  ? GPGPU_EXEC_FAILED : GPGPU_EXEC_DONE;
            }
            scheduler->waiting_warps = 0;
            scheduler->pending_fault_groups = 0;
            memset(scheduler->fault_groups, 0,
                   sizeof(scheduler->fault_groups));
            g_cond_broadcast(&scheduler->done_cond);
        }
        g_mutex_unlock(&scheduler->lock);
        qemu_bh_schedule(s->ring_bh);
    }
    return NULL;
}

void gpgpu_core_pool_init(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    g_mutex_init(&scheduler->lock);
    g_cond_init(&scheduler->start_cond);
    g_cond_init(&scheduler->done_cond);
    g_cond_init(&scheduler->work_cond);
    scheduler->initialized = true;
    for (unsigned i = 0; i < GPGPU_WARP_POOL_SIZE; i++) {
        GPGPUWarpWorker *worker = &scheduler->workers[i];
        g_autofree char *name = g_strdup_printf("gpgpu-warp-%u", i);

        worker->device = s;
        worker->id = i;
        g_mutex_init(&worker->vm_access_lock);
        worker->thread = g_thread_new(name, gpgpu_warp_worker_thread, worker);
    }
}

void gpgpu_core_pool_reset(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    bool needs_terminal;

    if (!scheduler->initialized) {
        return;
    }
    g_mutex_lock(&scheduler->lock);
    needs_terminal = scheduler->dispatch_started_ns && !scheduler->accounted;
    qatomic_set(&scheduler->cancelled, 1);
    g_cond_broadcast(&scheduler->work_cond);
    while (scheduler->active) {
        g_cond_wait(&scheduler->done_cond, &scheduler->lock);
    }
    if (needs_terminal) {
        uint64_t final_cycle = 0;

        for (unsigned i = 0; i < scheduler->active_workers; i++) {
            final_cycle = MAX(final_cycle, scheduler->workers[i].sim_cycle);
        }
        gpgpu_trace_cycle_emit(s, GPGPU_CYCLE_WORKERS,
            GPGPU_CYCLE_KERNEL_CANCEL, 0, 0, 0, 0, 0, 0,
            final_cycle, final_cycle);
    }
    for (unsigned i = 0; i < GPGPU_WARP_POOL_SIZE; i++) {
        worker_cancel_slots(&scheduler->workers[i]);
        memset(scheduler->workers[i].vm.tlb, 0,
               sizeof(scheduler->workers[i].vm.tlb));
        scheduler->workers[i].vm.tlb_clock = 0;
    }
    scheduler->accounted = false;
    scheduler->dispatch_started_ns = 0;
    scheduler->waiting_warps = 0;
    scheduler->pending_fault_groups = 0;
    memset(scheduler->fault_groups, 0, sizeof(scheduler->fault_groups));
    g_mutex_unlock(&scheduler->lock);
}

void gpgpu_core_cancel_kernel(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;

    if (!scheduler->initialized) {
        return;
    }
    g_mutex_lock(&scheduler->lock);
    qatomic_set(&scheduler->cancelled, 1);
    g_cond_broadcast(&scheduler->work_cond);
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
        g_mutex_clear(&scheduler->workers[i].vm_access_lock);
    }
    g_cond_clear(&scheduler->work_cond);
    g_cond_clear(&scheduler->done_cond);
    g_cond_clear(&scheduler->start_cond);
    g_mutex_clear(&scheduler->lock);
    scheduler->initialized = false;
}

int gpgpu_core_start_kernel(GPGPUState *s)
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
    if (scheduler->active || scheduler->pending_workers) {
        g_mutex_unlock(&scheduler->lock);
        return GPGPU_EXEC_FAILED;
    }
    scheduler->dispatch = s->kernel;
    scheduler->block_threads = block_threads;
    scheduler->warps_per_block =
        (block_threads + GPGPU_WARP_SIZE - 1) / GPGPU_WARP_SIZE;
    scheduler->total_warps = grid_blocks * scheduler->warps_per_block;
    scheduler->active_workers = s->warp_workers;
    scheduler->pending_workers = s->warp_workers;
    scheduler->dispatch_reset_generation = s->reset_generation;
    scheduler->result = GPGPU_EXEC_RUNNING;
    scheduler->error_bits = 0;
    scheduler->fatal_valid = false;
    scheduler->waiting_warps = 0;
    scheduler->pending_fault_groups = 0;
    scheduler->accounted = false;
    memset(scheduler->fault_groups, 0, sizeof(scheduler->fault_groups));
    qatomic_set(&scheduler->cancelled, 0);
    qatomic_set(&scheduler->running_workers, 0);
    qatomic_set(&scheduler->max_running_workers, 0);
    scheduler->epoch++;
    gpgpu_trace_cycle_bind(s, GPGPU_CYCLE_WORKERS, scheduler->epoch);
    gpgpu_trace_cycle_emit(s, GPGPU_CYCLE_WORKERS,
        GPGPU_CYCLE_KERNEL_BEGIN, 0, 0, 0, 0, 0, 0, 0, 0);
    for (unsigned i = 0; i < s->warp_workers; i++) {
        GPGPUWarpWorker *worker = &scheduler->workers[i];

        worker_vm_begin_batch(worker);
        worker->resident_slots = s->resident_warps_per_sm;
        worker->next_linear_warp = i;
        worker->dispatch_epoch = scheduler->epoch;
        worker->dispatch_reset_generation = s->reset_generation;
        gpgpu_trace_cycle_bind(s, i, scheduler->epoch);
    }
    scheduler->active = true;
    scheduler->dispatch_started_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    g_cond_broadcast(&scheduler->start_cond);
    g_mutex_unlock(&scheduler->lock);
    return GPGPU_EXEC_RUNNING;
}

static void scheduler_account_dispatch(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    uint64_t dispatch_cycles = 0;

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
        dispatch_cycles = MAX(dispatch_cycles, worker->sim_cycle);
        s->perf.sm_cycles_sum += worker->sim_cycle;
        s->perf.idle_cycles_sum += worker->idle_cycles;
        s->perf.scoreboard_stall_warp_cycles +=
            worker->scoreboard_stall_warp_cycles;
        s->perf.load_issues += worker->load_issues;
        s->perf.load_completions += worker->load_completions;
        s->perf.warp_switches += worker->warp_switches;
        s->perf.resident_warps_peak = MAX(s->perf.resident_warps_peak,
                                          worker->resident_warps_peak);
        s->perf.pending_loads_peak = MAX(s->perf.pending_loads_peak,
                                         worker->pending_loads_peak);
        s->perf.fault_wait_warp_cycles += worker->fault_wait_warp_cycles;
    }
    s->perf.dispatch_sim_cycles += dispatch_cycles;
    if (scheduler->result < 0) {
        s->error_status |= scheduler->error_bits;
        if (scheduler->fatal_valid) {
            s->vm_fault_addr = scheduler->fatal_addr;
            s->vm_fault_context = scheduler->fatal_context;
            s->vm_fault_access = scheduler->fatal_access;
        }
    }
}

int gpgpu_core_poll_kernel(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    int result;

    g_mutex_lock(&scheduler->lock);
    if (scheduler->active) {
        result = scheduler->pending_fault_groups
               ? GPGPU_EXEC_WAITING : GPGPU_EXEC_RUNNING;
        g_mutex_unlock(&scheduler->lock);
        return result;
    }
    result = scheduler->result;
    if (!scheduler->accounted && scheduler->dispatch_started_ns) {
        uint64_t final_cycle = 0;

        for (unsigned i = 0; i < s->warp_workers; i++) {
            final_cycle = MAX(final_cycle, scheduler->workers[i].sim_cycle);
        }
        gpgpu_trace_cycle_emit(s, GPGPU_CYCLE_WORKERS,
            result < 0 ? GPGPU_CYCLE_KERNEL_CANCEL :
                         GPGPU_CYCLE_KERNEL_END,
            0, 0, 0, 0, 0, 0, final_cycle, final_cycle);
        scheduler_account_dispatch(s);
        scheduler->accounted = true;
    }
    g_mutex_unlock(&scheduler->lock);
    return result;
}

bool gpgpu_core_next_fault(GPGPUState *s, uint16_t *index,
                           uint32_t *context, uint32_t *va,
                           uint32_t *access)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    uint64_t first = UINT64_MAX;
    int selected = -1;

    g_mutex_lock(&scheduler->lock);
    for (unsigned i = 0; i < GPGPU_MAX_FAULT_GROUPS; i++) {
        GPGPUFaultGroup *group = &scheduler->fault_groups[i];

        if (group->active && !group->published && group->sequence < first) {
            first = group->sequence;
            selected = i;
        }
    }
    if (selected >= 0) {
        GPGPUFaultGroup *group = &scheduler->fault_groups[selected];

        group->published = true;
        *index = selected;
        *context = group->context_id;
        *va = group->page_va;
        *access = group->access;
    }
    g_mutex_unlock(&scheduler->lock);
    return selected >= 0;
}

bool gpgpu_core_resolve_fault(GPGPUState *s, uint16_t index)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    GPGPUFaultGroup *group;

    if (index >= GPGPU_MAX_FAULT_GROUPS) {
        return false;
    }
    g_mutex_lock(&scheduler->lock);
    group = &scheduler->fault_groups[index];
    if (!scheduler->active || !group->active || !group->published ||
        group->dispatch_epoch != scheduler->epoch) {
        g_mutex_unlock(&scheduler->lock);
        return false;
    }
    for (unsigned worker = 0; worker < scheduler->active_workers; worker++) {
        uint32_t slots = group->slot_masks[worker];

        while (slots) {
            unsigned slot_index = __builtin_ctz(slots);
            GPGPUWarpSlot *slot = &scheduler->workers[worker].slots[slot_index];

            if (slot->occupied && slot->fault_group == index &&
                qatomic_read(&slot->run_state) ==
                    GPGPU_WARP_SLOT_WAITING_FAULT) {
                slot->fault_group = UINT16_MAX;
                qatomic_set(&slot->run_state, GPGPU_WARP_SLOT_RUNNABLE);
                qatomic_set(&slot->trace_resume_pending, true);
                scheduler->waiting_warps--;
            }
            slots &= slots - 1;
        }
    }
    memset(group, 0, sizeof(*group));
    scheduler->pending_fault_groups--;
    g_cond_broadcast(&scheduler->work_cond);
    g_mutex_unlock(&scheduler->lock);
    return true;
}

uint32_t gpgpu_core_waiting_warps(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    uint32_t value;

    g_mutex_lock(&scheduler->lock);
    value = scheduler->waiting_warps;
    g_mutex_unlock(&scheduler->lock);
    return value;
}

uint32_t gpgpu_core_pending_fault_groups(GPGPUState *s)
{
    GPGPUWarpScheduler *scheduler = &s->warp_scheduler;
    uint32_t value;

    g_mutex_lock(&scheduler->lock);
    value = scheduler->pending_fault_groups;
    g_mutex_unlock(&scheduler->lock);
    return value;
}

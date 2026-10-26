#include "qemu/osdep.h"
#if TU_STAGE >= 9
#include "qemu/atomic.h"
#endif
#include "tu_simt.h"
#if TU_STAGE >= 6
#include "tu_cta.h"
#include "tu_device_abi.h"
#endif
#if TU_STAGE >= 7
#include "tu_scoreboard.h"
#endif
#if TU_STAGE >= 8
#include "tu_fp.h"
#endif

#define TU_LANES 32U
#define TU_REGS 32U
#define TU_MAX_INSTRUCTIONS 128U
#define TU_MAX_ISSUES_U05 4096U
#define TU_CSR_MHARTID 0xf14U
#define TU_WARPS (TU_STAGE >= 6 ? 4U : 1U)

typedef struct TuWarp {
    uint32_t regs[TU_LANES][TU_REGS];
#if TU_STAGE >= 8
    uint32_t fp_regs[TU_LANES][TU_REGS];
#endif
    uint32_t pc[TU_LANES];
    uint32_t live_mask;
#if TU_HAS_UNIT_22
    bool waiting_fault;
    TuVmFault parked_fault;
#endif
#if TU_STAGE >= 7
    TuPendingLoad pending;
#endif
} TuWarp;

#if TU_HAS_UNIT_22
static bool tu_warp_park_fault(TuVmRun *vm, TuWarp *warp)
{
    if (!vm || !vm->fault || !vm->fault->valid ||
        vm->fault->reason != TU_VM_REASON_MANAGED ||
        (vm->fault->access != TU_VM_ACCESS_R &&
         vm->fault->access != TU_VM_ACCESS_W) || !vm->wait_fault)
        return false;
    warp->parked_fault = *vm->fault;
    warp->waiting_fault = true;
    *vm->fault = (TuVmFault){0};
    return true;
}
#endif

#if TU_HAS_LOCKED_VRAM
#define TU_MEMORY_ARG , memory
#else
#define TU_MEMORY_ARG
#endif

static uint32_t tu_read_word(const uint8_t *vram, uint32_t at
#if TU_HAS_LOCKED_VRAM
                             , TuMemory *memory
#endif
                             )
{
#if TU_HAS_LOCKED_VRAM
    uint32_t word = 0;

    (void)vram;
    tu_memory_load32(memory, at, &word);
    return word;
#else
    return (uint32_t)vram[at] | ((uint32_t)vram[at + 1U] << 8) |
           ((uint32_t)vram[at + 2U] << 16) |
           ((uint32_t)vram[at + 3U] << 24);
#endif
}

static void tu_write_word(uint8_t *vram, uint32_t at, uint32_t word
#if TU_HAS_LOCKED_VRAM
                          , TuMemory *memory
#endif
                          )
{
#if TU_HAS_LOCKED_VRAM
    (void)vram;
    tu_memory_store32(memory, at, word);
#else
    vram[at] = (uint8_t)word;
    vram[at + 1U] = (uint8_t)(word >> 8);
    vram[at + 2U] = (uint8_t)(word >> 16);
    vram[at + 3U] = (uint8_t)(word >> 24);
#endif
}

static uint32_t tu_sext(uint32_t value, uint32_t bits)
{
    uint32_t sign = 1U << (bits - 1U);

    return (value ^ sign) - sign;
}

static bool tu_word_in_vram(uint64_t vram_size, uint32_t at)
{
    return !(at & 3U) && at <= vram_size && 4U <= vram_size - at;
}

#if TU_STAGE >= 14
static bool tu_word_address(const TuVmRun *vm, uint32_t virtual_address,
                            uint32_t access, bool observe,
                            uint32_t *physical_address)
{
    uint64_t physical;

    if (virtual_address & 3U) {
        if (observe && vm->snapshot->translated && vm->fault &&
            !vm->fault->valid) {
            vm->fault->valid = true;
            vm->fault->va = virtual_address;
            vm->fault->context = vm->snapshot->context;
            vm->fault->access = access;
            vm->fault->reason = TU_VM_REASON_RANGE;
        }
        return false;
    }
    if (!tu_vm_translate(vm, virtual_address, 4U, access, observe,
                         &physical))
        return false;
    *physical_address = (uint32_t)physical;
    return true;
}
#endif

#if TU_STAGE >= 7
static void tu_issue_group(const TuWarp *warp, uint32_t ready,
                           uint32_t *pc, uint32_t *mask)
{
    *pc = UINT32_MAX;
    *mask = 0;
    for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
        if ((ready & (1U << lane)) && warp->pc[lane] < *pc)
            *pc = warp->pc[lane];
    }
    for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
        if ((ready & (1U << lane)) && warp->pc[lane] == *pc)
            *mask |= 1U << lane;
    }
}

static TuInstructionUse tu_instruction_use(uint32_t ins)
{
    uint32_t opcode = ins & 0x7fU;
    uint32_t funct3 = (ins >> 12) & 7U;
    TuInstructionUse use = {
        .rs1 = (ins >> 15) & 31U,
        .rs2 = (ins >> 20) & 31U,
        .rd = (ins >> 7) & 31U,
    };

    if (ins == 0x00100073U) {
        use.drains_load = true;
        return use;
    }
    switch (opcode) {
    case 0x03U: /* LW */
        use.reads_rs1 = true;
        use.writes_rd = true;
        use.starts_load = true;
        break;
    case 0x23U: /* SW */
    case 0x63U: /* branch */
        use.reads_rs1 = true;
        use.reads_rs2 = true;
        break;
    case 0x13U: /* immediate integer operation */
        use.reads_rs1 = true;
        use.writes_rd = true;
        break;
    case 0x33U: /* register integer operation */
        use.reads_rs1 = true;
        use.reads_rs2 = true;
        use.writes_rd = true;
        break;
    case 0x2bU:
        if (funct3 == TU_GPU_FUNCT3_BARRIER) {
            use.drains_load = true;
        } else if (funct3 == TU_GPU_FUNCT3_LDS_W) {
            use.reads_rs1 = true;
            use.writes_rd = true;
        } else if (funct3 == TU_GPU_FUNCT3_STS_W) {
            use.reads_rs1 = true;
            use.reads_rs2 = true;
        }
        break;
    case 0x6fU: /* JAL */
    case 0x73U: /* CSRRS */
        use.writes_rd = true;
        break;
#if TU_STAGE >= 8
    case 0x07U: /* FLW reads an integer address, writes only an FP register. */
    case 0x27U: /* FSW reads an integer address and an FP register. */
        use.reads_rs1 = true;
        break;
    case 0x53U: /* Only the two bitwise moves touch integer registers. */
        if ((ins >> 25) == 0x78U)
            use.reads_rs1 = true;
        else if ((ins >> 25) == 0x70U ||
                 (TU_STAGE >= 24 && (ins >> 25) == 0x50U))
            use.writes_rd = true;
        break;
#endif
    }
    return use;
}
#endif

/* Issue the minimum active PC group once, with private registers per lane.
 * Earlier instructions may have committed; a recoverable faulting memory
 * instruction preflights every active lane before any lane side effect. */
bool tu_simt_execute(uint8_t *vram, uint64_t vram_size,
                     const GPGPUCommand *command, TuSimtStats *stats
#if TU_STAGE >= 9
                     , uint32_t cta_id, const uint32_t *work_generation,
                     uint32_t expected_generation, bool *cancelled_inside
#endif
#if TU_STAGE >= 14
                     , TuVmRun *vm
#endif
#if TU_STAGE >= 22
                     , TuCycleCapture *cycle, uint32_t worker_id
#endif
                     )
{
    TuWarp warps[TU_WARPS] = {0};
#if TU_STAGE >= 6
    TuCta cta;
#endif
    bool split_seen[TU_WARPS] = {false};
    uint32_t budget = TU_STAGE >= 5 ? TU_MAX_ISSUES_U05 : TU_MAX_INSTRUCTIONS;
    uint32_t warp_count, next_warp = 0;
#if TU_STAGE >= 22
    uint32_t pending_pc[TU_WARPS] = {0};
    uint32_t pending_insn[TU_WARPS] = {0};
#endif
#if TU_HAS_LOCKED_VRAM
    TuMemory *memory = vm ? vm->memory : NULL;
#endif

#if TU_STAGE >= 9
    if (!work_generation || !cancelled_inside)
        return false;
    *cancelled_inside = false;
#endif

    if (!vram || !command || !stats ||
        command->version != GPGPU_CMD_VERSION ||
        command->opcode != GPGPU_CMD_DISPATCH ||
#if TU_STAGE >= 14
        !vm || !vm->snapshot ||
        (command->flags && !(command->flags & GPGPU_CMD_FLAG_VM)) ||
        (command->flags & ~(GPGPU_CMD_FLAG_VM | 0xffU)) ||
        (!!(command->flags & GPGPU_CMD_FLAG_VM) !=
         vm->snapshot->translated) ||
        (vm->snapshot->translated &&
         (command->flags & 0xffU) != vm->snapshot->context) ||
#else
        command->flags ||
#endif
#if TU_STAGE >= 9
        command->grid_dim[0] < 1U || command->grid_dim[0] > 16U ||
        cta_id >= command->grid_dim[0] ||
#else
        command->grid_dim[0] != 1U ||
#endif
        command->grid_dim[1] != 1U ||
        command->grid_dim[2] != 1U ||
        command->block_dim[1] != 1U || command->block_dim[2] != 1U ||
        command->kernel_addr > UINT32_MAX ||
        command->kernel_args > UINT32_MAX ||
        (command->kernel_addr & 3U) || (command->kernel_args & 3U))
        return false;
#if TU_STAGE >= 6
    if (command->block_dim[0] < TU_LANES ||
        command->block_dim[0] > TU_LANES * TU_WARPS ||
        (command->block_dim[0] % TU_LANES) ||
        command->shared_mem_size > TU_CTA_SHARED_BYTES)
        return false;
    warp_count = command->block_dim[0] / TU_LANES;
    tu_cta_init(&cta, command->shared_mem_size, warp_count);
#else
    if (command->block_dim[0] != TU_LANES || command->shared_mem_size)
        return false;
    warp_count = 1;
#endif
    for (uint32_t warp = 0; warp < warp_count; ++warp) {
        warps[warp].live_mask = UINT32_MAX;
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            warps[warp].pc[lane] = (uint32_t)command->kernel_addr;
            warps[warp].regs[lane][10] = (uint32_t)command->kernel_args;
        }
    }

    for (uint32_t step = 0; step < budget; ) {
        uint32_t ins, opcode, rd, rs1, rs2, funct3, funct7, next_pc;
        uint32_t pc = UINT32_MAX, issue_mask = 0;
        uint32_t imm = 0;
        uint32_t selected = warp_count, ready_mask = 0;
        TuWarp *warp;
#if TU_HAS_UNIT_22
        uint32_t memory_at[TU_LANES] = {0};
        uint32_t memory_value[TU_LANES] = {0};
#endif
#if TU_STAGE >= 9
        /* Reset changes this generation without taking the BQL. A worker
         * only reports a real abort after it entered the issue loop. */
        if (qatomic_read(work_generation) != expected_generation) {
            *cancelled_inside = step != 0U;
            return false;
        }
#endif
#if TU_STAGE >= 7
        bool blocked_dependency[TU_WARPS] = {false};
        uint32_t next_ready_cycle = UINT32_MAX;

        /* Retire every response due at this model cycle before testing GPR
         * readiness. A response to x0 still counts but never changes x0. */
        for (uint32_t peer = 0; peer < warp_count; ++peer) {
#if TU_STAGE >= 22
            if (warps[peer].pending.valid &&
                warps[peer].pending.ready_cycle <= stats->model_cycles)
                tu_cycle_emit(cycle, TU_CYCLE_LOAD_COMPLETE, worker_id,
                              peer, pending_pc[peer], pending_insn[peer],
                              warps[peer].pending.mask,
                              stats->model_cycles, stats->model_cycles);
#endif
            tu_scoreboard_complete(&warps[peer].pending, warps[peer].regs,
                                   stats->model_cycles,
                                   &stats->load_completions);
            if (warps[peer].pending.valid &&
                warps[peer].pending.ready_cycle < next_ready_cycle)
                next_ready_cycle = warps[peer].pending.ready_cycle;
        }
#endif

        for (uint32_t attempt = 0; attempt < warp_count; ++attempt) {
            uint32_t candidate = (next_warp + attempt) % warp_count;
            uint32_t ready = warps[candidate].live_mask;
#if TU_HAS_UNIT_22
            if (warps[candidate].waiting_fault)
                continue;
#endif
#if TU_STAGE >= 6
            ready &= ~cta.arrived[candidate];
#endif
            if (!ready)
                continue;
#if TU_STAGE >= 7
            uint32_t candidate_pc, candidate_mask;
            TuScoreboardBlock block = TU_SCOREBOARD_READY;
#if TU_STAGE >= 22
            uint32_t candidate_ins = 0;
#endif

            tu_issue_group(&warps[candidate], ready,
                           &candidate_pc, &candidate_mask);
            uint32_t candidate_physical;
#if TU_STAGE >= 14
            bool candidate_valid = tu_word_address(vm, candidate_pc,
                TU_VM_ACCESS_X, false, &candidate_physical);
#else
            bool candidate_valid = tu_word_in_vram(vram_size, candidate_pc);

            candidate_physical = candidate_pc;
#endif
            if (candidate_valid) {
#if TU_STAGE >= 22
                candidate_ins = tu_read_word(vram, candidate_physical
                                              TU_MEMORY_ARG);
#else
                uint32_t candidate_ins =
                    tu_read_word(vram, candidate_physical TU_MEMORY_ARG);
#endif
                TuInstructionUse use = tu_instruction_use(candidate_ins);

                block = tu_scoreboard_block(&warps[candidate].pending,
                                            candidate_mask, &use);
            }
            if (block == TU_SCOREBOARD_DEPENDENCY) {
                blocked_dependency[candidate] = true;
                ++stats->scoreboard_waits;
            }
#if TU_STAGE >= 22
            if (block == TU_SCOREBOARD_DEPENDENCY ||
                block == TU_SCOREBOARD_CAPACITY)
                tu_cycle_emit(cycle, block == TU_SCOREBOARD_DEPENDENCY ?
                              TU_CYCLE_SCOREBOARD_WAIT :
                              TU_CYCLE_LOAD_FULL_WAIT, worker_id,
                              candidate, candidate_pc, candidate_ins,
                              candidate_mask, stats->model_cycles,
                              stats->model_cycles + 1U);
#endif
            if (block == TU_SCOREBOARD_READY && selected == warp_count) {
                selected = candidate;
                ready_mask = ready;
            }
#else
            {
                selected = candidate;
                ready_mask = ready;
                break;
            }
#endif
        }
        if (selected == warp_count) {
#if TU_STAGE >= 7
            if (next_ready_cycle != UINT32_MAX) {
#if TU_STAGE >= 22
                tu_cycle_emit(cycle, TU_CYCLE_IDLE, worker_id, 0,
                              0, 0, 0, stats->model_cycles,
                              next_ready_cycle);
#endif
                stats->model_cycles = next_ready_cycle;
                continue;
            }
#endif
#if TU_HAS_UNIT_22
            for (uint32_t peer = 0; peer < warp_count; ++peer) {
                TuVmFault parked;

                if (!warps[peer].waiting_fault)
                    continue;
                parked = warps[peer].parked_fault;
                if (!vm->wait_fault(vm->wait_opaque, &parked))
                    return false;
                for (uint32_t retry = 0; retry < warp_count; ++retry)
                    if (warps[retry].waiting_fault &&
                        warps[retry].parked_fault.context == parked.context &&
                        (warps[retry].parked_fault.va >> TU_VM_PAGE_SHIFT) ==
                            (parked.va >> TU_VM_PAGE_SHIFT))
                        warps[retry].waiting_fault = false;
                goto issue_done;
            }
#endif
            for (uint32_t peer = 0; peer < warp_count; ++peer) {
                if (warps[peer].live_mask)
                    return false;
            }
#if TU_STAGE >= 6
            if (tu_cta_has_waiters(&cta))
                return false;
#endif
            return true;
        }
        warp = &warps[selected];
        next_warp = (selected + 1U) % warp_count;
#if TU_STAGE >= 7
        for (uint32_t peer = 0; peer < warp_count; ++peer) {
            if (peer != selected && blocked_dependency[peer]) {
                ++stats->other_warp_progress;
                break;
            }
        }
        ++stats->model_cycles;
#endif
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            if ((ready_mask & (1U << lane)) && warp->pc[lane] < pc)
                pc = warp->pc[lane];
        }
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            if ((ready_mask & (1U << lane)) && warp->pc[lane] == pc)
                issue_mask |= 1U << lane;
        }
        uint32_t physical_pc;
#if TU_STAGE >= 14
        if (!tu_word_address(vm, pc, TU_VM_ACCESS_X, true, &physical_pc)) {
#if TU_HAS_UNIT_22
            if (tu_warp_park_fault(vm, warp))
                continue;
#endif
            return false;
        }
#else
        if (!tu_word_in_vram(vram_size, pc))
            return false;
        physical_pc = pc;
#endif
        ++step;
        stats->issues++;
        if (split_seen[selected] && issue_mask == UINT32_MAX)
            stats->full_mask_after_split++;
        ins = tu_read_word(vram, physical_pc TU_MEMORY_ARG);
#if TU_STAGE >= 22
        tu_cycle_emit(cycle, TU_CYCLE_ISSUE, worker_id, selected, pc,
                      ins, issue_mask, stats->model_cycles,
                      stats->model_cycles);
#endif
        opcode = ins & 0x7fU;
        rd = (ins >> 7) & 31U;
        funct3 = (ins >> 12) & 7U;
        rs1 = (ins >> 15) & 31U;
        rs2 = (ins >> 20) & 31U;
        funct7 = ins >> 25;
        next_pc = pc + 4U;

        if (ins == 0x00100073U) {
            warp->live_mask &= ~issue_mask;
            continue;
        }
        switch (opcode) {
        case 0x03U: /* LW */
        case 0x23U: /* SW */
            if (funct3 != 2U)
                return false;
            imm = opcode == 0x03U ? tu_sext(ins >> 20, 12U) :
                tu_sext(((ins >> 25) << 5) | ((ins >> 7) & 31U), 12U);
            break;
#if TU_STAGE >= 8
        case 0x07U: /* FLW */
        case 0x27U: /* FSW */
            if (funct3 != 2U)
                return false;
            imm = opcode == 0x07U ? tu_sext(ins >> 20, 12U) :
                tu_sext(((ins >> 25) << 5) | ((ins >> 7) & 31U), 12U);
            break;
        case 0x53U: /* RNE FP arithmetic and raw FP/GPR moves. */
            if ((funct3 != 0U &&
                 !(TU_STAGE >= 24 && funct7 == 0x50U && funct3 == 1U)) ||
                (funct7 != 0x00U && funct7 != 0x04U &&
                 funct7 != 0x08U && funct7 != 0x70U &&
                 funct7 != 0x78U &&
                 !(TU_STAGE >= 23 &&
                   (funct7 == 0x0cU || funct7 == 0x2cU)) &&
                 !(TU_STAGE >= 24 &&
                   (funct7 == 0x50U || funct7 == 0x7cU))) ||
                ((funct7 == 0x70U || funct7 == 0x78U ||
                  funct7 == 0x2cU || funct7 == 0x7cU) && rs2 != 0U))
                return false;
            break;
#endif
        case 0x13U: /* ADDI, XORI, ANDI, SLLI, SRLI */
            if (funct3 != 0U && funct3 != 4U && funct3 != 7U &&
                funct3 != 1U && funct3 != 5U)
                return false;
            if ((funct3 == 1U || funct3 == 5U) && funct7 != 0U)
                return false;
            imm = tu_sext(ins >> 20, 12U);
            break;
        case 0x33U: /* ADD or SUB */
            if (funct3 != 0U || (funct7 != 0U && funct7 != 0x20U))
                return false;
            break;
        case 0x2bU: /* U08 CTA-local custom-1 subset. */
#if TU_STAGE >= 6
            if (funct3 == TU_GPU_FUNCT3_BARRIER) {
                if (ins != TU_GPU_OPCODE_CUSTOM1)
                    return false;
            } else if (funct3 == TU_GPU_FUNCT3_LDS_W) {
                imm = tu_sext(ins >> 20, 12U);
            } else if (funct3 == TU_GPU_FUNCT3_STS_W) {
                imm = tu_sext(((ins >> 25) << 5) |
                              ((ins >> 7) & 31U), 12U);
            } else {
                return false;
            }
            break;
#else
            return false;
#endif
        case 0x63U: /* U07 conditional branch. */
            if (TU_STAGE < 5 || (funct3 != 0U && funct3 != 1U &&
                                  funct3 != 4U && funct3 != 5U &&
                                  funct3 != 6U && funct3 != 7U))
                return false;
            imm = tu_sext(((ins >> 31) << 12) |
                          (((ins >> 7) & 1U) << 11) |
                          (((ins >> 25) & 0x3fU) << 5) |
                          (((ins >> 8) & 0xfU) << 1), 13U);
            break;
        case 0x6fU: { /* JAL writes each participating lane's link register. */
            uint32_t raw = ((ins >> 31) << 20) |
                (((ins >> 12) & 0xffU) << 12) |
                (((ins >> 20) & 1U) << 11) |
                (((ins >> 21) & 0x3ffU) << 1);

            next_pc = pc + tu_sext(raw, 21U);
            if (next_pc & 3U)
                return false;
            break;
        }
        case 0x73U: /* CSRRS rd,mhartid,x0 only. */
            if (funct3 != 2U || rs1 != 0U ||
                (ins >> 20) != TU_CSR_MHARTID)
                return false;
            break;
        default:
            return false;
        }

#if TU_HAS_UNIT_22
        if (opcode == TU_GPU_OPCODE_CUSTOM1 &&
            (funct3 == TU_GPU_FUNCT3_LDS_W ||
             funct3 == TU_GPU_FUNCT3_STS_W)) {
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                uint32_t at;

                if (!(issue_mask & (1U << lane)))
                    continue;
                at = warp->regs[lane][rs1] + imm;
                if ((at & 3U) || cta.shared_size < 4U ||
                    at > cta.shared_size - 4U)
                    return false;
            }
        }
        if (opcode == 0x03U || opcode == 0x23U ||
            opcode == 0x07U || opcode == 0x27U) {
            uint32_t access = opcode == 0x03U || opcode == 0x07U ?
                              TU_VM_ACCESS_R : TU_VM_ACCESS_W;

            /* Speculate all lane addresses before any architectural write.
             * A parked Warp retries this PC with the same source registers. */
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                uint32_t va;

                if (!(issue_mask & (1U << lane)))
                    continue;
                va = warp->regs[lane][rs1] + imm;
                if (tu_word_address(vm, va, access, false,
                                    &memory_at[lane]))
                    continue;
                (void)tu_word_address(vm, va, access, true,
                                      &memory_at[lane]);
                if (!tu_warp_park_fault(vm, warp))
                    return false;
                --step;
                --stats->issues;
                if (split_seen[selected] && issue_mask == UINT32_MAX)
                    --stats->full_mask_after_split;
                goto issue_done;
            }
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                uint32_t va;

                if (!(issue_mask & (1U << lane)))
                    continue;
                va = warp->regs[lane][rs1] + imm;
                if (!tu_word_address(vm, va, access, true,
                                     &memory_at[lane]))
                    return false;
                if (access == TU_VM_ACCESS_R)
                    memory_value[lane] =
                        tu_read_word(vram, memory_at[lane] TU_MEMORY_ARG);
                else if (opcode == 0x23U)
                    memory_value[lane] = warp->regs[lane][rs2];
                else
                    memory_value[lane] = warp->fp_regs[lane][rs2];
            }
        }
#endif

#if TU_STAGE >= 6
        if (opcode == TU_GPU_OPCODE_CUSTOM1 &&
            funct3 == TU_GPU_FUNCT3_BARRIER) {
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                if (issue_mask & (1U << lane))
                    warp->pc[lane] = next_pc;
            }
            if (!tu_cta_arrive(&cta, pc, selected, issue_mask))
                return false;
            tu_cta_release_if_complete(&cta);
            continue;
        }
#endif
#if TU_STAGE >= 7
        if (opcode == 0x03U) {
            uint32_t values[TU_LANES] = {0};

            /* Check each lane before sampling its local value; only a fully
             * valid group publishes pending architectural load state. */
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
#if !TU_HAS_UNIT_22
                uint32_t at;
#endif

                if (!(issue_mask & (1U << lane)))
                    continue;
#if TU_HAS_UNIT_22
                values[lane] = memory_value[lane];
#else
                at = warp->regs[lane][rs1] + imm;
                uint32_t physical;
#if TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_R, true,
                                     &physical))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
                physical = at;
#endif
                values[lane] = tu_read_word(vram, physical TU_MEMORY_ARG);
#endif
            }
            tu_scoreboard_issue(&warp->pending, issue_mask, rd, values,
                                stats->model_cycles);
#if TU_STAGE >= 22
            pending_pc[selected] = pc;
            pending_insn[selected] = ins;
            tu_cycle_emit(cycle, TU_CYCLE_LOAD_ISSUE, worker_id,
                          selected, pc, ins, issue_mask,
                          stats->model_cycles, stats->model_cycles);
#endif
            for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
                if (issue_mask & (1U << lane))
                    warp->pc[lane] = next_pc;
            }
            continue;
        }
#endif

        bool taken_seen = false, not_taken_seen = false;
        for (uint32_t lane = 0; lane < TU_LANES; ++lane) {
            uint32_t *r;
            uint32_t value = 0;
            bool taken = false;
            bool writes_integer = true;

            if (!(issue_mask & (1U << lane)))
                continue;
            r = warp->regs[lane];

            switch (opcode) {
            case 0x03U: { /* LW */
                uint32_t at = r[rs1] + imm;

#if TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_R, true, &at))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
#endif
                value = tu_read_word(vram, at TU_MEMORY_ARG);
                break;
            }
            case 0x23U: { /* SW */
                uint32_t at = r[rs1] + imm;

#if TU_HAS_UNIT_22
                at = memory_at[lane];
#elif TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_W, true, &at))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
#endif
                tu_write_word(vram, at,
#if TU_HAS_UNIT_22
                              memory_value[lane]
#else
                              r[rs2]
#endif
                              TU_MEMORY_ARG);
                break;
            }
#if TU_STAGE >= 8
            case 0x07U: { /* FLW: synchronous raw-bit FP load. */
#if !TU_HAS_UNIT_22
                uint32_t at = r[rs1] + imm;

#if TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_R, true, &at))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
#endif
#endif
                warp->fp_regs[lane][rd] =
#if TU_HAS_UNIT_22
                    memory_value[lane];
#else
                    tu_read_word(vram, at TU_MEMORY_ARG);
#endif
                writes_integer = false;
                break;
            }
            case 0x27U: { /* FSW: synchronous raw-bit FP store. */
                uint32_t at = r[rs1] + imm;

#if TU_HAS_UNIT_22
                at = memory_at[lane];
#elif TU_STAGE >= 14
                if (!tu_word_address(vm, at, TU_VM_ACCESS_W, true, &at))
                    return false;
#else
                if (!tu_word_in_vram(vram_size, at))
                    return false;
#endif
                tu_write_word(vram, at,
#if TU_HAS_UNIT_22
                              memory_value[lane]
#else
                              warp->fp_regs[lane][rs2]
#endif
                              TU_MEMORY_ARG);
                writes_integer = false;
                break;
            }
            case 0x53U:
                if (funct7 == 0x78U) {
                    warp->fp_regs[lane][rd] = r[rs1];
                    writes_integer = false;
                } else if (funct7 == 0x70U) {
                    value = warp->fp_regs[lane][rs1];
#if TU_STAGE >= 24
                } else if (funct7 == 0x50U) {
                    uint32_t flags;
                    if (!tu_fp_less(warp->fp_regs[lane][rs1],
                                    warp->fp_regs[lane][rs2],
                                    &value, &flags))
                        return false;
                    stats->fp_flags |= flags;
                } else if (funct7 == 0x7cU) {
                    warp->fp_regs[lane][rd] =
                        tu_fp_exp_host(warp->fp_regs[lane][rs1]);
                    writes_integer = false;
#endif
                } else {
                    uint32_t flags;

                    if (!tu_fp_binary(funct7, warp->fp_regs[lane][rs1],
                                      warp->fp_regs[lane][rs2], &value,
                                      &flags))
                        return false;
                    warp->fp_regs[lane][rd] = value;
                    stats->fp_flags |= flags;
                    writes_integer = false;
                }
                break;
#endif
#if TU_STAGE >= 6
            case TU_GPU_OPCODE_CUSTOM1: {
                uint32_t at = r[rs1] + imm;

                if (funct3 == TU_GPU_FUNCT3_LDS_W) {
                    if (!tu_cta_load(&cta, at, &value))
                        return false;
                } else if (!tu_cta_store(&cta, at, r[rs2])) {
                    return false;
                }
                break;
            }
#endif
            case 0x13U:
                switch (funct3) {
                case 0U: value = r[rs1] + imm; break;
                case 4U: value = r[rs1] ^ imm; break;
                case 7U: value = r[rs1] & imm; break;
                case 1U: value = r[rs1] << rs2; break;
                case 5U: value = r[rs1] >> rs2; break;
                }
                break;
            case 0x33U:
                value = funct7 == 0U ? r[rs1] + r[rs2] :
                                        r[rs1] - r[rs2];
                break;
            case 0x63U:
                switch (funct3) {
                case 0U: taken = r[rs1] == r[rs2]; break;
                case 1U: taken = r[rs1] != r[rs2]; break;
                case 4U: taken = (int32_t)r[rs1] < (int32_t)r[rs2]; break;
                case 5U: taken = (int32_t)r[rs1] >= (int32_t)r[rs2]; break;
                case 6U: taken = r[rs1] < r[rs2]; break;
                case 7U: taken = r[rs1] >= r[rs2]; break;
                }
                if (taken) {
                    next_pc = pc + imm;
                    if (next_pc & 3U)
                        return false;
                    taken_seen = true;
                } else {
                    not_taken_seen = true;
                }
                warp->pc[lane] = taken ? pc + imm : pc + 4U;
                break;
            case 0x6fU:
                value = pc + 4U;
                break;
            case 0x73U:
#if TU_STAGE >= 6
                value =
#if TU_STAGE >= 9
                    (cta_id << TU_GPU_CTA_BLOCK_SHIFT) |
#endif
                    (selected << TU_GPU_CTA_WARP_SHIFT) | lane;
#else
                value = lane;
#endif
                break;
            }
            if (writes_integer && opcode != 0x23U && opcode != 0x63U &&
                !(opcode == 0x2bU && funct3 == 2U) && rd != 0U)
                r[rd] = value;
            r[0] = 0U;
            if (opcode != 0x63U)
                warp->pc[lane] = next_pc;
        }
        if (taken_seen && not_taken_seen) {
            stats->splits++;
            split_seen[selected] = true;
        }
#if TU_HAS_UNIT_22
issue_done:
#endif
        ;
    }
    for (uint32_t warp = 0; warp < warp_count; ++warp) {
        if (warps[warp].live_mask)
            return false;
    }
#if TU_STAGE >= 6
    if (tu_cta_has_waiters(&cta))
        return false;
#endif
#if TU_STAGE >= 7
    for (uint32_t peer = 0; peer < warp_count; ++peer) {
        if (warps[peer].pending.valid)
            return false;
    }
#endif
#if TU_STAGE >= 9
    if (qatomic_read(work_generation) != expected_generation) {
        /* The CTA reached its end without observing Reset at an issue-loop
         * cancellation point. Never count this as an aborted dispatch. */
        return false;
    }
#endif
    return true;
}

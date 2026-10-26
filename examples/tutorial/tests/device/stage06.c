#include "tu_contract.h"
#include <rvos/mmio.h>

static volatile u32 *tu_s04_control(const TuRing *ring)
{
    return (volatile u32 *)ring->card->bar[0].addr;
}

static u64 tu_s04_read64(volatile u32 *control, u32 low, u32 high)
{
    return ((u64)control[high / 4U] << 32) | control[low / 4U];
}

static void tu_s04_failure(TuRing *ring, u32 case_id, u64 expected,
                           u64 old_completed, u64 completed, u64 fault,
                           u32 error, u32 before_generation,
                           bool wait_called, int wait_result,
                           bool reset_called, int reset_result)
{
    volatile u32 *control = tu_s04_control(ring);

    tu_puts("TU DEVICE S04 FAIL case=");
    tu_print_dec(case_id);
    tu_puts(" status=");
    tu_print_hex(control[GPGPU_REG_GLOBAL_STATUS / 4U]);
    tu_puts(" error=");
    tu_print_hex(error);
    tu_puts(" fault=");
    tu_print_hex(fault);
    tu_puts(" expected=");
    tu_print_hex(expected);
    tu_puts(" completed=");
    tu_print_hex(completed);
    tu_puts(" old_completed=");
    tu_print_hex(old_completed);
    tu_puts(" generation_before=");
    tu_print_hex(before_generation);
    tu_puts(" generation_after=");
    tu_print_hex(control[GPGPU_REG_RESET_GENERATION / 4U]);
    tu_puts(" head=");
    tu_print_hex(control[GPGPU_REG_RING_HEAD / 4U]);
    tu_puts(" tail=");
    tu_print_hex(control[GPGPU_REG_RING_TAIL / 4U]);
    tu_puts(" ring_wait=");
    if (wait_called)
        tu_print_hex((u64)(u32)wait_result);
    else
        tu_puts("not-called");
    tu_puts(" reset=");
    if (reset_called)
        tu_print_hex((u64)(u32)reset_result);
    else
        tu_puts("not-called");
#if TU_HAS_UNIT_36
    tu_puts(" engine_busy=");
    tu_print_hex(control[TU_REG_ENGINE_BUSY / 4U]);
    tu_puts(" window_used=");
    tu_print_hex(control[TU_REG_ENGINE_WINDOW_USED / 4U]);
    tu_puts(" copy_accepted=");
    tu_print_hex(tu_s04_read64(control, TU_REG_COPY_ACCEPTED_LO,
                               TU_REG_COPY_ACCEPTED_HI));
    tu_puts(" copy_done=");
    tu_print_hex(tu_s04_read64(control, TU_REG_COPY_DONE_LO,
                               TU_REG_COPY_DONE_HI));
    tu_puts(" compute_accepted=");
    tu_print_hex(tu_s04_read64(control, TU_REG_COMPUTE_ACCEPTED_LO,
                               TU_REG_COMPUTE_ACCEPTED_HI));
    tu_puts(" compute_done=");
    tu_print_hex(tu_s04_read64(control, TU_REG_COMPUTE_DONE_LO,
                               TU_REG_COMPUTE_DONE_HI));
#endif
    tu_puts("\n");
}

static void tu_s04_raw_post(TuRing *ring, const GPGPUCommand *command)
{
    volatile GPGPUCommand *slot =
        (volatile GPGPUCommand *)(ring->card->bar[2].addr + ring->offset +
        (ring->tail & (ring->entries - 1U)) * GPGPU_CMD_SIZE);
    volatile u32 *control = tu_s04_control(ring);
    volatile u32 *doorbell = (volatile u32 *)ring->card->bar[4].addr;

    *slot = *command;
    mmio_release();
    control[GPGPU_REG_RING_TAIL / 4U] = ++ring->tail;
    mmio_mb();
    doorbell[0] = 1U;
}

static int tu_s04_expect_fault(TuRing *ring, GPGPUCommand *command, u32 case_id)
{
    volatile u32 *control = tu_s04_control(ring);
    u64 old_completed = tu_s04_read64(control, GPGPU_REG_COMPLETED_SEQ_LO,
                                      GPGPU_REG_COMPLETED_SEQ_HI);
    u64 completed, fault;
    u32 error, before_generation =
        control[GPGPU_REG_RESET_GENERATION / 4U];
    bool wait_called = false;
    int wait_result = -1, reset_result;

    command->seqno = ring->next_seq++;
    tu_s04_raw_post(ring, command);
    for (u32 spin = 0; spin < 20000000U; ++spin) {
        if (control[GPGPU_REG_ERROR_STATUS / 4U])
            break;
    }
    completed = tu_s04_read64(control, GPGPU_REG_COMPLETED_SEQ_LO,
                              GPGPU_REG_COMPLETED_SEQ_HI);
    fault = tu_s04_read64(control, GPGPU_REG_FAULT_SEQ_LO,
                          GPGPU_REG_FAULT_SEQ_HI);
    error = control[GPGPU_REG_ERROR_STATUS / 4U];
    if ((error & GPGPU_ERR_KERNEL_FAULT) && fault == command->seqno &&
        completed == old_completed) {
        wait_called = true;
        wait_result = tu_ring_wait(ring, command->seqno);
    }
    if (!(error & GPGPU_ERR_KERNEL_FAULT) || fault != command->seqno ||
        completed != old_completed || (wait_called && wait_result == 0)) {
        tu_s04_failure(ring, case_id, command->seqno, old_completed,
                       completed, fault, error, before_generation,
                       wait_called, wait_result, false, 0);
        return -1;
    }
    reset_result = tu_ring_init(ring, ring->card, TU_RING_OFFSET,
                                TU_RING_ENTRIES);
    if (reset_result != 0)
        tu_s04_failure(ring, case_id, command->seqno, old_completed,
                       completed, fault, error, before_generation,
                       wait_called, wait_result, true, reset_result);
    return reset_result;
}

int tu_test_device_stage06(TuRing *ring)
{
    volatile u32 *illegal, *loop, *bad_load, *bad_store;
    volatile u32 *bad_shift, *bad_csr;
    volatile u32 *control;
    GPGPUCommand command = {0};

    if (!ring || !ring->card)
        return -1;
    illegal = (volatile u32 *)(ring->card->bar[2].addr + 0x70000U);
    loop = (volatile u32 *)(ring->card->bar[2].addr + 0x71000U);
    bad_load = (volatile u32 *)(ring->card->bar[2].addr + 0x72000U);
    bad_store = (volatile u32 *)(ring->card->bar[2].addr + 0x73000U);
    bad_shift = (volatile u32 *)(ring->card->bar[2].addr + 0x74000U);
    bad_csr = (volatile u32 *)(ring->card->bar[2].addr + 0x75000U);
    control = tu_s04_control(ring);
    if (control[GPGPU_REG_RING_HEAD / 4U] !=
        control[GPGPU_REG_RING_TAIL / 4U] ||
        control[GPGPU_REG_ERROR_STATUS / 4U]) {
        u64 completed = tu_s04_read64(control, GPGPU_REG_COMPLETED_SEQ_LO,
                                      GPGPU_REG_COMPLETED_SEQ_HI);

        tu_s04_failure(ring, 0U, ring->next_seq, completed, completed,
                       tu_s04_read64(control, GPGPU_REG_FAULT_SEQ_LO,
                                    GPGPU_REG_FAULT_SEQ_HI),
                       control[GPGPU_REG_ERROR_STATUS / 4U],
                       control[GPGPU_REG_RESET_GENERATION / 4U],
                       false, 0, false, 0);
        return -1; /* The positive path must have drained before raw faults. */
    }
    illegal[0] = 0xffffffffU;
    loop[0] = 0x0000006fU; /* jal x0,0: bounded instruction budget. */
    bad_load[0] = 0x00252583U; /* lw a1,2(a0): not word-aligned. */
    bad_store[0] = 0x00b52123U; /* sw a1,2(a0): misaligned store. */
    bad_shift[0] = 0x40101293U; /* SLLI with forbidden upper immediate. */
    bad_csr[0] = 0xf14012f3U; /* CSRRW mhartid is not supported. */
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.kernel_addr = 0x70000U;
    command.kernel_args = 0x50000U;
    command.grid_dim[0] = command.grid_dim[1] =
        command.grid_dim[2] = 1U;
    command.block_dim[0] = 32U;
    command.block_dim[1] = command.block_dim[2] = 1U;
    if (tu_s04_expect_fault(ring, &command, 1U) != 0)
        return -1; /* Illegal RV32 instruction. */
    command.kernel_addr = 0x40002U;
    if (tu_s04_expect_fault(ring, &command, 2U) != 0)
        return -1; /* Misaligned instruction fetch. */
    command.kernel_addr = TU_VRAM_SIZE;
    if (tu_s04_expect_fault(ring, &command, 3U) != 0)
        return -1; /* Outside 32-bit GPU address space. */
    command.kernel_addr = 0x40000U;
    command.block_dim[0] = 31U;
    if (tu_s04_expect_fault(ring, &command, 4U) != 0)
        return -1; /* S04 supports exactly one 32-lane block. */
    command.block_dim[0] = 32U;
    command.kernel_addr = 0x72000U;
    if (tu_s04_expect_fault(ring, &command, 5U) != 0)
        return -1; /* Valid LW encoding, bad effective address. */
    command.kernel_addr = 0x73000U;
    if (tu_s04_expect_fault(ring, &command, 6U) != 0)
        return -1; /* Valid SW encoding, bad effective address. */
    command.kernel_addr = 0x74000U;
    if (tu_s04_expect_fault(ring, &command, 7U) != 0)
        return -1; /* Unsupported shift-immediate encoding. */
    command.kernel_addr = 0x75000U;
    if (tu_s04_expect_fault(ring, &command, 8U) != 0)
        return -1; /* Other CSR operation must not masquerade as mhartid. */
    command.kernel_addr = 0x71000U;
    if (tu_s04_expect_fault(ring, &command, 9U) != 0)
        return -1; /* Loop exceeds the public-PC instruction budget. */
    tu_puts("TU DEVICE S04 CHECK decode, alignment, bounds, geometry, budget\n");
    return 0;
}

#include "tu_test_support.h"
#include "tu_engine_abi.h"
#include "tu_device_abi.h"
#include "context.h"
#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "module.h"
#include "task.h"

static int prepared_hold(u32 card)
{
    static const u32 image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                 TU_FAST_GEMV, 0U};
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    static const u32 params[7] = {0x40000U, 0x40040U, 0x40050U,
                                  0x40060U, 4U, 4U, 1U};
    TuTask owner = {0};
    u64 context = 0, bo = 0, va = 0, module = 0, function = 0, job = 0;
    u32 device = ~0U;
    int result = -1;

    owner.slot = 0U;
    owner.generation = 0x5400U + card;
    if (tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, 65536U, &bo) != TU_UAPI_OK ||
        tu_gpuva_reserve(&owner, context, 0x40000U,
                          65536U, &va) != TU_UAPI_OK ||
        tu_gpu_vm_map(&owner, context, va, bo, 0U, 65536U,
                       TU_VM_ACCESS_R | TU_VM_ACCESS_W) != TU_UAPI_OK ||
        tu_module_load(&owner, context, image, sizeof(image),
                       sizeof(params), 0U, &module) != TU_UAPI_OK ||
        tu_module_function_get(&owner, module, main_name,
                               &function) != TU_UAPI_OK ||
        tu_module_job_prepare(&owner, context, function, params,
                              sizeof(params), 1U, 32U, 0U,
                              &job, &device) != TU_UAPI_OK ||
        device != card ||
        tu_module_unload(&owner, module) != TU_UAPI_BUSY ||
        tu_bo_destroy(&owner, context, bo) != TU_UAPI_BUSY ||
        tu_module_job_cancel(job) != TU_UAPI_OK ||
        tu_module_unload(&owner, module) != TU_UAPI_OK ||
        tu_gpu_vm_unmap(&owner, context, va, 65536U) != TU_UAPI_OK ||
        tu_gpuva_release(&owner, context, va, 65536U) != TU_UAPI_OK ||
        tu_bo_destroy(&owner, context, bo) != TU_UAPI_OK ||
        tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    result = 0;
done:
    if (result)
        tu_puts("TU U54 PREPARED HOLD FAIL\n");
    tu_task_release(&owner);
    return result;
}

static u64 read64(const TuPciDevice *card, u32 lo, u32 hi)
{
    volatile u32 *base = (volatile u32 *)card->bar[0].addr;
    u32 first, last, low;
    do {
        first = base[hi / 4U];
        low = base[lo / 4U];
        last = base[hi / 4U];
    } while (first != last);
    return ((u64)last << 32) | low;
}

int tu_test_unit54(void)
{
    u64 before[TU_CARD_COUNT], accepted, completed;
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (tu_bo_rebase_idle_card(card))
            return -1;
        before[card] = read64(&tu_devices[card],
                              TU_REG_COMPUTE_ACCEPTED_LO,
                              TU_REG_COMPUTE_ACCEPTED_HI);
    }
    if (tu_run_user_unit(54U))
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        accepted = read64(&tu_devices[card], TU_REG_COMPUTE_ACCEPTED_LO,
                          TU_REG_COMPUTE_ACCEPTED_HI);
        completed = read64(&tu_devices[card], TU_REG_COMPUTE_DONE_LO,
                           TU_REG_COMPUTE_DONE_HI);
        if (accepted < before[card] + 4U || completed != accepted) {
            tu_puts("TU U54 TICKET DIAG card="); tu_print_dec(card);
            tu_puts(" before="); tu_print_dec(before[card]);
            tu_puts(" accepted="); tu_print_dec(accepted);
            tu_puts(" completed="); tu_print_dec(completed);
            tu_puts("\n");
            return -1;
        }
    }
    for (u32 card = 0; card < tu_device_count; ++card)
        if (prepared_hold(card))
            return -1;
    /* All user Modules, Streams, Pins and arena mappings have been released.
     * Reinitialize the real BO ring, which resets its card, then rerun the
     * same ELF in fresh Tasks to prove post-reset construction and IRQ. */
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_ring_init(tu_bo_device_ring(card), &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0)
            return -1;
    if (tu_run_user_unit(54U))
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        accepted = read64(&tu_devices[card], TU_REG_COMPUTE_ACCEPTED_LO,
                          TU_REG_COMPUTE_ACCEPTED_HI);
        completed = read64(&tu_devices[card], TU_REG_COMPUTE_DONE_LO,
                           TU_REG_COMPUTE_DONE_HI);
        if (accepted < 4U || completed != accepted)
            return -1;
    }
    tu_puts("TU U54 CHECK fast=gemv-residual stream=2 event=1 tickets=4 guards=1 reset-replay=1\n");
    return 0;
}

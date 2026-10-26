#include "bo.h"
#include "gpuva.h"
#include "module.h"
#include "pool.h"
#include "stream.h"
#include "tu_device_abi.h"
#include "tu_contract.h"

extern const u8 tu_gpu_module_add_start[];
extern const u8 tu_gpu_module_add_end[];
extern const u8 tu_gpu_module_xor_start[];
extern const u8 tu_gpu_module_xor_end[];

static TuTask owner;
static TuTask foreign;

typedef struct TuU29StreamFixture {
    TuTask owner;
    u64 context;
    u64 module;
    u64 function;
    u64 stream;
    u64 pool;
    u64 block;
} TuU29StreamFixture;

static TuU29StreamFixture stream_fixture;

static int one_card(u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    static const char invalid_name[8] = {'n', 'o', 'p'};
    static u64 reserved[TU_GPUVA_CAPACITY];
    const u32 add_bytes = (u32)(tu_gpu_module_add_end -
                                tu_gpu_module_add_start);
    const u32 xor_bytes = (u32)(tu_gpu_module_xor_end -
                                tu_gpu_module_xor_start);
    const u32 arguments[3] = {0x40000U, 0x50000U, 0x60000U};
    u64 context = 0, module = 0, function = 0, other = 0;
    u64 old_function = 0, free_before = 0;
    u32 reserved_count = 0;
    int result = -1;

    memset(&owner, 0, sizeof(owner));
    memset(&foreign, 0, sizeof(foreign));
    owner.slot = 0U;
    owner.generation = 0x2000U + card;
    foreign.slot = 1U;
    foreign.generation = 0x2100U + card;
    if (!add_bytes || !xor_bytes ||
        add_bytes > TU_MODULE_IMAGE_MAX ||
        xor_bytes > TU_MODULE_IMAGE_MAX ||
        (add_bytes & 3U) || (xor_bytes & 3U) ||
        tu_context_create(&owner, card, &context) != TU_UAPI_OK)
        goto done;
    if (tu_module_load(&owner, context, tu_gpu_module_add_start,
                       0U, 12U, 0U, &other) != TU_UAPI_INVALID ||
        tu_module_load(&owner, context, tu_gpu_module_add_start,
                       add_bytes + 1U, 12U, 0U, &other) != TU_UAPI_INVALID ||
        tu_module_load(&owner, context, tu_gpu_module_add_start,
                       add_bytes, TU_MODULE_PARAMS_MAX + 4U, 0U,
                       &other) != TU_UAPI_INVALID ||
        tu_module_load(&owner, context, tu_gpu_module_add_start,
                       add_bytes, 12U, add_bytes, &other) != TU_UAPI_INVALID ||
        other)
        goto done;
    if (tu_module_load(&owner, context, tu_gpu_module_add_start,
                       add_bytes, 12U, 0U, &module) != TU_UAPI_OK ||
        !module ||
        tu_module_function_get(&owner, module, main_name,
                               &function) != TU_UAPI_OK ||
        !function ||
        tu_module_function_get(&owner, module, invalid_name,
                               &other) != TU_UAPI_INVALID ||
        other ||
        tu_module_function_get(&foreign, module, main_name,
                               &other) != TU_UAPI_STALE ||
        tu_module_unload(&foreign, module) != TU_UAPI_STALE ||
        tu_module_launch_sync(&owner, context, function, arguments,
                              sizeof(arguments), 1U, 31U, 0U) !=
            TU_UAPI_INVALID ||
        tu_module_launch_sync(&owner, context, function, arguments,
                              sizeof(arguments) - 4U, 1U, 32U, 0U) !=
            TU_UAPI_INVALID ||
        tu_context_destroy(&owner, context) != TU_UAPI_BUSY)
        goto done;
    if (tu_module_unload(&owner, module) != TU_UAPI_OK ||
        tu_module_unload(&owner, module) != TU_UAPI_STALE ||
        tu_module_function_get(&owner, module, main_name,
                               &other) != TU_UAPI_STALE)
        goto done;
    module = 0;
    old_function = function;
    if (card == 0U) {
        free_before = tu_bo_free_bytes(card);
        for (u32 i = 0; i < TU_GPUVA_CAPACITY; ++i) {
            if (tu_gpuva_reserve(&owner, context, 0U, 65536U,
                                 &reserved[reserved_count]) != TU_UAPI_OK)
                goto done;
            ++reserved_count;
        }
        other = 0;
        if (tu_module_load(&owner, context, tu_gpu_module_add_start,
                           add_bytes, 12U, 0U, &other) != TU_UAPI_NO_MEMORY ||
            other || tu_bo_free_bytes(card) != free_before)
            goto done;
        while (reserved_count) {
            --reserved_count;
            if (tu_gpuva_release(&owner, context, reserved[reserved_count],
                                 65536U) != TU_UAPI_OK)
                goto done;
        }
        if (tu_module_load(&owner, context, tu_gpu_module_add_start,
                           add_bytes, 12U, 0U, &module) != TU_UAPI_OK ||
            !module ||
            tu_module_function_get(&owner, module, main_name,
                                   &function) != TU_UAPI_OK ||
            !function ||
            tu_module_launch_sync(&owner, context, old_function, arguments,
                                  sizeof(arguments), 1U, 32U, 0U) !=
                TU_UAPI_STALE ||
            tu_module_unload(&owner, module) != TU_UAPI_OK)
            goto done;
        module = 0;
    }
    if (tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    context = 0;
    result = 0;
done:
    while (reserved_count) {
        --reserved_count;
        if (context && tu_gpuva_release(&owner, context,
                                        reserved[reserved_count], 65536U) !=
                           TU_UAPI_OK)
            result = -1;
    }
    if (result != 0) {
        tu_puts("TU U29 FAIL card=");
        tu_print_dec(card);
        tu_puts("\n");
    }
    tu_task_release(&owner);
    tu_task_release(&foreign);
    return result;
}

static int queued_free_module_card(u32 card)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    TuU29StreamFixture *fixture = &stream_fixture;
    TuPoolFreeAsync request = {0};
    volatile u32 *regs = (volatile u32 *)tu_devices[card].bar[0].addr;
    const u32 add_bytes = (u32)(tu_gpu_module_add_end -
                                tu_gpu_module_add_start);
    u64 bo = 0, offset = 0, va = 0, rejected = 0, next = 0;
    u64 free_before, retired_before;
    u32 root_lo, root_hi, generation;
    const char *phase = "queued-setup";
    int status = TU_UAPI_OK, result = -1;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x2900U + card;
    status = tu_context_create(&fixture->owner, card, &fixture->context);
    if (status != TU_UAPI_OK)
        goto done;
    status = tu_module_load(&fixture->owner, fixture->context,
                            tu_gpu_module_add_start, add_bytes, 12U, 0U,
                            &fixture->module);
    if (status != TU_UAPI_OK || !fixture->module ||
        tu_module_function_get(&fixture->owner, fixture->module, main_name,
                               &fixture->function) != TU_UAPI_OK ||
        !fixture->function ||
        tu_pool_create(&fixture->owner, fixture->context,
                        TU_POOL_BLOCK_BYTES, &fixture->pool) != TU_UAPI_OK ||
        tu_pool_alloc(&fixture->owner, fixture->pool, TU_POOL_BLOCK_BYTES,
                       &fixture->block, &bo, &offset, &va) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->stream) != TU_UAPI_OK)
        goto done;
    request.header.version = TU_UAPI_VERSION;
    request.header.size = sizeof(request);
    request.context = fixture->context;
    request.stream = fixture->stream;
    request.pool = fixture->pool;
    request.block = fixture->block;
    status = tu_stream_pool_free_async(&fixture->owner, &request);
    if (status != TU_UAPI_OK)
        goto done;
    free_before = tu_bo_free_bytes(card);
    retired_before = tu_stream_free_retire_count();
    root_lo = regs[TU_REG_VM_ROOT_LO / sizeof(u32)];
    root_hi = regs[TU_REG_VM_ROOT_HI / sizeof(u32)];
    generation = regs[TU_REG_VM_GENERATION / sizeof(u32)];
    phase = "queued-busy";
    status = tu_module_load(&fixture->owner, fixture->context,
                            tu_gpu_module_add_start, add_bytes, 12U, 0U,
                            &rejected);
    if (status != TU_UAPI_BUSY || rejected ||
        tu_module_unload(&fixture->owner, fixture->module) != TU_UAPI_BUSY ||
        tu_module_function_get(&fixture->owner, fixture->module, main_name,
                               &next) != TU_UAPI_OK ||
        next != fixture->function ||
        tu_bo_free_bytes(card) != free_before ||
        regs[TU_REG_VM_ROOT_LO / sizeof(u32)] != root_lo ||
        regs[TU_REG_VM_ROOT_HI / sizeof(u32)] != root_hi ||
        regs[TU_REG_VM_GENERATION / sizeof(u32)] != generation ||
        tu_stream_free_retire_count() != retired_before ||
        tu_stream_query(&fixture->owner, fixture->stream) !=
            TU_UAPI_NOT_READY ||
        tu_stream_wait_result(&fixture->owner, fixture->stream, 1U) !=
            TU_UAPI_NOT_READY ||
        tu_stream_wait_result(&fixture->owner, fixture->stream, 2U) !=
            TU_UAPI_STALE ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      fixture->block) != TU_UAPI_BUSY)
        goto done;
    phase = "queued-retire";
    status = TU_UAPI_NOT_READY;
    for (u32 spin = 0; spin < 100000U; ++spin) {
        if (tu_stream_progress() != TU_UAPI_OK) {
            status = TU_UAPI_EXECUTION;
            break;
        }
        status = tu_stream_query(&fixture->owner, fixture->stream);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status != TU_UAPI_OK ||
        tu_stream_free_retire_count() != retired_before + 1U ||
        tu_pool_free(&fixture->owner, fixture->pool,
                      fixture->block) != TU_UAPI_STALE)
        goto done;
    phase = "queued-retry";
    status = tu_module_load(&fixture->owner, fixture->context,
                            tu_gpu_module_add_start, add_bytes, 12U, 0U,
                            &next);
    if (status != TU_UAPI_OK || !next ||
        tu_module_unload(&fixture->owner, fixture->module) != TU_UAPI_OK ||
        tu_module_unload(&fixture->owner, next) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, fixture->pool) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, fixture->stream) != TU_UAPI_OK ||
        tu_context_destroy(&fixture->owner, fixture->context) != TU_UAPI_OK)
        goto done;
    result = 0;
done:
    if (result != 0) {
        tu_puts("TU U29 FAIL phase=");
        tu_puts(phase);
        tu_puts(" card/status=");
        tu_print_dec(card);
        tu_puts("/");
        tu_print_hex((u64)(long)status);
        tu_puts("\n");
    }
    tu_task_release(&fixture->owner);
    return result;
}

int tu_test_unit29(void)
{
    if (tu_run_user_unit(29U) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card) != 0)
            return -1;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (queued_free_module_card(card) != 0)
            return -1;
    tu_puts("TU U29 CHECK two ELF-resident RV32 modules and owner lifetime\n");
    tu_puts("TU U29 CHECK queued FREE blocks Module load/unload\n");
    return 0;
}

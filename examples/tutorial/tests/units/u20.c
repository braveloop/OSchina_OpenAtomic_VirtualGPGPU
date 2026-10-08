#include "bo.h"
#include "gpuva.h"
#include "module.h"
#include "tu_contract.h"

extern const u8 tu_gpu_module_add_start[];
extern const u8 tu_gpu_module_add_end[];
extern const u8 tu_gpu_module_xor_start[];
extern const u8 tu_gpu_module_xor_end[];

static TuTask owner;
static TuTask foreign;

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
        tu_puts("TU U20 FAIL card=");
        tu_print_dec(card);
        tu_puts("\n");
    }
    tu_task_release(&owner);
    tu_task_release(&foreign);
    return result;
}

int tu_test_unit20(void)
{
    if (tu_run_user_unit(20U) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card) != 0)
            return -1;
    tu_puts("TU U20 CHECK two ELF-resident RV32 modules and owner lifetime\n");
    return 0;
}

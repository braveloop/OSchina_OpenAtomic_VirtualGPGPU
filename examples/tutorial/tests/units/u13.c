#include "tu_contract.h"
#include "context.h"

int tu_test_unit13(void)
{
    static TuTask first = { .slot = 0U, .generation = 1000U };
    static TuTask other = { .slot = 1U, .generation = 2000U };
    u64 handles[TU_CONTEXT_CAPACITY];
    u64 replacement, device_generation;
    u32 device;
    int result = -1;

    if (tu_run_user_unit(13U) != 0)
        goto cleanup;
    if (tu_context_create(&first, 0U, &handles[0]) != TU_UAPI_OK ||
        tu_context_info(&other, handles[0], &device,
                        &device_generation) != TU_UAPI_STALE ||
        tu_context_destroy(&other, handles[0]) != TU_UAPI_STALE)
        goto cleanup;
    if (tu_context_info(&first, handles[0], &device,
                        &device_generation) != TU_UAPI_OK ||
        device != 0U ||
        device_generation != ((volatile u32 *)tu_devices[0].bar[0].addr)
                             [GPGPU_REG_RESET_GENERATION / sizeof(u32)])
        goto cleanup;
    for (u32 index = 1U; index < TU_CONTEXT_CAPACITY; ++index) {
        if (tu_context_create(&first, 0U, &handles[index]) != TU_UAPI_OK)
            goto cleanup;
    }
    if (tu_context_create(&first, 0U, &replacement) !=
        TU_UAPI_NO_MEMORY ||
        tu_context_destroy(&first, handles[0]) != TU_UAPI_OK ||
        tu_context_create(&first, 0U, &replacement) != TU_UAPI_OK ||
        replacement == handles[0] ||
        tu_context_info(&first, handles[0], &device,
                        &device_generation) != TU_UAPI_STALE)
        goto cleanup;
    handles[0] = replacement;
    for (u32 index = 0U; index < TU_CONTEXT_CAPACITY; ++index) {
        if (tu_context_destroy(&first, handles[index]) != TU_UAPI_OK)
            goto cleanup;
    }
    result = 0;
cleanup:
    tu_context_drop_owner(&first);
    tu_context_drop_owner(&other);
    if (!result)
        tu_puts("TU U13 CHECK owner, capacity, stale handle and generation\n");
    return result;
}

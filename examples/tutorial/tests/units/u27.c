#include "tu_contract.h"
#include "context.h"
#include "task.h"
#include "uapi.h"

static void tu_u18_header(TuUapiHeader *header, u32 size)
{
    header->version = TU_UAPI_VERSION;
    header->size = size;
    header->reserved[0] = 0;
    header->reserved[1] = 0;
}

static int tu_u18_check_kernel_current(void)
{
    static TuTask owner;
    static TuTask foreign;
    u64 handles[TU_CONTEXT_CAPACITY - 1U] = {0};
    u64 root = 0, writable = 0, readonly = 0;
    u64 old = 0, next = 0, current = 0;
    TuContext *held = NULL;
    TuCurrent *read_request;
    TuContextCreate *write_create;
    u32 created = 0;
    int result = -1;

    memset(&owner, 0, sizeof(owner));
    memset(&foreign, 0, sizeof(foreign));
    owner.slot = 0U;
    owner.generation = 0x1801U;
    foreign.slot = 1U;
    foreign.generation = 0x1802U;
    if (tu_context_create(&owner, 0U, &old) != TU_UAPI_OK ||
        tu_context_create(&owner, 0U, &next) != TU_UAPI_OK ||
        tu_task_current_push(&owner, old) != TU_UAPI_OK ||
        tu_task_current_push(&owner, next) != TU_UAPI_OK ||
        tu_task_current_push(&foreign, next) != TU_UAPI_STALE ||
        tu_context_destroy(&owner, old) != TU_UAPI_OK ||
        tu_task_current_get(&owner, &current) != TU_UAPI_OK ||
        current != next)
        goto done;
    tu_task_current_remove_top(&owner, next);
    /* Destroying a non-top Context leaves a borrowed stale frame visible. */
    if (tu_task_current_get(&owner, &current) != TU_UAPI_STALE ||
        owner.current_depth != 1U ||
        tu_task_current_set(&owner, 0) != TU_UAPI_OK ||
        owner.current_depth ||
        tu_context_destroy(&owner, next) != TU_UAPI_OK)
        goto done;

    if (tu_task_allocate_page(&owner, TU_PAGE_TABLE, &root) != 0)
        goto done;
    owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    if (tu_task_allocate_page(&owner, TU_PAGE_USER, &writable) != 0 ||
        tu_task_allocate_page(&owner, TU_PAGE_USER, &readonly) != 0 ||
        tu_task_map_page(&owner, 0x500000ULL, writable,
                         PTE_U | PTE_R | PTE_W) != 0 ||
        tu_task_map_page(&owner, 0x501000ULL, readonly,
                         PTE_U | PTE_R) != 0)
        goto done;
    memset((void *)writable, 0, PAGE_SIZE);
    memset((void *)readonly, 0, PAGE_SIZE);
    read_request = (TuCurrent *)readonly;
    tu_u18_header(&read_request->header, sizeof(*read_request));
    if (tu_context_create(&owner, 0U, &old) != TU_UAPI_OK ||
        tu_task_current_push(&owner, old) != TU_UAPI_OK)
        goto done;
    if (tu_uapi_dispatch(&owner, TU_UAPI_CONTEXT_GET, 0x501000ULL,
                         sizeof(*read_request)) != TU_UAPI_FAULT ||
        tu_uapi_dispatch(&owner, TU_UAPI_CONTEXT_POP, 0x501000ULL,
                         sizeof(*read_request)) != TU_UAPI_FAULT ||
        read_request->handle || owner.current_depth != 1U ||
        tu_task_current_get(&owner, &current) != TU_UAPI_OK ||
        current != old)
        goto done;
    for (u32 index = 1U; index < TU_CURRENT_STACK_LIMIT; ++index)
        if (tu_task_current_push(&owner, old) != TU_UAPI_OK)
            goto done;
    write_create = (TuContextCreate *)writable;
    tu_u18_header(&write_create->header, sizeof(*write_create));
    write_create->device = 0;
    if (tu_uapi_dispatch(&owner, TU_UAPI_DRIVER_CONTEXT_CREATE,
                         0x500000ULL, sizeof(*write_create)) !=
            TU_UAPI_NO_MEMORY ||
        write_create->handle ||
        owner.current_depth != TU_CURRENT_STACK_LIMIT)
        goto done;
    /* All remaining slots remain available: the rejected create leaked none. */
    for (; created < TU_CONTEXT_CAPACITY - 1U; ++created)
        if (tu_context_create(&owner, 0U, &handles[created]) != TU_UAPI_OK)
            goto done;
    for (u32 index = 1U; index < TU_CURRENT_STACK_LIMIT; ++index)
        tu_task_current_remove_top(&owner, old);
    if (tu_context_acquire(&owner, old, &held) != TU_UAPI_OK ||
        tu_context_destroy(&owner, old) != TU_UAPI_BUSY ||
        owner.current_depth != 1U ||
        tu_task_current_get(&owner, &current) != TU_UAPI_OK ||
        current != old)
        goto done;
    tu_context_put(held);
    held = NULL;
    if (tu_context_destroy(&owner, old) != TU_UAPI_OK ||
        owner.current_depth != 0U ||
        tu_task_current_get(&owner, &current) != TU_UAPI_OK ||
        current != 0)
        goto done;
    old = 0;
    for (u32 index = 0; index < created; ++index) {
        if (tu_context_destroy(&owner, handles[index]) != TU_UAPI_OK)
            goto done;
        handles[index] = 0;
    }
    result = 0;
done:
    if (held)
        tu_context_put(held);
    tu_task_release(&owner);
    return result;
}

int tu_test_unit27(void)
{
    if (tu_run_user_unit(27U) != 0 ||
        tu_u18_check_kernel_current() != 0)
        return -1;
    tu_puts("TU U27 CHECK Task current stack, rollback and owner isolation\n");
    return 0;
}

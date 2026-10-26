#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "module.h"
#include "pool.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"

#define U30_PAGE 65536ULL
#define U30_WORDS 32U

extern const u8 tu_gpu_stream_add_start[];
extern const u8 tu_gpu_stream_add_end[];

typedef struct TuU21Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 context_a;
    u64 context_b;
    u64 bo_a[3];
    u64 va_a[3];
    u64 bo_b[2];
    u64 va_b[2];
    u64 module_b;
    u64 context_other;
    u64 bo_other;
    u32 other_card;
    u64 module_a;
    u64 function_a;
    u64 stream_a;
    u32 card;
    u32 expected[U30_WORDS];
} TuU21Fixture;

static TuU21Fixture tu_u21_fixture;

static int fail(const char *phase, u32 card, int status)
{
    tu_puts("TU U30 FAIL phase=");
    tu_puts(phase);
    tu_puts(" card/status=");
    tu_print_dec(card);
    tu_puts("/");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int transfer(TuU21Fixture *fixture, u64 context, u64 bo,
                    bool from_vram)
{
    TuBoTransfer token = {0};
    int status = tu_bo_transfer_begin(&fixture->owner, context, bo, 0,
                                      fixture->bounce.phys_addr,
                                      U30_WORDS * sizeof(u32),
                                      from_vram, &token);

    if (status != TU_UAPI_OK)
        return fail("transfer-begin", fixture->card, status);
    status = tu_bo_transfer_wait(&token);
    if (!token.quiet)
        return fail("transfer-not-quiet", fixture->card, status);
    tu_bo_transfer_end(&token);
    return status == TU_UAPI_OK ? 0 :
           fail("transfer-wait", fixture->card, status);
}

static int setup_a(TuU21Fixture *fixture)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 image_bytes = (u32)(tu_gpu_stream_add_end - tu_gpu_stream_add_start);
    int status;

    if (!image_bytes || image_bytes > TU_MODULE_IMAGE_MAX ||
        (image_bytes & 3U))
        return fail("image-size", fixture->card, -1);
    status = tu_context_create(&fixture->owner, fixture->card,
                               &fixture->context_a);
    if (status != TU_UAPI_OK)
        return fail("context-a", fixture->card, status);
    for (u32 i = 0; i < 3U; ++i) {
        fixture->va_a[i] = 0x40000ULL + (u64)i * U30_PAGE;
        status = tu_bo_create(&fixture->owner, fixture->context_a,
                              U30_PAGE, &fixture->bo_a[i]);
        if (status != TU_UAPI_OK)
            return fail("bo-a", fixture->card, status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context_a,
                                  fixture->va_a[i], U30_PAGE,
                                  &fixture->va_a[i]);
        if (status != TU_UAPI_OK)
            return fail("va-a", fixture->card, status);
        status = tu_gpu_vm_map(&fixture->owner, fixture->context_a,
                               fixture->va_a[i], fixture->bo_a[i], 0,
                               U30_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W);
        if (status != TU_UAPI_OK)
            return fail("map-a", fixture->card, status);
    }
    status = tu_module_load(&fixture->owner, fixture->context_a,
                            tu_gpu_stream_add_start, image_bytes, 12U, 0U,
                            &fixture->module_a);
    if (status != TU_UAPI_OK)
        return fail("module-a", fixture->card, status);
    status = tu_module_function_get(&fixture->owner, fixture->module_a,
                                     main_name, &fixture->function_a);
    if (status != TU_UAPI_OK)
        return fail("function-a", fixture->card, status);
    status = tu_stream_create(&fixture->owner, fixture->context_a,
                              &fixture->stream_a);
    if (status != TU_UAPI_OK)
        return fail("stream-a", fixture->card, status);
    for (u32 lane = 0; lane < U30_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] =
            2000U * fixture->card + 3U * lane;
    if (transfer(fixture, fixture->context_a, fixture->bo_a[0], false))
        return -1;
    for (u32 lane = 0; lane < U30_WORDS; ++lane) {
        u32 second = 17U * fixture->card + 5U * lane;

        fixture->expected[lane] = 2000U * fixture->card + 3U * lane + second;
        ((u32 *)fixture->bounce.cpu_addr)[lane] = second;
    }
    return transfer(fixture, fixture->context_a, fixture->bo_a[1], false);
}

static int setup_b(TuU21Fixture *fixture)
{
    int status = tu_context_create(&fixture->owner, fixture->card,
                                    &fixture->context_b);

    if (status != TU_UAPI_OK)
        return fail("context-b", fixture->card, status);
    for (u32 i = 0; i < 2U; ++i) {
        fixture->va_b[i] = 0x90000ULL + (u64)i * U30_PAGE;
        status = tu_bo_create(&fixture->owner, fixture->context_b,
                              U30_PAGE, &fixture->bo_b[i]);
        if (status != TU_UAPI_OK)
            return fail("bo-b", fixture->card, status);
        status = tu_gpuva_reserve(&fixture->owner, fixture->context_b,
                                  fixture->va_b[i], U30_PAGE,
                                  &fixture->va_b[i]);
        if (status != TU_UAPI_OK)
            return fail("va-b", fixture->card, status);
    }
    status = tu_gpu_vm_map(&fixture->owner, fixture->context_b,
                           fixture->va_b[0], fixture->bo_b[0], 0,
                           U30_PAGE, TU_VM_ACCESS_R | TU_VM_ACCESS_W);
    if (status != TU_UAPI_OK)
        return fail("map-b", fixture->card, status);
    for (u32 lane = 0; lane < U30_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] =
            0x21000000U + 17U * fixture->card + lane;
    if (transfer(fixture, fixture->context_b, fixture->bo_b[0], false))
        return -1;
    status = tu_module_load(&fixture->owner, fixture->context_b,
                            tu_gpu_stream_add_start,
                            (u32)(tu_gpu_stream_add_end -
                                   tu_gpu_stream_add_start),
                            12U, 0U, &fixture->module_b);
    if (status != TU_UAPI_OK)
        return fail("module-b", fixture->card, status);
    if (tu_device_count > 1U) {
        fixture->other_card = (fixture->card + 1U) % tu_device_count;
        status = tu_context_create(&fixture->owner, fixture->other_card,
                                   &fixture->context_other);
        if (status != TU_UAPI_OK)
            return fail("other-context", fixture->card, status);
        status = tu_bo_create(&fixture->owner, fixture->context_other,
                              U30_PAGE, &fixture->bo_other);
        if (status != TU_UAPI_OK)
            return fail("other-bo", fixture->card, status);
    }
    return 0;
}

static int active_free_cancel_window(TuU21Fixture *fixture)
{
    const u32 args[3] = {(u32)fixture->va_a[0],
                         (u32)fixture->va_a[1],
                         (u32)fixture->va_a[2]};
    TuPoolFreeAsync request = {0};
    u64 pool = 0, block = 0, bo = 0, offset = 0, va = 0;
    int status = TU_UAPI_NOT_READY;

    if (tu_pool_create(&fixture->owner, fixture->context_a,
                       TU_POOL_BLOCK_BYTES, &pool) != TU_UAPI_OK ||
        tu_pool_alloc(&fixture->owner, pool, TU_POOL_BLOCK_BYTES,
                      &block, &bo, &offset, &va) != TU_UAPI_OK)
        return fail("active-free-pool", fixture->card, -1);
    for (u32 lane = 0; lane < U30_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = ~fixture->expected[lane];
    if (transfer(fixture, fixture->context_a, fixture->bo_a[2], false))
        return -1;
    request.header.version = TU_UAPI_VERSION;
    request.header.size = sizeof(request);
    request.context = fixture->context_a;
    request.stream = fixture->stream_a;
    request.pool = pool;
    request.block = block;
    if (tu_stream_launch_async(&fixture->owner, fixture->context_a,
                               fixture->stream_a, fixture->function_a,
                               args, sizeof(args), 1U, 32U, 0U) !=
            TU_UAPI_OK ||
        tu_stream_pool_free_async(&fixture->owner, &request) != TU_UAPI_OK)
        return fail("active-free-accept", fixture->card, -1);
    if (tu_stream_progress() != TU_UAPI_OK ||
        tu_stream_cancel_queued(&fixture->owner, fixture->stream_a) !=
            TU_UAPI_OK)
        return fail("active-free-cancel", fixture->card, -1);
    if (tu_stream_wait_result(&fixture->owner, fixture->stream_a, 1U) !=
            TU_UAPI_NOT_READY ||
        tu_stream_wait_result(&fixture->owner, fixture->stream_a, 2U) !=
            TU_UAPI_NOT_READY ||
        tu_stream_query(&fixture->owner, fixture->stream_a) !=
            TU_UAPI_NOT_READY ||
        !tu_stream_device_busy(fixture->card))
        return fail("active-free-pending", fixture->card, -1);
    for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
        status = tu_stream_wait_result(&fixture->owner,
                                        fixture->stream_a, 2U);
        if (status == TU_UAPI_CANCELLED)
            break;
        if (status != TU_UAPI_NOT_READY ||
            tu_stream_progress() != TU_UAPI_OK)
            return fail("active-free-progress", fixture->card, status);
    }
    if (status != TU_UAPI_CANCELLED ||
        tu_stream_wait_result(&fixture->owner, fixture->stream_a, 1U) !=
            TU_UAPI_OK ||
        tu_stream_wait_result(&fixture->owner, fixture->stream_a, 2U) !=
            TU_UAPI_CANCELLED ||
        tu_stream_query(&fixture->owner, fixture->stream_a) !=
            TU_UAPI_CANCELLED ||
        tu_stream_device_busy(fixture->card))
        return fail("active-free-terminal", fixture->card, status);
    memset(fixture->bounce.cpu_addr, 0, U30_WORDS * sizeof(u32));
    if (transfer(fixture, fixture->context_a, fixture->bo_a[2], true))
        return -1;
    for (u32 lane = 0; lane < U30_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] != fixture->expected[lane])
            return fail("active-free-value", fixture->card, -1);
    if (tu_pool_free(&fixture->owner, pool, block) != TU_UAPI_OK ||
        tu_pool_destroy(&fixture->owner, pool) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, fixture->stream_a) !=
            TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context_a,
                          &fixture->stream_a) != TU_UAPI_OK)
        return fail("active-free-cleanup", fixture->card, -1);
    return 0;
}

static int capacity_window(TuU21Fixture *fixture)
{
    const u32 args[3] = {(u32)fixture->va_a[0],
                         (u32)fixture->va_a[1],
                         (u32)fixture->va_a[2]};
    u64 free_before = tu_bo_free_bytes(fixture->card);
    int status;

    for (u32 i = 0; i < TU_STREAM_FIFO_CAPACITY; ++i)
        if (tu_stream_launch_async(&fixture->owner, fixture->context_a,
                                    fixture->stream_a, fixture->function_a,
                                    args, sizeof(args), 1U, 32U, 0U) !=
            TU_UAPI_OK)
            return fail("fifo-accept", fixture->card, -1);
    if (tu_stream_launch_async(&fixture->owner, fixture->context_a,
                                fixture->stream_a, fixture->function_a,
                                args, sizeof(args), 1U, 32U, 0U) !=
            TU_UAPI_BUSY ||
        tu_stream_query(&fixture->owner,
                         fixture->stream_a) != TU_UAPI_NOT_READY ||
        tu_bo_free_bytes(fixture->card) != free_before)
        return fail("fifo-fifth-busy", fixture->card, -1);
    for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream_a);
        if (status == TU_UAPI_OK)
            break;
        if (status != TU_UAPI_NOT_READY ||
            tu_stream_progress() != TU_UAPI_OK)
            return fail("fifo-progress", fixture->card, status);
    }
    if (tu_stream_query(&fixture->owner,
                         fixture->stream_a) != TU_UAPI_OK ||
        tu_stream_device_busy(fixture->card) ||
        tu_bo_free_bytes(fixture->card) != free_before)
        return fail("fifo-terminal", fixture->card, -1);
    memset(fixture->bounce.cpu_addr, 0, U30_WORDS * sizeof(u32));
    if (transfer(fixture, fixture->context_a, fixture->bo_a[2], true))
        return -1;
    for (u32 lane = 0; lane < U30_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] != fixture->expected[lane])
            return fail("fifo-value", fixture->card, -1);
    if (tu_stream_launch_async(&fixture->owner, fixture->context_a,
                                fixture->stream_a, fixture->function_a,
                                args, sizeof(args), 1U, 32U, 0U) !=
        TU_UAPI_OK)
        return fail("fifo-slot-reused", fixture->card, -1);
    for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream_a);
        if (status == TU_UAPI_OK)
            break;
        if (status != TU_UAPI_NOT_READY ||
            tu_stream_progress() != TU_UAPI_OK)
            return fail("fifo-reuse-progress", fixture->card, status);
    }
    return tu_stream_query(&fixture->owner,
                           fixture->stream_a) == TU_UAPI_OK ? 0 :
           fail("fifo-reuse-terminal", fixture->card, -1);
}

static int busy_window(TuU21Fixture *fixture)
{
    volatile u32 *regs = (volatile u32 *)tu_devices[fixture->card].bar[0].addr;
    const u32 args[3] = {(u32)fixture->va_a[0],
                         (u32)fixture->va_a[1],
                         (u32)fixture->va_a[2]};
    u32 head, tail, generation;
    u64 free_before, rejected_bo = 0, rejected_module = 0;
    TuBoTransfer transfer_token = {0};
    TuVmBindOp protect = {0};
    int status;

    protect.operation = TU_VM_BIND_PROTECT;
    protect.permissions = TU_VM_ACCESS_R;
    protect.address = fixture->va_b[0];
    protect.bytes = U30_PAGE;

    status = tu_stream_launch_async(&fixture->owner, fixture->context_a,
                                    fixture->stream_a, fixture->function_a,
                                    args, sizeof(args), 1U, 32U, 0U);
    if (status != TU_UAPI_OK ||
        !tu_stream_device_busy(fixture->card) ||
        tu_stream_query(&fixture->owner,
                         fixture->stream_a) != TU_UAPI_NOT_READY ||
        tu_stream_query(&fixture->foreign,
                         fixture->stream_a) != TU_UAPI_STALE ||
        tu_stream_destroy(&fixture->foreign,
                           fixture->stream_a) != TU_UAPI_STALE)
        return fail("accepted-job", fixture->card, status);
    head = regs[GPGPU_REG_RING_HEAD / sizeof(u32)];
    tail = regs[GPGPU_REG_RING_TAIL / sizeof(u32)];
    generation = regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    free_before = tu_bo_free_bytes(fixture->card);
    if (tu_bo_create(&fixture->owner, fixture->context_b,
                     U30_PAGE, &rejected_bo) != TU_UAPI_BUSY ||
        rejected_bo ||
        tu_bo_transfer_begin(&fixture->owner, fixture->context_b,
                              fixture->bo_b[0], 0,
                              fixture->bounce.phys_addr,
                              sizeof(u32), false,
                              &transfer_token) != TU_UAPI_BUSY ||
        transfer_token.submitted ||
        tu_gpu_vm_map(&fixture->owner, fixture->context_b,
                       fixture->va_b[1], fixture->bo_b[1], 0, U30_PAGE,
                       TU_VM_ACCESS_R | TU_VM_ACCESS_W) != TU_UAPI_BUSY ||
        tu_gpu_vm_unmap(&fixture->owner, fixture->context_b,
                         fixture->va_b[0], U30_PAGE) != TU_UAPI_BUSY ||
        tu_gpu_vm_bind(&fixture->owner, fixture->context_b,
                        &protect, 1U) != TU_UAPI_BUSY ||
        tu_module_load(&fixture->owner, fixture->context_b,
                        tu_gpu_stream_add_start,
                        (u32)(tu_gpu_stream_add_end -
                               tu_gpu_stream_add_start),
                        12U, 0U, &rejected_module) != TU_UAPI_BUSY ||
        rejected_module ||
        tu_module_unload(&fixture->owner,
                          fixture->module_b) != TU_UAPI_BUSY ||
        tu_stream_destroy(&fixture->owner,
                           fixture->stream_a) != TU_UAPI_BUSY ||
        tu_module_unload(&fixture->owner,
                          fixture->module_a) != TU_UAPI_BUSY ||
        regs[GPGPU_REG_RING_HEAD / sizeof(u32)] != head ||
        regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
        regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation ||
        tu_bo_free_bytes(fixture->card) != free_before)
        return fail("busy-no-side-effects", fixture->card, -1);
    if (fixture->context_other) {
        for (u32 lane = 0; lane < U30_WORDS; ++lane)
            ((u32 *)fixture->bounce.cpu_addr)[lane] =
                0x21010000U + fixture->other_card + lane;
        if (transfer(fixture, fixture->context_other,
                     fixture->bo_other, false))
            return -1;
        memset(fixture->bounce.cpu_addr, 0, U30_WORDS * sizeof(u32));
        if (transfer(fixture, fixture->context_other,
                     fixture->bo_other, true))
            return -1;
        for (u32 lane = 0; lane < U30_WORDS; ++lane)
            if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
                0x21010000U + fixture->other_card + lane)
                return fail("other-card-value", fixture->card, -1);
        if (regs[GPGPU_REG_RING_HEAD / sizeof(u32)] != head ||
            regs[GPGPU_REG_RING_TAIL / sizeof(u32)] != tail ||
            regs[GPGPU_REG_RESET_GENERATION / sizeof(u32)] != generation ||
            tu_bo_free_bytes(fixture->card) != free_before)
            return fail("other-card-isolation", fixture->card, -1);
    }
    for (u32 attempt = 0; attempt < 20000000U; ++attempt) {
        status = tu_stream_query(&fixture->owner, fixture->stream_a);
        if (status == TU_UAPI_OK)
            break;
        if (status != TU_UAPI_NOT_READY ||
            tu_stream_progress() != TU_UAPI_OK)
            return fail("stream-progress", fixture->card, status);
    }
    if (tu_stream_query(&fixture->owner,
                         fixture->stream_a) != TU_UAPI_OK ||
        tu_stream_device_busy(fixture->card))
        return fail("stream-terminal", fixture->card, -1);
    memset(fixture->bounce.cpu_addr, 0, U30_WORDS * sizeof(u32));
    if (transfer(fixture, fixture->context_a, fixture->bo_a[2], true))
        return -1;
    for (u32 lane = 0; lane < U30_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] != fixture->expected[lane])
            return fail("stream-value", fixture->card, -1);
    memset(fixture->bounce.cpu_addr, 0, U30_WORDS * sizeof(u32));
    if (transfer(fixture, fixture->context_b, fixture->bo_b[0], true))
        return -1;
    for (u32 lane = 0; lane < U30_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] !=
            0x21000000U + 17U * fixture->card + lane)
            return fail("peer-old-value", fixture->card, -1);
    status = tu_gpu_vm_map(&fixture->owner, fixture->context_b,
                           fixture->va_b[1], fixture->bo_b[1], 0, U30_PAGE,
                           TU_VM_ACCESS_R | TU_VM_ACCESS_W);
    if (status != TU_UAPI_OK ||
        tu_gpu_vm_bind(&fixture->owner, fixture->context_b,
                        &protect, 1U) != TU_UAPI_OK ||
        tu_bo_create(&fixture->owner, fixture->context_b,
                     U30_PAGE, &rejected_bo) != TU_UAPI_OK ||
        !rejected_bo ||
        tu_module_load(&fixture->owner, fixture->context_b,
                        tu_gpu_stream_add_start,
                        (u32)(tu_gpu_stream_add_end -
                               tu_gpu_stream_add_start),
                        12U, 0U, &rejected_module) != TU_UAPI_OK ||
        !rejected_module)
        return fail("busy-retry", fixture->card, status);
    for (u32 lane = 0; lane < U30_WORDS; ++lane)
        ((u32 *)fixture->bounce.cpu_addr)[lane] = 0x21000000U + lane;
    if (transfer(fixture, fixture->context_b, fixture->bo_b[0], false))
        return -1;
    memset(fixture->bounce.cpu_addr, 0, U30_WORDS * sizeof(u32));
    if (transfer(fixture, fixture->context_b, fixture->bo_b[0], true))
        return -1;
    for (u32 lane = 0; lane < U30_WORDS; ++lane)
        if (((u32 *)fixture->bounce.cpu_addr)[lane] != 0x21000000U + lane)
            return fail("peer-dma-value", fixture->card, -1);
    if (tu_module_unload(&fixture->owner,
                          rejected_module) != TU_UAPI_OK ||
        tu_module_unload(&fixture->owner,
                          fixture->module_b) != TU_UAPI_OK ||
        tu_bo_destroy(&fixture->owner, fixture->context_b,
                       rejected_bo) != TU_UAPI_OK)
        return fail("peer-module-cleanup", fixture->card, -1);
    for (u32 i = 0; i < 2U; ++i)
        if (tu_gpu_vm_unmap(&fixture->owner, fixture->context_b,
                            fixture->va_b[i], U30_PAGE) != TU_UAPI_OK ||
            tu_gpuva_release(&fixture->owner, fixture->context_b,
                              fixture->va_b[i], U30_PAGE) != TU_UAPI_OK ||
            tu_bo_destroy(&fixture->owner, fixture->context_b,
                           fixture->bo_b[i]) != TU_UAPI_OK)
            return fail("peer-buffer-cleanup", fixture->card, -1);
    if (fixture->context_other &&
        (tu_bo_destroy(&fixture->owner, fixture->context_other,
                       fixture->bo_other) != TU_UAPI_OK ||
         tu_context_destroy(&fixture->owner,
                             fixture->context_other) != TU_UAPI_OK))
        return fail("other-card-cleanup", fixture->card, -1);
    if (tu_context_destroy(&fixture->owner,
                            fixture->context_b) != TU_UAPI_OK)
        return fail("peer-cleanup", fixture->card, -1);
    if (capacity_window(fixture))
        return -1;
    if (tu_stream_destroy(&fixture->owner,
                           fixture->stream_a) != TU_UAPI_OK ||
        tu_module_unload(&fixture->owner,
                          fixture->module_a) != TU_UAPI_OK)
        return fail("owner-cleanup", fixture->card, -1);
    for (u32 i = 0; i < 3U; ++i)
        if (tu_gpu_vm_unmap(&fixture->owner, fixture->context_a,
                            fixture->va_a[i], U30_PAGE) != TU_UAPI_OK ||
            tu_gpuva_release(&fixture->owner, fixture->context_a,
                              fixture->va_a[i], U30_PAGE) != TU_UAPI_OK ||
            tu_bo_destroy(&fixture->owner, fixture->context_a,
                           fixture->bo_a[i]) != TU_UAPI_OK)
            return fail("owner-buffer-cleanup", fixture->card, -1);
    if (tu_context_destroy(&fixture->owner,
                            fixture->context_a) != TU_UAPI_OK)
        return fail("owner-context-cleanup", fixture->card, -1);
    return 0;
}

static int one_card(u32 card)
{
    TuU21Fixture *fixture = &tu_u21_fixture;
    int status;

    memset(fixture, 0, sizeof(*fixture));
    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x2100U + card;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = 0x2200U + card;
    fixture->card = card;
    if (dma_alloc_pages(0, &fixture->bounce) != 0)
        return fail("bounce", card, -1);
    status = setup_a(fixture);
    if (status == 0)
        status = setup_b(fixture);
    if (status == 0)
        status = active_free_cancel_window(fixture);
    if (status == 0)
        status = busy_window(fixture);
    if (status != 0)
        return -1; /* Never free potentially unquiet resources on failure. */
    dma_free_pages(&fixture->bounce);
    tu_task_release(&fixture->owner);
    tu_task_release(&fixture->foreign);
    return 0;
}

int tu_test_unit30(void)
{
    if (tu_run_user_unit(30U) != 0)
        return -1;
    if (!tu_task_gpu_wait_count() || !tu_task_gpu_idle_wfi_count())
        return fail("wait-wfi-evidence", 0U, -1);
    for (u32 card = 0; card < tu_device_count; ++card)
        if (one_card(card) != 0)
            return -1;
    tu_puts("TU U30 CHECK streams FIFO, WAIT_GPU and card busy guard\n");
    return 0;
}

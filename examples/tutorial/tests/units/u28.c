#include "bo.h"
#include "event.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "module.h"
#include "pin.h"
#include "stream.h"
#include "task.h"
#include "tu_contract.h"
#include <rvos/mmio.h>

#define U28_PAGE 4096U
#define U28_GPU_PAGE 65536ULL
#define U28_WORDS 32U
#define U28_LIMIT 20000000U
#define U28_HOST_VA 0x700000ULL

extern const u8 tu_gpu_module_add_start[], tu_gpu_module_add_end[];

typedef struct TuU28Fixture {
    TuTask owner;
    TuTask foreign;
    DmaBuffer bounce;
    u64 physical[3];
    u64 context;
    u64 bo[3];
    u64 va[3];
    u64 pin[3];
    u64 module;
    u64 function;
    u64 p, q, e, f;
} TuU28Fixture;

static TuU28Fixture tu_u28;

static int fail(const char *phase, int status)
{
    tu_puts("TU U28 FAIL phase=");
    tu_puts(phase);
    tu_puts(" status=");
    tu_print_hex((u64)(long)status);
    tu_puts("\n");
    return -1;
}

static int host_pages(TuU28Fixture *fixture)
{
    u64 root = 0;

    fixture->owner.slot = 0U;
    fixture->owner.generation = 0x3000U;
    fixture->foreign.slot = 1U;
    fixture->foreign.generation = 0x3001U;
    if (tu_task_allocate_page(&fixture->owner, TU_PAGE_TABLE, &root) != 0)
        return fail("host-root", -1);
    fixture->owner.user_table.root_ppn.value = root >> PAGE_SIZE_BITS;
    for (u32 index = 0; index < 3U; ++index) {
        if (tu_task_allocate_page(&fixture->owner, TU_PAGE_USER,
                                  &fixture->physical[index]) != 0 ||
            tu_task_map_page(&fixture->owner,
                             U28_HOST_VA + (u64)index * U28_PAGE,
                             fixture->physical[index],
                             PTE_U | PTE_R | PTE_W) != 0)
            return fail("host-map", (int)index);
        memset((void *)fixture->physical[index],
               index == 2U ? 0xa5 : 0, U28_PAGE);
    }
    for (u32 lane = 0; lane < U28_WORDS; ++lane) {
        ((u32 *)fixture->physical[0])[lane] = 300U + 3U * lane;
        ((u32 *)fixture->physical[1])[lane] = 31U + 5U * lane;
    }
    return 0;
}

static int setup(TuU28Fixture *fixture)
{
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    u32 image_bytes = (u32)(tu_gpu_module_add_end -
                             tu_gpu_module_add_start);

    if (host_pages(fixture) ||
        dma_alloc_pages(0, &fixture->bounce) != 0 ||
        tu_context_create(&fixture->owner, 0U,
                           &fixture->context) != TU_UAPI_OK)
        return fail("setup-base", -1);
    for (u32 index = 0; index < 3U; ++index) {
        fixture->va[index] = 0x40000ULL + (u64)index * U28_GPU_PAGE;
        if (tu_bo_create(&fixture->owner, fixture->context,
                          U28_GPU_PAGE, &fixture->bo[index]) != TU_UAPI_OK ||
            tu_gpuva_reserve(&fixture->owner, fixture->context,
                              fixture->va[index], U28_GPU_PAGE,
                              &fixture->va[index]) != TU_UAPI_OK ||
            tu_gpu_vm_map(&fixture->owner, fixture->context,
                           fixture->va[index], fixture->bo[index], 0,
                           U28_GPU_PAGE,
                           TU_VM_ACCESS_R | TU_VM_ACCESS_W) != TU_UAPI_OK ||
            tu_pin_register(&fixture->owner,
                             U28_HOST_VA + (u64)index * U28_PAGE,
                             U28_PAGE,
                             index == 2U ? TU_HOST_ACCESS_READ |
                                           TU_HOST_ACCESS_WRITE :
                             TU_HOST_ACCESS_READ,
                             &fixture->pin[index]) != TU_UAPI_OK)
            return fail("setup-mapped", (int)index);
    }
    if (!image_bytes || image_bytes > TU_MODULE_IMAGE_MAX ||
        (image_bytes & 3U) ||
        tu_module_load(&fixture->owner, fixture->context,
                        tu_gpu_module_add_start, image_bytes,
                        12U, 0U, &fixture->module) != TU_UAPI_OK ||
        tu_module_function_get(&fixture->owner, fixture->module,
                                main_name, &fixture->function) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->p) != TU_UAPI_OK ||
        tu_stream_create(&fixture->owner, fixture->context,
                          &fixture->q) != TU_UAPI_OK ||
        tu_event_create(&fixture->owner, fixture->context,
                         &fixture->e) != TU_UAPI_OK ||
        tu_event_create(&fixture->owner, fixture->context,
                         &fixture->f) != TU_UAPI_OK)
        return fail("setup-work", -1);
    return 0;
}

static int queue_copy(TuU28Fixture *fixture, u32 index, u32 direction)
{
    TuCopyAsync request = {0};

    request.context = fixture->context;
    request.stream = fixture->p;
    request.pin = fixture->pin[index];
    request.bo = fixture->bo[index];
    request.bytes = U28_WORDS * sizeof(u32);
    request.direction = direction;
    return tu_stream_copy_async(&fixture->owner, &request);
}

static u64 counter(volatile u32 *mmio, u32 low, u32 high)
{
    u32 first, last, part;

    do {
        first = mmio[high / sizeof(u32)];
        part = mmio[low / sizeof(u32)];
        last = mmio[high / sizeof(u32)];
    } while (first != last);
    return (u64)part | ((u64)last << 32);
}

static int trace(u32 address, u32 engine, u32 generation,
                 TuEngineTrace *out)
{
    volatile u32 *mmio =
        (volatile u32 *)tu_devices[0].bar[0].addr;
    u32 words[TU_ENGINE_TRACE_BYTES / sizeof(u32)];
    u64 first, last;

    first = counter(mmio, address, address + 4U);
    if (!first || (first & 1U))
        return TU_UAPI_NOT_READY;
    mmio_acquire();
    for (u32 i = 0; i < TU_ENGINE_TRACE_BYTES / sizeof(u32); ++i)
        words[i] = mmio[address / sizeof(u32) + i];
    mmio_acquire();
    last = counter(mmio, address, address + 4U);
    if (first != last ||
        ((u64)words[0] | ((u64)words[1] << 32)) != first)
        return TU_UAPI_NOT_READY;
    out->stamp = first;
    out->reset_generation = words[2];
    out->engine = words[3];
    out->engine_seq = (u64)words[4] | ((u64)words[5] << 32);
    out->global_seq = (u64)words[6] | ((u64)words[7] << 32);
    out->begin_ns = (u64)words[8] | ((u64)words[9] << 32);
    out->end_ns = (u64)words[10] | ((u64)words[11] << 32);
    out->status = words[12];
    if (out->reset_generation != generation || out->engine != engine ||
        out->status != TU_ENGINE_TRACE_DONE ||
        words[13] || words[14] || words[15])
        return TU_UAPI_STALE;
    return TU_UAPI_OK;
}

static int progress_event(TuU28Fixture *fixture, u64 event)
{
    int status = TU_UAPI_NOT_READY;

    for (u32 attempt = 0; attempt < U28_LIMIT; ++attempt) {
        status = tu_event_query(&fixture->owner, event);
        if (status != TU_UAPI_NOT_READY)
            break;
        if (tu_stream_progress() != TU_UAPI_OK)
            return fail("progress", -1);
    }
    return status == TU_UAPI_OK ? 0 : fail("event-result", status);
}

static int dependency(TuU28Fixture *fixture)
{
    volatile u32 *mmio =
        (volatile u32 *)tu_devices[0].bar[0].addr;
    u32 params[3] = {(u32)fixture->va[0], (u32)fixture->va[1],
                     (u32)fixture->va[2]};
    TuEngineTrace compute = {0}, copy = {0};
    u64 before = counter(mmio, TU_REG_COMPUTE_ACCEPTED_LO,
                         TU_REG_COMPUTE_ACCEPTED_HI);
    u32 generation = mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];

    if (queue_copy(fixture, 0U, TU_BO_COPY_H2D) != TU_UAPI_OK ||
        queue_copy(fixture, 1U, TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, fixture->e,
                         fixture->p) != TU_UAPI_OK ||
        tu_event_stream_wait(&fixture->owner, fixture->e,
                              fixture->q) != TU_UAPI_OK ||
        tu_stream_launch_async(&fixture->owner, fixture->context,
                                fixture->q, fixture->function, params,
                                sizeof(params), 1U, U28_WORDS,
                                0U) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, fixture->f,
                         fixture->q) != TU_UAPI_OK ||
        tu_event_query(&fixture->owner, fixture->e) != TU_UAPI_NOT_READY ||
        tu_event_query(&fixture->owner, fixture->f) != TU_UAPI_NOT_READY ||
        tu_stream_query(&fixture->owner, fixture->q) != TU_UAPI_NOT_READY ||
        counter(mmio, TU_REG_COMPUTE_ACCEPTED_LO,
                TU_REG_COMPUTE_ACCEPTED_HI) != before)
        return fail("queued-dependency", -1);
    if (tu_stream_progress() != TU_UAPI_OK ||
        counter(mmio, TU_REG_COMPUTE_ACCEPTED_LO,
                TU_REG_COMPUTE_ACCEPTED_HI) != before)
        return fail("copy-before-kernel", -1);
    if (tu_event_stream_wait(&fixture->owner, fixture->f,
                              fixture->p) != TU_UAPI_OK ||
        progress_event(fixture, fixture->f) ||
        counter(mmio, TU_REG_COMPUTE_ACCEPTED_LO,
                TU_REG_COMPUTE_ACCEPTED_HI) != before + 1U ||
        trace(TU_REG_COMPUTE_TRACE, TU_ENGINE_COMPUTE,
              generation, &compute) != TU_UAPI_OK ||
        compute.engine_seq != before + 1U ||
        !compute.begin_ns || compute.end_ns <= compute.begin_ns)
        return fail("compute-terminal", -1);
    if (queue_copy(fixture, 2U, TU_BO_COPY_D2H) != TU_UAPI_OK ||
        tu_event_record(&fixture->owner, fixture->e,
                         fixture->p) != TU_UAPI_OK ||
        progress_event(fixture, fixture->e) ||
        tu_stream_query(&fixture->owner, fixture->p) != TU_UAPI_OK ||
        tu_stream_query(&fixture->owner, fixture->q) != TU_UAPI_OK ||
        trace(TU_REG_COPY_TRACE, TU_ENGINE_COPY,
              generation, &copy) != TU_UAPI_OK ||
        !copy.begin_ns || copy.end_ns <= copy.begin_ns ||
        copy.begin_ns < compute.end_ns)
        return fail("copy-after-compute", -1);
    for (u32 lane = 0; lane < U28_WORDS; ++lane)
        if (((u32 *)fixture->physical[2])[lane] !=
            ((u32 *)fixture->physical[0])[lane] +
            ((u32 *)fixture->physical[1])[lane])
            return fail("numeric", (int)lane);
    for (u32 byte = U28_WORDS * sizeof(u32); byte < U28_PAGE; ++byte)
        if (((u8 *)fixture->physical[2])[byte] != 0xa5U)
            return fail("host-guard", (int)byte);
    return 0;
}

static int cleanup(TuU28Fixture *fixture)
{
    if (tu_event_destroy(&fixture->owner, fixture->e) != TU_UAPI_OK ||
        tu_event_destroy(&fixture->owner, fixture->f) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, fixture->p) != TU_UAPI_OK ||
        tu_stream_destroy(&fixture->owner, fixture->q) != TU_UAPI_OK ||
        tu_module_unload(&fixture->owner,
                          fixture->module) != TU_UAPI_OK)
        return fail("cleanup-jobs", -1);
    for (u32 index = 0; index < 3U; ++index) {
        if (tu_pin_unregister(&fixture->owner,
                               fixture->pin[index]) != TU_UAPI_OK ||
            tu_gpu_vm_unmap(&fixture->owner, fixture->context,
                             fixture->va[index], U28_GPU_PAGE) != TU_UAPI_OK ||
            tu_gpuva_release(&fixture->owner, fixture->context,
                              fixture->va[index], U28_GPU_PAGE) != TU_UAPI_OK ||
            tu_bo_destroy(&fixture->owner, fixture->context,
                           fixture->bo[index]) != TU_UAPI_OK)
            return fail("cleanup-resource", (int)index);
    }
    if (tu_context_destroy(&fixture->owner,
                            fixture->context) != TU_UAPI_OK)
        return fail("cleanup-context", -1);
    for (u32 index = 0; index < fixture->owner.page_count; ++index)
        if (fixture->owner.pin_refs[index])
            return fail("cleanup-pin-ref", (int)index);
    tu_task_release(&fixture->owner);
    dma_free_pages(&fixture->bounce);
    return 0;
}

int tu_test_unit28(void)
{
    TuU28Fixture *fixture = &tu_u28;
    u64 before[TU_CARD_COUNT];
    u32 generation[TU_CARD_COUNT];

    if (!tu_device_count || tu_device_count > TU_CARD_COUNT)
        return fail("device-count", (int)tu_device_count);
    for (u32 card = 0; card < tu_device_count; ++card) {
        volatile u32 *mmio =
            (volatile u32 *)tu_devices[card].bar[0].addr;

        before[card] = tu_bo_free_bytes(card);
        generation[card] =
            mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)];
    }
    if (tu_run_user_unit(28U) != 0)
        return fail("user", -1);
    for (u32 card = 0; card < tu_device_count; ++card) {
        volatile u32 *mmio =
            (volatile u32 *)tu_devices[card].bar[0].addr;

        if (tu_bo_free_bytes(card) != before[card] ||
            mmio[GPGPU_REG_RESET_GENERATION / sizeof(u32)] !=
                generation[card])
            return fail("user-cleanup", (int)card);
    }
    if (setup(fixture) ||
        tu_event_destroy(&fixture->foreign,
                          fixture->e) != TU_UAPI_STALE ||
        tu_stream_query(&fixture->foreign,
                         fixture->p) != TU_UAPI_STALE ||
        dependency(fixture) || cleanup(fixture))
        return -1;
    if (tu_bo_free_bytes(0U) != before[0U])
        return fail("fixed-free-bytes", -1);
    tu_puts("TU U28 CHECK runtime=1 snapshot=1 copy-compute-copy=1 guards=1\n");
    return 0;
}

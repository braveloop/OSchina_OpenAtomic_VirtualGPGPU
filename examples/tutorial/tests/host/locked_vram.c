/* Isolated QEMU unit fixture. Link the reviewed, unmodified TU device files. */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include <errno.h>
#include <pthread.h>
#include "../../hw/gpgpu/tu_memory.h"
#include "../../hw/gpgpu/tu_vm.h"
#if TU_HAS_UNIT_22
#include "../../hw/gpgpu/tu_worker.h"
#endif

#define VRAM_BYTES (1U << 20)
#define ROOT_PA 0x1000U
#define L2_PA 0x2000U
#define CODE_PA 0x20000U
#define ARGS_PA 0x30000U
#define OUT_PA 0x40000U
#define DATA0_PA 0x50000U
#define DATA1_PA 0x60000U
#define CODE_VA 0x10000U
#define ARGS_VA 0x20000U
#define OUT_VA 0x30000U
#define DATA0_VA 0x40000U
#define DATA1_VA 0x50000U
#define POISON 0xdeadbeefU

static uint8_t *vram;
static TuMemory memory;

static void put64(uint64_t at, uint64_t value)
{
    uint8_t bytes[8];
    for (unsigned i = 0; i != 8; ++i) {
        bytes[i] = value >> (i * 8);
    }
    g_assert(tu_memory_write(&memory, at, bytes, sizeof(bytes)));
}

static uint64_t leaf(uint64_t physical, uint64_t rights)
{
    return physical | TU_VM_PTE_VALID | TU_VM_PTE_LEAF | rights;
}

static uint64_t pte_at(uint32_t va)
{
    return L2_PA + ((va >> TU_VM_PAGE_SHIFT) & 255U) * 8U;
}

static void map_va(uint32_t va, uint64_t physical, uint64_t rights)
{
    put64(pte_at(va), leaf(physical, rights));
}

static void managed_va(uint32_t va, uint64_t physical)
{
    put64(pte_at(va), physical | TU_VM_PTE_MANAGED | TU_VM_PTE_LEAF);
}

static TuVmSnapshot snapshot = {
    .root = ROOT_PA, .context = 1, .generation = 1, .translated = true,
};

static void setup_vm(void)
{
    memset(vram, 0, VRAM_BYTES);
    put64(ROOT_PA, L2_PA | TU_VM_PTE_VALID);
    map_va(CODE_VA, CODE_PA, TU_VM_PTE_R | TU_VM_PTE_X);
    map_va(ARGS_VA, ARGS_PA, TU_VM_PTE_R);
    map_va(OUT_VA, OUT_PA, TU_VM_PTE_R | TU_VM_PTE_W);
    managed_va(DATA0_VA, DATA0_PA);
    managed_va(DATA1_VA, DATA1_PA);
}

/* A fixture callback observes actual QEMU locks, then calls their real impl. */
typedef struct LockGate {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    QemuMutex *target;
    bool held, attempted, release;
    uint32_t order[8], count;
} LockGate;

static LockGate *gate;
static _Thread_local unsigned race_role;
static unsigned holder_role;

static void observed_lock(QemuMutex *lock, const char *file, int line)
{
    LockGate *g = gate;
    if (g && race_role == holder_role &&
        lock >= &memory.stripe[0] && lock < &memory.stripe[64] &&
        g->count < G_N_ELEMENTS(g->order)) {
        g->order[g->count++] = lock - &memory.stripe[0];
    }
    if (g && lock == g->target && race_role != holder_role) {
        pthread_mutex_lock(&g->mutex);
        g->attempted = true;
        pthread_cond_broadcast(&g->cond);
        pthread_mutex_unlock(&g->mutex);
    }
    qemu_mutex_lock_impl(lock, file, line);
    if (g && lock == g->target && race_role == holder_role) {
        pthread_mutex_lock(&g->mutex);
        g->held = true;
        pthread_cond_broadcast(&g->cond);
        while (!g->release) {
            pthread_cond_wait(&g->cond, &g->mutex);
        }
        pthread_mutex_unlock(&g->mutex);
    }
}

static void gate_wait(LockGate *g, bool *flag)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 10; /* A failed schedule must terminate, not hang CI. */
    pthread_mutex_lock(&g->mutex);
    while (!*flag) {
        g_assert_cmpint(pthread_cond_timedwait(&g->cond, &g->mutex, &until),
                        !=, ETIMEDOUT);
    }
    pthread_mutex_unlock(&g->mutex);
}

typedef struct Race {
    LockGate gate;
    uint64_t next;
    uint64_t seen;
    bool translated;
    TuVmFault fault;
} Race;

static void *writer_thread(void *opaque)
{
    Race *race = opaque;
    uint8_t bytes[8];
    race_role = 1;
    for (unsigned i = 0; i != 8; ++i) {
        bytes[i] = race->next >> (i * 8);
    }
    g_assert(tu_memory_write(&memory, pte_at(DATA0_VA), bytes, 8));
    return NULL;
}

static void *reader_thread(void *opaque)
{
    Race *race = opaque;
    race_role = 2;
    TuVmRun run = {.vram = vram, .vram_size = VRAM_BYTES,
                   .memory = &memory, .snapshot = &snapshot,
                   .fault = &race->fault};
    race->translated = tu_vm_translate(&run, DATA0_VA, 4, TU_VM_ACCESS_R,
                                       true, &race->seen);
    return NULL;
}

static void run_race(bool writer_first)
{
    Race race = {.next = leaf(DATA0_PA, TU_VM_PTE_R)};
    pthread_t writer, reader;
    void *(*first)(void *) = writer_first ? writer_thread : reader_thread;
    void *(*second)(void *) = writer_first ? reader_thread : writer_thread;

    managed_va(DATA0_VA, DATA0_PA);
    pthread_mutex_init(&race.gate.mutex, NULL);
    pthread_cond_init(&race.gate.cond, NULL);
    race.gate.target = &memory.stripe[L2_PA >> 12];
    gate = &race.gate;
    holder_role = writer_first ? 1 : 2;
    qemu_mutex_lock_func = observed_lock;
    g_assert_cmpint(pthread_create(writer_first ? &writer : &reader, NULL,
                                   first, &race), ==, 0);
    gate_wait(&race.gate, &race.gate.held);
    g_assert_cmpint(pthread_create(writer_first ? &reader : &writer, NULL,
                                   second, &race), ==, 0);
    gate_wait(&race.gate, &race.gate.attempted);
    pthread_mutex_lock(&race.gate.mutex);
    race.gate.release = true;
    pthread_cond_broadcast(&race.gate.cond);
    pthread_mutex_unlock(&race.gate.mutex);
    pthread_join(writer, NULL);
    pthread_join(reader, NULL);
    qemu_mutex_lock_func = qemu_mutex_lock_impl;
    gate = NULL;
    if (writer_first) {
        g_assert(race.translated);
        g_assert_cmphex(race.seen, ==, DATA0_PA);
    } else {
        g_assert(!race.translated);
        g_assert_cmpuint(race.fault.reason, ==, TU_VM_REASON_MANAGED);
    }
    g_print("TU LOCKED VRAM CASE PASS pte=%s\n",
            writer_first ? "writer-first" : "reader-first");
    pthread_cond_destroy(&race.gate.cond);
    pthread_mutex_destroy(&race.gate.mutex);
}

static void memory_cases(void)
{
    uint8_t before[VRAM_BYTES], after[4098], output_canary[4098], data[4098];
    uint32_t value = POISON;
    LockGate order = {0};
    memset(vram, 0xa5, VRAM_BYTES);
    memset(data, 0x39, sizeof(data));
    g_assert(tu_memory_write(&memory, 4094, data, 4));
    g_assert(tu_memory_read(&memory, 4094, after, 4));
    g_assert_cmpmem(after, 4, data, 4);
    race_role = holder_role = 1;
    gate = &order; /* Observe the real sorted unique stripe acquisition. */
    qemu_mutex_lock_func = observed_lock;
    g_assert(tu_memory_copy(&memory, 63 * 4096 + 4094, 64 * 4096 + 4094, 4));
    g_assert_cmpuint(order.count, ==, 3);
    g_assert_cmpuint(order.order[0], ==, 0);
    g_assert_cmpuint(order.order[1], ==, 1);
    g_assert_cmpuint(order.order[2], ==, 63);
    order.count = 0;
    g_assert(tu_memory_copy(&memory, 62 * 4096 + 4094, 64 * 4096 + 4094, 4));
    g_assert_cmpuint(order.count, ==, 4);
    g_assert_cmpuint(order.order[0], ==, 0);
    g_assert_cmpuint(order.order[1], ==, 1);
    g_assert_cmpuint(order.order[2], ==, 62);
    g_assert_cmpuint(order.order[3], ==, 63);
    order.count = 0;
    g_assert(tu_memory_copy(&memory, 2 * 4096 + 4094, 66 * 4096 + 4094, 4));
    g_assert_cmpuint(order.count, ==, 2);
    g_assert_cmpuint(order.order[0], ==, 2);
    g_assert_cmpuint(order.order[1], ==, 3);
    order.count = 0;
    for (unsigned i = 0; i != 33; ++i) {
        vram[100 + i] = i;
    }
    g_assert(tu_memory_copy(&memory, 100, 101, 32));
    for (unsigned i = 0; i != 32; ++i) {
        g_assert_cmpuint(vram[101 + i], ==, i);
    }
    order.count = 0;
    memcpy(before, vram, VRAM_BYTES);
    memset(after, 0x7c, sizeof(after));
    memcpy(output_canary, after, sizeof(after));
    g_assert(!tu_memory_read(&memory, 0, after, 0));
    g_assert(!tu_memory_read(&memory, 0, after, 4097));
    g_assert(!tu_memory_read(&memory, UINT64_MAX, after, 4));
    g_assert(!tu_memory_read(&memory, VRAM_BYTES - 1, after, 4));
    g_assert(!tu_memory_write(&memory, 0, data, 0));
    g_assert(!tu_memory_write(&memory, 0, data, 4097));
    g_assert(!tu_memory_copy(&memory, 0, 8, 0));
    g_assert(!tu_memory_copy(&memory, 0, 8, 4097));
    g_assert(!tu_memory_write(&memory, VRAM_BYTES - 1, data, 4));
    g_assert(!tu_memory_copy(&memory, VRAM_BYTES - 2, 8, 4));
    g_assert(!tu_memory_load32(&memory, UINT64_MAX, &value));
    g_assert_cmpuint(value, ==, POISON);
    g_assert_cmpmem(after, sizeof(after), output_canary, sizeof(output_canary));
    g_assert_cmpuint(order.count, ==, 0);
    g_assert_cmpmem(before, VRAM_BYTES, vram, VRAM_BYTES);
    qemu_mutex_lock_func = qemu_mutex_lock_impl;
    gate = NULL;
    race_role = 0;
    g_print("TU LOCKED VRAM CASE PASS memory=bounds-and-stripes\n");
    setup_vm();
    run_race(true);
    run_race(false);
}

#if TU_HAS_UNIT_22
typedef struct WorkerGate {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    TuWorkerPool *pool;
    unsigned waiting_mask;
    uint32_t observed_token;
} WorkerGate;

static WorkerGate worker_gate;

static void observed_wait(QemuCond *cond, QemuMutex *lock,
                          const char *file, int line)
{
    TuWorkerPool *pool = worker_gate.pool;
    if (pool && cond == &pool->wake && lock == &pool->lock &&
        pool->active && pool->wait_fault.valid) {
        pthread_mutex_lock(&worker_gate.mutex);
        for (unsigned i = 0; i != TU_WORKER_COUNT; ++i) {
            if (qemu_thread_is_self(&pool->workers[i].thread)) {
                worker_gate.waiting_mask |= 1U << i;
                worker_gate.observed_token = pool->wait_fault.token;
            }
        }
        pthread_cond_broadcast(&worker_gate.cond);
        pthread_mutex_unlock(&worker_gate.mutex);
    }
    qemu_cond_wait_impl(cond, lock, file, line);
}

static void wait_workers(unsigned mask, uint32_t after_token)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 10;
    pthread_mutex_lock(&worker_gate.mutex);
    while ((worker_gate.waiting_mask & mask) != mask ||
           worker_gate.observed_token <= after_token) {
        g_assert_cmpint(pthread_cond_timedwait(&worker_gate.cond,
                                               &worker_gate.mutex, &until),
                        !=, ETIMEDOUT);
    }
    pthread_mutex_unlock(&worker_gate.mutex);
}

static void done_bh(void *opaque)
{
    /* The oracle reads worker state directly; BH is the real completion path. */
    (void)opaque;
}

static void prepare_pair(const char *path, bool same_page)
{
    gchar *program = NULL;
    gsize size = 0;
    g_assert(g_file_get_contents(path, &program, &size, NULL));
    g_assert_cmpuint(size, >, 0);
    g_assert_cmpuint(size, <, 4096);
    setup_vm();
    g_assert(tu_memory_write(&memory, CODE_PA, program, size));
    g_free(program);
    g_assert(tu_memory_store32(&memory, ARGS_PA + 0, DATA0_VA));
    g_assert(tu_memory_store32(&memory, ARGS_PA + 4,
                               same_page ? DATA0_VA : DATA1_VA));
    g_assert(tu_memory_store32(&memory, ARGS_PA + 8, OUT_VA));
    for (unsigned cta = 0; cta != 2; ++cta) {
        for (unsigned lane = 0; lane != 32; ++lane) {
            unsigned base = OUT_PA + cta * 512 + lane * 4;
            g_assert(tu_memory_store32(&memory, base, 0));
            g_assert(tu_memory_store32(&memory, base + 128, POISON));
            g_assert(tu_memory_store32(&memory, base + 256, POISON));
            g_assert(tu_memory_store32(&memory, DATA0_PA + lane * 4,
                                       0x1100U + lane));
            g_assert(tu_memory_store32(&memory, DATA1_PA + lane * 4,
                                       0x2200U + lane));
        }
    }
}

static GPGPUCommand pair_command(uint64_t seqno)
{
    GPGPUCommand command = {0};
    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DISPATCH;
    command.kernel_addr = CODE_VA;
    command.kernel_args = ARGS_VA;
    command.flags = GPGPU_CMD_FLAG_VM | 1U;
    command.grid_dim[0] = command.grid_dim[1] = command.grid_dim[2] = 1;
    command.grid_dim[0] = 2;
    command.block_dim[0] = 64;
    command.block_dim[1] = command.block_dim[2] = 1;
    command.seqno = seqno;
    return command;
}

static void start_pair(TuWorkerPool *pool, uint64_t seqno,
                       uint32_t reset_generation)
{
    GPGPUCommand command = pair_command(seqno);
    pthread_mutex_lock(&worker_gate.mutex);
    worker_gate.waiting_mask = 0;
    worker_gate.observed_token = 0;
    pthread_mutex_unlock(&worker_gate.mutex);
    g_assert(tu_worker_submit(pool, &command, &snapshot, reset_generation));
}

static TuWorkerWaitFault current_wait(TuWorkerPool *pool)
{
    TuWorkerWaitFault wait;
    tu_worker_wait_read(pool, &wait);
    g_assert(wait.valid);
    g_assert_cmpuint(wait.fault.reason, ==, TU_VM_REASON_MANAGED);
    return wait;
}

static void publish_resume(TuWorkerPool *pool, TuWorkerWaitFault wait)
{
    uint32_t va = wait.fault.va & ~((1U << TU_VM_PAGE_SHIFT) - 1U);
    g_assert(va == DATA0_VA || va == DATA1_VA);
    map_va(va, va == DATA0_VA ? DATA0_PA : DATA1_PA, TU_VM_PTE_R);
    tu_worker_tlb_invalidate(pool, 1, va >> TU_VM_PAGE_SHIFT, 1, false);
    g_assert(tu_worker_wait_invalidate(pool, wait.token));
    g_assert(tu_worker_wait_resume(pool, wait.token, false));
}

static void complete_pair(TuWorkerPool *pool, bool expected_fault,
                          uint32_t expected_ctas)
{
    bool faulted;
    TuSimtStats stats;
    TuVmFault vm_fault;
    TuVmCounts vm_counts;
    qemu_mutex_lock(&pool->lock);
    while (pool->active && !pool->completed) {
        qemu_cond_wait(&pool->quiet, &pool->lock);
    }
    g_assert_cmpuint(pool->cta_completions, ==, expected_ctas);
    qemu_mutex_unlock(&pool->lock);
    g_assert(tu_worker_take_result(pool, &faulted, &stats,
                                   &vm_fault, &vm_counts));
    g_assert_cmpint(faulted, ==, expected_fault);
    g_assert(tu_worker_quiet(pool));
}

static void check_pair_output(bool same_page)
{
    uint32_t word;
    for (unsigned cta = 0; cta != 2; ++cta) {
        for (unsigned lane = 0; lane != 32; ++lane) {
            unsigned base = OUT_PA + cta * 512 + lane * 4;
            g_assert(tu_memory_load32(&memory, base, &word));
            g_assert_cmpuint(word, ==, 1);
            g_assert(tu_memory_load32(&memory, base + 128, &word));
            g_assert_cmpuint(word, ==, 85);
            g_assert(tu_memory_load32(&memory, base + 256, &word));
            g_assert_cmphex(word, ==,
                            (cta && !same_page ? 0x2200U : 0x1100U) + lane);
        }
    }
}

static void exercise_wait(TuWorkerPool *pool, const char *program,
                          bool same_page, unsigned ending)
{
    TuWorkerWaitFault first, second;
    uint32_t word;
    prepare_pair(program, same_page);
    start_pair(pool, 0x100 + ending, ending + 1);
    wait_workers(3, 0); /* Both real workers reached their cond wait. */
    qemu_mutex_lock(&pool->lock);
    g_assert_cmpuint(pool->running, ==, 2);
    g_assert(pool->wait_fault.valid);
    g_assert_cmpuint(pool->cta_completions, ==, 0);
    qemu_mutex_unlock(&pool->lock);
    for (unsigned cta = 0; cta != 2; ++cta) {
        for (unsigned lane = 0; lane != 32; ++lane) {
            unsigned base = OUT_PA + cta * 512 + lane * 4;
            g_assert(tu_memory_load32(&memory, base, &word));
            g_assert_cmpuint(word, ==, 1);
            g_assert(tu_memory_load32(&memory, base + 128, &word));
            g_assert_cmpuint(word, ==, 85);
            g_assert(tu_memory_load32(&memory, base + 256, &word));
            g_assert_cmphex(word, ==, POISON);
        }
    }
    first = current_wait(pool);
    if (ending == 1) { /* matched abort from the two-WAIT state */
        g_assert(tu_worker_wait_resume(pool, first.token, true));
        complete_pair(pool, true, 0);
        g_print("TU LOCKED VRAM CASE PASS worker=waiting-abort\n");
    } else if (ending == 2) { /* reset from the same state */
        bool faulted;
        TuSimtStats stats;
        TuVmFault vm_fault;
        TuVmCounts vm_counts;
        tu_worker_reset(pool);
        g_assert(tu_worker_quiet(pool));
        g_assert(!tu_worker_take_result(pool, &faulted, &stats,
                                        &vm_fault, &vm_counts));
        g_assert(!tu_worker_wait_resume(pool, first.token, false));
        tu_worker_wait_read(pool, &second);
        g_assert(!second.valid);
        g_print("TU LOCKED VRAM CASE PASS worker=waiting-reset\n");
    } else {
        publish_resume(pool, first);
        wait_workers(3, first.token);
        second = current_wait(pool);
        g_assert_cmpuint(second.token, >, first.token);
        g_assert_cmpuint(second.seqno, ==, first.seqno);
        if (same_page) {
            g_assert_cmpuint(second.fault.va >> TU_VM_PAGE_SHIFT, ==,
                             first.fault.va >> TU_VM_PAGE_SHIFT);
        } else {
            g_assert_cmpuint(second.fault.va >> TU_VM_PAGE_SHIFT, !=,
                             first.fault.va >> TU_VM_PAGE_SHIFT);
            qemu_mutex_lock(&pool->lock);
            while (!pool->faulted && pool->cta_completions < 1) {
                qemu_cond_wait(&pool->quiet, &pool->lock);
            }
            g_assert(!pool->faulted && pool->wait_fault.valid);
            g_assert_cmpuint(pool->cta_completions, ==, 1);
            g_assert_cmpuint(pool->running, ==, 1);
            g_assert_cmpuint(pool->wait_fault.token, ==, second.token);
            g_assert_cmpuint(pool->wait_fault.fault.va >> TU_VM_PAGE_SHIFT,
                             ==, second.fault.va >> TU_VM_PAGE_SHIFT);
            qemu_mutex_unlock(&pool->lock);
            g_assert(tu_memory_load32(&memory,
                       OUT_PA + (first.fault.va >= DATA1_VA ? 1 : 0) * 512,
                       &word));
            g_assert_cmpuint(word, ==, 1);
            g_assert(tu_memory_load32(&memory,
                       OUT_PA + (first.fault.va >= DATA1_VA ? 1 : 0) * 512
                       + 128, &word));
            g_assert_cmpuint(word, ==, 85);
            g_assert(tu_memory_load32(&memory,
                       OUT_PA + (first.fault.va >= DATA1_VA ? 1 : 0) * 512
                       + 256, &word));
            g_assert_cmphex(word, ==,
                            first.fault.va >= DATA1_VA ? 0x2200U : 0x1100U);
            g_assert(tu_memory_load32(&memory,
                       OUT_PA + (second.fault.va >= DATA1_VA ? 1 : 0) * 512
                       + 256, &word));
            g_assert_cmphex(word, ==, POISON);
        }
        publish_resume(pool, second);
        complete_pair(pool, false, 2);
        check_pair_output(same_page);
        g_print("TU LOCKED VRAM CASE PASS worker=%s\n",
                same_page ? "same-page" : "different-page");
    }
    if (ending) {
        /* A cancelled generation cannot authorize a subsequent dispatch. */
        tu_worker_wait_read(pool, &second);
        g_assert(!second.valid);
        g_assert(!tu_worker_wait_resume(pool, first.token, false));
        prepare_pair(program, same_page);
        map_va(DATA0_VA, DATA0_PA, TU_VM_PTE_R);
        map_va(DATA1_VA, DATA1_PA, TU_VM_PTE_R);
        tu_worker_tlb_invalidate(pool, 1, 0, 0, true);
        start_pair(pool, 0x200 + ending, ending + 11);
        g_assert(!tu_worker_wait_resume(pool, first.token, false));
        complete_pair(pool, false, 2);
        check_pair_output(same_page);
        g_print("TU LOCKED VRAM CASE PASS worker=%s\n",
                ending == 1 ? "recovery-after-abort" : "recovery-after-reset");
    }
}

static void worker_cases(const char *program)
{
    TuWorkerPool pool;
    QEMUBH *bh;
    g_assert_cmpint(qemu_init_main_loop(&error_fatal), ==, 0);
    bh = qemu_bh_new(done_bh, NULL);
    pthread_mutex_init(&worker_gate.mutex, NULL);
    pthread_cond_init(&worker_gate.cond, NULL);
    worker_gate.pool = &pool;
    qemu_cond_wait_func = observed_wait;
    tu_worker_init(&pool, vram, VRAM_BYTES, bh, &memory);
    exercise_wait(&pool, program, true, 0);
    exercise_wait(&pool, program, false, 0);
    exercise_wait(&pool, program, true, 1);
    exercise_wait(&pool, program, false, 2);
    tu_worker_shutdown(&pool);
    worker_gate.pool = NULL;
    qemu_cond_wait_func = qemu_cond_wait_impl;
    pthread_cond_destroy(&worker_gate.cond);
    pthread_mutex_destroy(&worker_gate.mutex);
    qemu_bh_delete(bh);
}
#endif

int main(int argc, char **argv)
{
    const char *unit = NULL;
    const char *pair = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--unit") && ++i < argc) {
            unit = argv[i];
        } else if (!strcmp(argv[i], "--pair") && ++i < argc) {
            pair = argv[i];
        } else {
            g_error("unexpected LockedVRAM fixture argument");
        }
    }
    g_assert(unit && (!strcmp(unit, "19") || !strcmp(unit, "22")));
#if TU_HAS_UNIT_22
    g_assert(!strcmp(unit, "22") && pair);
#else
    g_assert(!strcmp(unit, "19") && !pair);
#endif
    vram = g_malloc0(VRAM_BYTES);
    tu_memory_init(&memory, vram, VRAM_BYTES);
    memory_cases();
#if TU_HAS_UNIT_22
    worker_cases(pair);
#endif
    tu_memory_destroy(&memory);
    g_free(vram);
    g_print("TU LOCKED VRAM HOST PASS unit=%s\n", unit);
    return 0;
}

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "system/system.h"
#include "hw/pci/pci.h"
#include <glib/gstdio.h>

#include "gpgpu.h"
#include "gpgpu_trace.h"

#define GPGPU_TRACE_DEFAULT_CAPACITY 131072ULL
#define GPGPU_TRACE_MAX_CAPACITY 1048576ULL
#define GPGPU_CYCLE_DEFAULT_CAPACITY 4096ULL
#define GPGPU_CYCLE_MAX_CAPACITY 262144ULL

static const char *const cycle_names[GPGPU_CYCLE_EVENT_COUNT] = {
    "kernel_begin", "kernel_end", "kernel_cancel", "worker_begin",
    "worker_end", "resident", "retire", "issue", "load_issue",
    "load_complete", "scoreboard_wait", "load_full_wait", "idle",
    "fault_wait", "fault_resume", "fault_retry", "fault_abort",
};

static bool trace_env_u64(const char *name, uint64_t *value)
{
    const char *raw = getenv(name);
    char *end = NULL;

    if (!raw) {
        return false;
    }
    if (!*raw || strspn(raw, "0123456789") != strlen(raw)) {
        return false;
    }
    errno = 0;
    *value = g_ascii_strtoull(raw, &end, 10);
    return end != raw && !*end && errno == 0;
}

QEMU_BUILD_BUG_ON(sizeof(GPGPUTraceRecord) != GPGPU_TRACE_RECORD_SIZE);

static uint16_t gpgpu_trace_work_kind(const GPGPUCommand *command)
{
    if (command->opcode == GPGPU_CMD_DMA ||
        command->opcode == GPGPU_CMD_DMA_2D ||
        command->opcode == GPGPU_CMD_D2D) {
        return GPGPU_TRACE_WORK_COPY;
    }
    if (command->opcode == GPGPU_CMD_EVENT_RECORD) {
        return GPGPU_TRACE_WORK_EVENT;
    }
    if (command->opcode == GPGPU_CMD_INDIRECT) {
        return GPGPU_TRACE_WORK_NONE;
    }
    if ((command->shared_mem_size & GPGPU_FAST_KERNEL_MASK) ==
        GPGPU_FAST_KERNEL_MAGIC) {
        return GPGPU_TRACE_WORK_COMPUTE_HOST_FAST;
    }
    return GPGPU_TRACE_WORK_COMPUTE_RV32;
}

static uint32_t gpgpu_trace_binding_index(uint32_t engine, uint64_t seqno,
                                          uint32_t node_index)
{
    return engine * (GPGPU_TRACE_SIDEBAND_ENTRIES / 2U) +
           (seqno % (GPGPU_TRACE_SIDEBAND_STRIDE / 2U)) *
           GPGPU_TRACE_SIDEBAND_STRIDE +
           node_index % GPGPU_TRACE_SIDEBAND_STRIDE;
}

static GPGPUTraceRecord *gpgpu_trace_binding(GPGPUState *s,
                                              uint32_t engine,
                                              uint64_t seqno,
                                              uint32_t node_index)
{
    GPGPUTraceRecord *record = &s->trace.sideband[
        gpgpu_trace_binding_index(engine, seqno, node_index)];

    return record->seqno == seqno &&
           record->reset_generation == s->reset_generation &&
           record->node_index == node_index &&
           record->payload ? record : NULL;
}

static void gpgpu_trace_append(GPGPUState *s, GPGPUTraceRecord *record)
{
    GPGPUTraceState *trace = &s->trace;

    if (!trace->enabled) {
        return;
    }
    record->magic = GPGPU_TRACE_MAGIC;
    record->version = GPGPU_TRACE_VERSION;
    record->size = sizeof(*record);
    record->device_id = trace->device_id;
    record->host_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    record->virtual_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (record->stage == GPGPU_TRACE_RING_PUBLISH && record->seqno) {
        if (record->payload) {
            trace->sideband[gpgpu_trace_binding_index(
                record->engine_id, record->seqno,
                record->node_index)] = *record;
        } else {
            trace->outer[record->engine_id *
                         (GPGPU_TRACE_SIDEBAND_ENTRIES / 2U) +
                         record->seqno %
                         (GPGPU_TRACE_SIDEBAND_ENTRIES / 2U)] = *record;
        }
    }
    if (trace->count == trace->capacity) {
        trace->dropped++;
        return;
    }
    trace->records[trace->count++] = *record;
}

static void gpgpu_trace_flush(GPGPUState *s)
{
    GPGPUTraceState *trace = &s->trace;
    const char *directory = getenv("TGPU_TRACE_DIR");
    g_autofree char *path = NULL;
    g_autofree char *temporary = NULL;
    FILE *output;
    int fd;
    bool failed = false;
    uint64_t cycle_count = 0, cycle_dropped = 0;

    if (!trace->enabled || trace->flushed || !directory) {
        return;
    }
    if (g_mkdir_with_parents(directory, 0755) != 0) {
        trace->error = true;
        trace->errors++;
        return;
    }
    path = g_strdup_printf("%s/gpgpu-trace-device-%u.ndjson", directory,
                           trace->device_id);
    temporary = g_strdup_printf("%s.tmp.XXXXXX", path);
    fd = g_mkstemp(temporary);
    output = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!output) {
        if (fd >= 0) {
            close(fd);
            g_unlink(temporary);
        }
        trace->error = true;
        trace->errors++;
        return;
    }
    for (uint64_t index = 0; index < trace->count; index++) {
        const GPGPUTraceRecord *r = &trace->records[index];

        if (fprintf(output,
                "{\"version\":%u,\"stage\":%u,\"work_kind\":%u,"
                "\"status\":%d,\"device_id\":%u,\"context_id\":%u,"
                "\"stream_id\":%u,\"dispatch_id\":%" PRIu64 ","
                "\"seqno\":%" PRIu64 ",\"engine_id\":%u,"
                "\"reset_generation\":%u,\"task_id\":%" PRIu64 ","
                "\"work_id\":%" PRIu64 ",\"node_index\":%u,"
                "\"opcode\":%u,\"fault\":%u,\"migration\":%u,"
                "\"guest_tick\":%" PRIu64 ",\"host_ns\":%" PRIu64 ","
                "\"virtual_ns\":%" PRIu64 ",\"cycle_valid\":%u,"
                "\"gpu_cycle\":%" PRIu64 ",\"payload\":%" PRIu64 "}\n",
                r->version, r->stage, r->work_kind, (int32_t)r->status,
                r->device_id, r->context_id, r->stream_id, r->dispatch_id,
                r->seqno, r->engine_id, r->reset_generation,
                r->task_id, r->work_id,
                r->node_index, r->opcode, r->fault, r->migration,
                r->guest_tick, r->host_ns, r->virtual_ns, r->cycle_valid,
                r->gpu_cycle, r->payload) < 0) {
            failed = true;
            break;
        }
    }
    for (unsigned worker = 0; !failed && worker < GPGPU_CYCLE_BUFFERS;
         worker++) {
        GPGPUCycleWorkerBuffer *buffer = &trace->cycle[worker];

        cycle_count += buffer->count;
        cycle_dropped += buffer->dropped;
        for (uint64_t index = 0; index < buffer->count; index++) {
            const GPGPUCycleRecord *r = &buffer->records[index];

            if (fprintf(output,
                "{\"version\":2,\"record_type\":\"cycle\",\"event\":\"%s\","
                "\"device_id\":%u,\"reset_generation\":%u,"
                "\"context_id\":%u,\"dispatch_id\":%" PRIu64 ","
                "\"work_id\":%" PRIu64 ",\"seqno\":%" PRIu64 ","
                "\"node_index\":%u,\"kernel_epoch\":%" PRIu64 ","
                "\"worker_id\":%u,\"warp_id\":%u,\"slot_id\":%u,"
                "\"slot_generation\":%" PRIu64 ",\"cycle_begin\":%" PRIu64 ","
                "\"cycle_end\":%" PRIu64 ",\"pc\":%u,\"insn\":%u,"
                "\"lane_mask\":%u,"
                "\"host_ns\":%" PRIu64 "}\n",
                cycle_names[r->event], r->device_id, r->reset_generation,
                r->context_id, r->dispatch_id, r->work_id, r->seqno,
                r->node_index, r->kernel_epoch, r->worker_id, r->warp_id,
                r->slot_id, r->slot_generation, r->cycle_begin,
                r->cycle_end, r->pc, r->insn, r->lane_mask,
                r->host_ns) < 0) {
                failed = true;
                break;
            }
        }
    }
    if (!failed && fprintf(output,
            "{\"summary\":true,\"device_id\":%u,\"records\":%" PRIu64
            ",\"dropped\":%" PRIu64 ",\"errors\":%" PRIu64
            ",\"cycle_records\":%" PRIu64 ",\"cycle_dropped\":%" PRIu64
            ",\"model_clock_hz\":%u}\n",
            trace->device_id, trace->count, trace->dropped, trace->errors,
            cycle_count, cycle_dropped, s->model_clock_hz) < 0) {
        failed = true;
    }
    if (fflush(output) != 0) {
        failed = true;
    }
    if (!failed && fsync(fileno(output)) != 0) {
        failed = true;
    }
    if (fclose(output) != 0) {
        failed = true;
    }
    if (failed || g_rename(temporary, path) != 0) {
        g_unlink(temporary);
        trace->error = true;
        trace->errors++;
        return;
    }
    trace->flushed = true;
}

static void gpgpu_trace_exit_notify(Notifier *notifier, void *data)
{
    GPGPUTraceState *trace = container_of(notifier, GPGPUTraceState,
                                          exit_notifier);
    GPGPUState *s = container_of(trace, GPGPUState, trace);

    (void)data;
    /* No producer may append after the summary has been published. */
    gpgpu_core_pool_reset(s);
    gpgpu_fast_async_reset(s);
    gpgpu_trace_reset(s);
    gpgpu_trace_flush(s);
}

void gpgpu_trace_init(GPGPUState *s)
{
    GPGPUTraceState *trace = &s->trace;
    const char *enabled = getenv("TGPU_TRACE");
    const char *capacity_text = getenv("TGPU_TRACE_CAPACITY");
    uint64_t capacity = GPGPU_TRACE_DEFAULT_CAPACITY;

    /* The six virt endpoints occupy slot 0 on separate downstream buses.
     * Retain the legacy root-bus numbering for existing machine scripts. */
    trace->device_id = s->trace_device_id;
    if (trace->device_id == UINT32_MAX) {
        unsigned slot = PCI_SLOT(PCI_DEVICE(s)->devfn);
        trace->device_id = slot ? slot - 1 : 0;
    }
    if (!enabled || strcmp(enabled, "1") != 0) {
        return;
    }
    if (capacity_text) {
        char *end = NULL;
        uint64_t requested = g_ascii_strtoull(capacity_text, &end, 10);

        if (end != capacity_text && !*end && requested > 0 &&
            requested <= GPGPU_TRACE_MAX_CAPACITY) {
            capacity = requested;
        }
    }
    trace->records = g_try_new0(GPGPUTraceRecord, capacity);
    if (!trace->records) {
        trace->error = true;
        trace->errors++;
        return;
    }
    trace->capacity = capacity;
    trace->enabled = true;
    if (g_strcmp0(getenv("TGPU_CYCLE_TRACE"), "1") == 0) {
        uint64_t budget = GPGPU_CYCLE_DEFAULT_CAPACITY;
        uint64_t requested;

        if (getenv("TGPU_CYCLE_TRACE_CAPACITY")) {
            if (!trace_env_u64("TGPU_CYCLE_TRACE_CAPACITY", &requested) ||
                requested == 0 || requested > GPGPU_CYCLE_MAX_CAPACITY) {
                trace->error = true;
                trace->errors++;
            } else {
                budget = requested;
            }
        }
        trace->cycle_device_filter = trace_env_u64(
            "TGPU_CYCLE_TRACE_DEVICE", &trace->cycle_device);
        trace->cycle_context_filter = trace_env_u64(
            "TGPU_CYCLE_TRACE_CONTEXT", &trace->cycle_context);
        trace->cycle_dispatch_filter = trace_env_u64(
            "TGPU_CYCLE_TRACE_DISPATCH", &trace->cycle_dispatch);
        trace->cycle_worker_filter = trace_env_u64(
            "TGPU_CYCLE_TRACE_WORKER", &trace->cycle_worker);
        if ((getenv("TGPU_CYCLE_TRACE_DEVICE") &&
             !trace->cycle_device_filter) ||
            (getenv("TGPU_CYCLE_TRACE_CONTEXT") &&
             !trace->cycle_context_filter) ||
            (getenv("TGPU_CYCLE_TRACE_DISPATCH") &&
             !trace->cycle_dispatch_filter) ||
            (getenv("TGPU_CYCLE_TRACE_WORKER") &&
             (!trace->cycle_worker_filter ||
              trace->cycle_worker >= GPGPU_CYCLE_BUFFERS))) {
            trace->error = true;
            trace->errors++;
        }
        if (!trace->error &&
            (!trace->cycle_device_filter ||
             trace->cycle_device == trace->device_id)) {
            for (unsigned i = 0; i < GPGPU_CYCLE_BUFFERS; i++) {
                GPGPUCycleWorkerBuffer *buffer = &trace->cycle[i];

                buffer->records = g_try_new(GPGPUCycleRecord, budget);
                if (!buffer->records) {
                    trace->error = true;
                    trace->errors++;
                    break;
                }
                buffer->capacity = budget;
            }
            trace->cycle_enabled = !trace->error;
        }
    }
    trace->exit_notifier.notify = gpgpu_trace_exit_notify;
    qemu_add_exit_notifier(&trace->exit_notifier);
}

void gpgpu_trace_cleanup(GPGPUState *s)
{
    if (s->trace.enabled) {
        gpgpu_trace_flush(s);
        qemu_remove_exit_notifier(&s->trace.exit_notifier);
    }
    g_free(s->trace.records);
    s->trace.records = NULL;
    for (unsigned i = 0; i < GPGPU_CYCLE_BUFFERS; i++) {
        g_free(s->trace.cycle[i].records);
        s->trace.cycle[i].records = NULL;
    }
}

void gpgpu_trace_reset(GPGPUState *s)
{
    GPGPUTraceRecord record = {
        .stage = GPGPU_TRACE_RESET_CANCEL,
        .reset_generation = s->reset_generation,
        .status = -1,
    };

    if (s->continuation.active) {
        if (s->continuation.trace_outer_valid) {
            record = s->continuation.trace_outer;
            record.stage = GPGPU_TRACE_RESET_CANCEL;
            record.status = -1;
            if (s->continuation.indirect &&
                s->continuation.rv32_started) {
                uint32_t node_index = record.node_index +
                                      s->continuation.ib_cursor;
                GPGPUTraceRecord typed = s->trace.sideband[
                    gpgpu_trace_binding_index(GPGPU_ENGINE_COMPUTE,
                        s->continuation.outer.seqno, node_index)];

                if (typed.seqno == s->continuation.outer.seqno &&
                    typed.reset_generation == record.reset_generation &&
                    typed.node_index == node_index) {
                    typed.stage = GPGPU_TRACE_RESET_CANCEL;
                    typed.status = -1;
                    gpgpu_trace_append(s, &typed);
                }
            }
        }
        record.seqno = s->continuation.outer.seqno;
        record.opcode = s->continuation.outer.opcode;
        record.context_id = s->continuation.outer.flags &
                            GPGPU_CMD_CONTEXT_MASK;
        record.work_kind = gpgpu_trace_work_kind(&s->continuation.outer);
        gpgpu_trace_append(s, &record);
    }
    if (s->copy_continuation.active) {
        GPGPUCommand *command = &s->copy_continuation.command;
        GPGPUTraceRecord copy = s->trace.outer[
            GPGPU_ENGINE_COPY * (GPGPU_TRACE_SIDEBAND_ENTRIES / 2U) +
            command->seqno % (GPGPU_TRACE_SIDEBAND_ENTRIES / 2U)];

        if (copy.seqno == command->seqno &&
            copy.reset_generation == s->copy_continuation.reset_generation) {
            copy.stage = GPGPU_TRACE_RESET_CANCEL;
            copy.status = -1;
            copy.work_kind = GPGPU_TRACE_WORK_COPY;
            gpgpu_trace_append(s, &copy);
        }
    }
    memset(s->trace.outer, 0, sizeof(s->trace.outer));
    memset(s->trace.sideband, 0, sizeof(s->trace.sideband));
    s->trace.mailbox_gpa = 0;
}

void gpgpu_trace_mailbox_commit(GPGPUState *s, uint32_t commit)
{
    GPGPUTraceRecord record;
    MemTxResult result;

    if (!s->trace.enabled || !s->trace.mailbox_gpa ||
        commit != GPGPU_TRACE_MAGIC ||
        (s->trace.mailbox_gpa & 7U)) {
        if (s->trace.enabled) {
            s->trace.error = true;
            s->trace.errors++;
        }
        return;
    }
    result = pci_dma_read(PCI_DEVICE(s), s->trace.mailbox_gpa,
                          &record, sizeof(record));
    if (result != MEMTX_OK || record.magic != GPGPU_TRACE_MAGIC ||
        record.version != GPGPU_TRACE_VERSION ||
        record.size != sizeof(record) || !record.stage ||
        record.stage > GPGPU_TRACE_FENCE_OBSERVED ||
        record.work_kind > GPGPU_TRACE_WORK_MIGRATION ||
        record.engine_id >= GPGPU_ENGINE_COUNT || record.cycle_valid > 1) {
        s->trace.error = true;
        s->trace.errors++;
        return;
    }
    gpgpu_trace_append(s, &record);
}

void gpgpu_trace_emit_command(GPGPUState *s, uint16_t stage,
                              const GPGPUCommand *command, int32_t status,
                              uint32_t node_index)
{
    GPGPUTraceRecord record = { 0 };
    GPGPUTraceRecord *binding = NULL;
    uint32_t global_node = node_index;

    if (!s->trace.enabled || !command) {
        return;
    }
    record.engine_id = (command->opcode == GPGPU_CMD_DMA ||
                        command->opcode == GPGPU_CMD_DMA_2D ||
                        command->opcode == GPGPU_CMD_D2D)
                     ? GPGPU_ENGINE_COPY : GPGPU_ENGINE_COMPUTE;
    if (record.engine_id == GPGPU_ENGINE_COMPUTE &&
        s->continuation.active && s->continuation.trace_outer_valid &&
        s->continuation.outer.seqno == command->seqno) {
        record = s->continuation.trace_outer;
        if (s->continuation.indirect &&
            (stage == GPGPU_TRACE_ENGINE_BEGIN ||
             stage == GPGPU_TRACE_ENGINE_END ||
             stage == GPGPU_TRACE_GPUVA_FAULT ||
             stage == GPGPU_TRACE_GPUVA_RESUME ||
             stage == GPGPU_TRACE_GPUVA_ABORT)) {
            global_node = record.node_index + node_index;
            binding = gpgpu_trace_binding(s, record.engine_id,
                                          command->seqno,
                                          global_node);
            if (binding) {
                record = *binding;
            }
        }
    } else {
        if (gpgpu_trace_snapshot_outer(s, command->seqno, &record)) {
            binding = &record;
            global_node = record.node_index + node_index;
        }
    }
    record.stage = stage;
    record.status = status;
    record.seqno = command->seqno;
    record.context_id = command->flags & GPGPU_CMD_CONTEXT_MASK;
    record.reset_generation = s->reset_generation;
    record.node_index = global_node;
    record.opcode = command->opcode;
    if (stage == GPGPU_TRACE_FENCE_PUBLISH) {
        record.payload = command->flags;
    }
    record.work_kind = gpgpu_trace_work_kind(command);
    record.engine_id = record.work_kind == GPGPU_TRACE_WORK_COPY
                     ? GPGPU_ENGINE_COPY : GPGPU_ENGINE_COMPUTE;
    record.cycle_valid = record.work_kind == GPGPU_TRACE_WORK_COMPUTE_RV32 &&
                         stage == GPGPU_TRACE_ENGINE_END && status == 0 &&
                         s->warp_scheduler.accounted;
    record.gpu_cycle = 0;
    if (record.cycle_valid) {
        for (unsigned i = 0; i < s->warp_workers; i++) {
            record.gpu_cycle = MAX(record.gpu_cycle,
                                   s->warp_scheduler.workers[i].sim_cycle);
        }
    }
    gpgpu_trace_append(s, &record);
}

bool gpgpu_trace_snapshot_outer(GPGPUState *s, uint64_t seqno,
                                GPGPUTraceRecord *record)
{
    uint32_t engine = record && record->engine_id == GPGPU_ENGINE_COPY
                    ? GPGPU_ENGINE_COPY : GPGPU_ENGINE_COMPUTE;
    GPGPUTraceRecord *binding = &s->trace.outer[
        engine * (GPGPU_TRACE_SIDEBAND_ENTRIES / 2U) +
        seqno % (GPGPU_TRACE_SIDEBAND_ENTRIES / 2U)];

    if (binding->seqno == seqno &&
        binding->reset_generation == s->reset_generation) {
        *record = *binding;
        return true;
    }
    return false;
}

void gpgpu_trace_cycle_bind(GPGPUState *s, uint32_t worker_id,
                            uint64_t kernel_epoch)
{
    GPGPUTraceState *trace = &s->trace;
    GPGPUCycleWorkerBuffer *buffer;
    GPGPUTraceRecord outer = { 0 };
    GPGPUCycleRecord *identity;

    if (!trace->cycle_enabled || worker_id >= GPGPU_CYCLE_BUFFERS) {
        return;
    }
    buffer = &trace->cycle[worker_id];
    identity = &buffer->identity;
    memset(identity, 0, sizeof(*identity));
    if (s->continuation.active && s->continuation.trace_outer_valid) {
        outer = s->continuation.trace_outer;
        if (s->continuation.indirect) {
            GPGPUTraceRecord *node = gpgpu_trace_binding(
                s, GPGPU_ENGINE_COMPUTE, s->continuation.outer.seqno,
                outer.node_index + s->continuation.ib_cursor);

            if (node) {
                outer = *node;
            }
        }
    }
    identity->device_id = trace->device_id;
    identity->reset_generation = s->reset_generation;
    identity->context_id = s->kernel.context_id;
    identity->dispatch_id = outer.dispatch_id;
    identity->work_id = outer.work_id;
    identity->seqno = s->continuation.active ? s->continuation.outer.seqno : 0;
    identity->node_index = outer.node_index;
    identity->kernel_epoch = kernel_epoch;
    identity->worker_id = worker_id;
}

void gpgpu_trace_cycle_emit(GPGPUState *s, uint32_t worker_id,
                            GPGPUCycleEvent event, uint32_t slot_id,
                            uint64_t slot_generation, uint32_t warp_id,
                            uint32_t pc, uint32_t insn, uint32_t lane_mask,
                            uint64_t cycle_begin, uint64_t cycle_end)
{
    GPGPUTraceState *trace = &s->trace;
    GPGPUCycleWorkerBuffer *buffer;
    GPGPUCycleRecord record;

    if (!trace->cycle_enabled || worker_id >= GPGPU_CYCLE_BUFFERS ||
        event >= GPGPU_CYCLE_EVENT_COUNT) {
        return;
    }
    buffer = &trace->cycle[worker_id];
    record = buffer->identity;
    if ((trace->cycle_context_filter &&
         trace->cycle_context != record.context_id) ||
        (trace->cycle_dispatch_filter &&
         trace->cycle_dispatch != record.dispatch_id) ||
        (trace->cycle_worker_filter &&
         trace->cycle_worker != worker_id)) {
        return;
    }
    if (buffer->count == buffer->capacity) {
        buffer->dropped++;
        return;
    }
    record.event = event;
    record.slot_id = slot_id;
    record.slot_generation = slot_generation;
    record.warp_id = warp_id;
    record.pc = pc;
    record.insn = insn;
    record.lane_mask = lane_mask;
    record.cycle_begin = cycle_begin;
    record.cycle_end = cycle_end;
    record.host_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    buffer->records[buffer->count++] = record;
}

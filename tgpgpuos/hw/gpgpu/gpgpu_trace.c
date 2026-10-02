#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "system/system.h"
#include "hw/pci/pci.h"

#include "gpgpu.h"
#include "gpgpu_trace.h"

#define GPGPU_TRACE_DEFAULT_CAPACITY 131072ULL
#define GPGPU_TRACE_MAX_CAPACITY 1048576ULL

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
    const char *directory = getenv("RVOSGPGPU_TRACE_DIR");
    g_autofree char *path = NULL;
    FILE *output;

    if (!trace->enabled || trace->flushed || !directory) {
        return;
    }
    trace->flushed = true;
    if (g_mkdir_with_parents(directory, 0755) != 0) {
        trace->error = true;
        trace->errors++;
        return;
    }
    path = g_strdup_printf("%s/gpgpu-trace-device-%u.ndjson", directory,
                           trace->device_id);
    output = fopen(path, "w");
    if (!output) {
        trace->error = true;
        trace->errors++;
        return;
    }
    for (uint64_t index = 0; index < trace->count; index++) {
        const GPGPUTraceRecord *r = &trace->records[index];

        fprintf(output,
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
                r->gpu_cycle, r->payload);
    }
    fprintf(output,
            "{\"summary\":true,\"device_id\":%u,\"records\":%" PRIu64
            ",\"dropped\":%" PRIu64 ",\"errors\":%" PRIu64 "}\n",
            trace->device_id, trace->count, trace->dropped, trace->errors);
    if (fclose(output) != 0) {
        trace->error = true;
        trace->errors++;
    }
}

static void gpgpu_trace_exit_notify(Notifier *notifier, void *data)
{
    GPGPUTraceState *trace = container_of(notifier, GPGPUTraceState,
                                          exit_notifier);
    GPGPUState *s = container_of(trace, GPGPUState, trace);

    (void)data;
    gpgpu_trace_flush(s);
}

void gpgpu_trace_init(GPGPUState *s)
{
    GPGPUTraceState *trace = &s->trace;
    const char *enabled = getenv("RVOSGPGPU_TRACE");
    const char *capacity_text = getenv("RVOSGPGPU_TRACE_CAPACITY");
    uint64_t capacity = GPGPU_TRACE_DEFAULT_CAPACITY;

    trace->device_id = PCI_SLOT(PCI_DEVICE(s)->devfn) - 1U;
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
        }
        record.seqno = s->continuation.outer.seqno;
        record.opcode = s->continuation.outer.opcode;
        record.context_id = s->continuation.outer.flags &
                            GPGPU_CMD_CONTEXT_MASK;
        record.work_kind = gpgpu_trace_work_kind(&s->continuation.outer);
        gpgpu_trace_append(s, &record);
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
    if (s->continuation.active && s->continuation.trace_outer_valid &&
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
    record.cycle_valid = record.work_kind == GPGPU_TRACE_WORK_COMPUTE_RV32;
    record.gpu_cycle = record.cycle_valid ? s->perf.dispatch_sim_cycles : 0;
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

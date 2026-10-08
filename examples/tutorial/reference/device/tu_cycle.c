#include "qemu/osdep.h"
#include "qemu/timer.h"
#include <glib/gstdio.h>
#include "tu_cycle.h"

static const char *const names[] = {
    "kernel_begin", "kernel_end", "kernel_cancel", "worker_begin",
    "worker_end", "resident", "retire", "issue", "load_issue",
    "load_complete", "scoreboard_wait", "load_full_wait", "idle",
};

TuCycleCapture *tu_cycle_create(uint32_t device_id)
{
    const char *directory = getenv("TU_CYCLE_DIR");
    const char *limit = getenv("TU_CYCLE_CAPACITY");
    char *end = NULL;
    unsigned long capacity = TU_CYCLE_DEFAULT_CAPACITY;
    TuCycleCapture *capture;

    if (!directory || !*directory)
        return NULL;
    if (limit) {
        errno = 0;
        capacity = strtoul(limit, &end, 10);
        if (errno || !*limit || *end || !capacity || capacity > 65536U)
            return NULL;
    }
    capture = g_new0(TuCycleCapture, 1);
    capture->records = g_new0(TuCycleRecord, capacity);
    capture->directory = g_strdup(directory);
    capture->capacity = capacity;
    capture->device_id = device_id;
    return capture;
}

void tu_cycle_destroy(TuCycleCapture *capture)
{
    if (!capture)
        return;
    g_free(capture->records);
    g_free(capture->directory);
    g_free(capture);
}

void tu_cycle_emit(TuCycleCapture *capture, TuCycleEvent event,
                   uint32_t worker, uint32_t warp, uint32_t pc,
                   uint32_t insn, uint32_t mask, uint64_t begin,
                   uint64_t end)
{
    if (!capture || !capture->armed || capture->closed)
        return;
    if (capture->count == capture->capacity) {
        ++capture->dropped;
        return;
    }
    capture->records[capture->count++] = (TuCycleRecord){
        .event = event, .worker = worker, .warp = warp, .slot = warp,
        .pc = pc, .insn = insn, .mask = mask, .begin = begin, .end = end,
        .host_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME),
    };
}

void tu_cycle_arm(TuCycleCapture *capture, const GPGPUCommand *command,
                  uint32_t reset_generation)
{
    if (!capture || capture->armed || capture->closed ||
        command->kernel_addr != TU_CYCLE_PROBE_CODE ||
        command->grid_dim[0] != 1U || command->block_dim[0] != 32U)
        return;
    capture->reset_generation = reset_generation;
    capture->context_id = command->flags & 0xffU;
    capture->seqno = command->seqno;
    capture->epoch = command->seqno;
    capture->armed = true;
    tu_cycle_emit(capture, TU_CYCLE_KERNEL_BEGIN, 0, 0, 0, 0, 0, 0, 0);
}

void tu_cycle_close(TuCycleCapture *capture, bool passed, uint64_t cycle)
{
    if (!capture || !capture->armed || capture->closed)
        return;
    capture->cancelled = !passed;
    tu_cycle_emit(capture, passed ? TU_CYCLE_KERNEL_END :
                  TU_CYCLE_KERNEL_CANCEL, 0, 0, 0, 0, 0, cycle, cycle);
    capture->closed = true;
}

bool tu_cycle_flush(TuCycleCapture *capture)
{
    g_autofree char *path = NULL;
    g_autofree char *temporary = NULL;
    FILE *output;
    int fd;
    bool failed = false;

    if (!capture || !capture->closed || capture->flushed)
        return true;
    if (g_mkdir_with_parents(capture->directory, 0755) != 0)
        return false;
    path = g_strdup_printf("%s/device-%u.ndjson", capture->directory,
                           capture->device_id);
    temporary = g_strdup_printf("%s.tmp.XXXXXX", path);
    fd = g_mkstemp(temporary);
    output = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!output) {
        if (fd >= 0)
            close(fd);
        return false;
    }
    for (uint32_t i = 0; i < capture->count; ++i) {
        const TuCycleRecord *r = &capture->records[i];

        if (fprintf(output,
            "{\"version\":2,\"record_type\":\"cycle\",\"event\":\"%s\","
            "\"device_id\":%u,\"reset_generation\":%u,"
            "\"context_id\":%u,\"dispatch_id\":%" PRIu64 ","
            "\"work_id\":%" PRIu64 ",\"seqno\":%" PRIu64 ","
            "\"node_index\":0,\"kernel_epoch\":%" PRIu64 ","
            "\"worker_id\":%u,\"warp_id\":%u,\"slot_id\":%u,"
            "\"slot_generation\":1,\"cycle_begin\":%" PRIu64 ","
            "\"cycle_end\":%" PRIu64 ",\"pc\":%u,\"insn\":%u,"
            "\"lane_mask\":%u,\"host_ns\":%" PRIu64 "}\n",
            names[r->event], capture->device_id,
            capture->reset_generation, capture->context_id,
            capture->seqno, capture->seqno, capture->seqno,
            capture->epoch, r->worker, r->warp, r->slot,
            r->begin, r->end, r->pc, r->insn, r->mask, r->host_ns) < 0) {
            failed = true;
            break;
        }
    }
    if (!failed && fprintf(output,
        "{\"summary\":true,\"device_id\":%u,\"records\":0,"
        "\"dropped\":0,\"errors\":0,\"cycle_records\":%u,"
        "\"cycle_dropped\":%" PRIu64 "}\n", capture->device_id,
        capture->count, capture->dropped) < 0)
        failed = true;
    if (fflush(output) != 0 || fsync(fileno(output)) != 0)
        failed = true;
    if (fclose(output) != 0)
        failed = true;
    if (failed || g_rename(temporary, path) != 0) {
        g_unlink(temporary);
        return false;
    }
    capture->armed = false;
    capture->flushed = true;
    return true;
}

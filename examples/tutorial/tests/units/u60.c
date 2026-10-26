#include "bo.h"
#include "task.h"
#include "stream.h"
#include "tu_contract.h"

#ifndef TU_TRACE
#define TU_TRACE 0
#endif

int tu_test_unit60(void)
{
    u64 cancelled_before = tu_stream_exit_cancel_graph_count();
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_bo_rebase_idle_card(card)) {
            tu_puts("TU U60 DIAG initial-rebase card=");
            tu_print_dec(card);
            tu_puts("\n");
            return -1;
        }
    if (tu_run_user_unit(60U)) {
        tu_puts("TU U60 DIAG first-user\n");
        return -1;
    }
    if (tu_stream_exit_cancel_graph_count() <= cancelled_before) {
        tu_puts("TU U60 DIAG first-graph-cancel\n");
        return -1;
    }
    /* Both user Tasks have exited and the scheduler has made their owners
     * quiet. Reset only at this quiescent point, then prove fresh reuse. */
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_ring_init(tu_bo_device_ring(card), &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0) {
            tu_puts("TU U60 DIAG reset-rebase card=");
            tu_print_dec(card);
            tu_puts("\n");
            return -1;
        }
    cancelled_before = tu_stream_exit_cancel_graph_count();
    if (tu_run_user_unit(60U)) {
        tu_puts("TU U60 DIAG second-user\n");
        return -1;
    }
    if (tu_stream_exit_cancel_graph_count() <= cancelled_before) {
        tu_puts("TU U60 DIAG second-graph-cancel\n");
        return -1;
    }
    tu_puts("TU U60 CHECK tasks=2 independent=1 queued-exit=1 fresh-reuse=1 host-staged=1 cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
#if TU_TRACE
    tu_puts("TU U60 TRACE ON version=1 scope=production-gate\n");
#else
    tu_puts("TU U60 TRACE OFF version=1\n");
#endif
    return 0;
}

#include "tu_contract.h"
#if TU_UNIT >= 17
#include "tu_uapi.h"
#endif

int tu_ring_init(TuRing *ring, const TuPciDevice *card, u64 offset,
                 u32 entries)
{
    (void)ring;
    (void)card;
    (void)offset;
    (void)entries;
    /* TODO S03: configure VRAM ring and enable PCI bus mastering. */
    return -1;
}

int tu_ring_submit(TuRing *ring, const GPGPUCommand *command, u64 *seqno)
{
    (void)ring;
    (void)command;
    (void)seqno;
    /* TODO S03: publish a validated descriptor, tail, then doorbell. */
    return -1;
}

#if TU_UNIT >= 27
int tu_ring_submit_engine(TuRing *ring, const GPGPUCommand *command,
                          TuEngineTicket *ticket)
{
    (void)ring; (void)command; (void)ticket;
    /* TODO U29: unordered private publication with one engine ticket. */
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_ring_poll_engine(TuRing *ring, const TuEngineTicket *ticket)
{
    (void)ring; (void)ticket;
    /* TODO U29: poll this engine's timeline, not the global prefix. */
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

#if TU_UNIT >= 39
int tu_ring_submit_graph_batch(TuRing *ring,
                                const GPGPUCommand *requests, u32 count,
                                u64 *last_seq)
{
    (void)ring; (void)requests; (void)count; (void)last_seq;
    /* TODO U39: reserve all outer IB slots, then publish one Ring tail. */
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

int tu_ring_wait(TuRing *ring, u64 seqno)
{
    (void)ring;
    (void)seqno;
    /* TODO S03: check generation, sticky fault and completed fence. */
    return -1;
}

#if TU_UNIT >= 17
int tu_ring_poll(TuRing *ring, u64 seqno)
{
    (void)ring;
    (void)seqno;
    /* TODO U17: inspect one Fence state without spinning or ACK. */
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

int tu_ring_reset(TuRing *ring)
{
    (void)ring;
    /* TODO S03: cancel work and invalidate pre-reset fence generation. */
    return -1;
}

#if TU_UNIT >= 26
int tu_ring_recover(TuRing *ring)
{
    (void)ring;
    /* TODO U26: never hide a same-generation D2D fault with Reset. */
    return -1;
}
#if TU_UNIT >= 51
int tu_ring_rebase_if_idle(TuRing *ring)
{
    (void)ring;
    /* TODO U51: rebase a quiet BO ring after the direct GPU probe. */
    return -1;
}
#endif
#endif

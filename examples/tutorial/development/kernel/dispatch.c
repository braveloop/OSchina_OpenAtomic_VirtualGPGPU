#include "tu_contract.h"

int tu_dma_transfer(TuRing *ring, u64 guest_phys, u64 vram_offset,
                    u32 bytes, bool from_vram)
{
    (void)ring;
    (void)guest_phys;
    (void)vram_offset;
    (void)bytes;
    (void)from_vram;
    return -1; /* TODO: submit and wait for the S03 single-page DMA command. */
}

int tu_dispatch_upload(TuRing *ring, u64 offset, const u8 *code, u32 bytes)
{
    (void)ring;
    (void)offset;
    (void)code;
    (void)bytes;
    /* TODO S04: copy the RV32 program into the card-local VRAM aperture. */
    return -1;
}

int tu_dispatch_launch_geometry(TuRing *ring, u64 code_offset,
                                u64 args_offset, u32 grid, u32 block,
                                u32 shared, u64 *seqno)
{
    (void)ring;
    (void)code_offset;
    (void)args_offset;
    (void)grid;
    (void)block;
    (void)shared;
    (void)seqno;
    /* TODO U06: submit a checked grid/block/shared DISPATCH descriptor. */
    return -1;
}

int tu_dispatch_launch(TuRing *ring, u64 code_offset, u64 args_offset,
                       u64 *seqno)
{
    return tu_dispatch_launch_geometry(ring, code_offset, args_offset,
                                       1U, 32U, 0U, seqno);
}

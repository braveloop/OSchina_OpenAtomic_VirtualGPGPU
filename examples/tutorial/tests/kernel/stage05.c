#include "tu_contract.h"
#include "iommu.h"
#include "../../../../shared/riscv_iommu_abi.h"
#include <rvos/os.h>
#include <rvos/mmio.h>

static TuRing rings[TU_CARD_COUNT];

static u64 read64(const TuRing *ring, u32 low, u32 high)
{
    volatile u32 *bar = (volatile u32 *)ring->card->bar[0].addr;
    return ((u64)bar[high / 4U] << 32) | bar[low / 4U];
}

static u64 publish_raw(TuRing *ring, u64 iova, bool write, u32 bytes)
{
    volatile u32 *bar = (volatile u32 *)ring->card->bar[0].addr;
    GPGPUCommand command = {0};

    command.version = GPGPU_CMD_VERSION;
    command.opcode = GPGPU_CMD_DMA;
    command.kernel_addr = iova;
    command.kernel_args = 0x2c000U;
    /* Fault fixtures use one denied 4-byte word for one attributable FQ
     * record; larger denied DMA can emit one FQ entry per word. */
    command.grid_dim[0] = bytes;
    command.flags = write ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0;
    command.seqno = ring->next_seq++;
    *((volatile GPGPUCommand *)(ring->card->bar[2].addr + ring->offset +
        (ring->tail & (ring->entries - 1U)) * GPGPU_CMD_SIZE)) = command;
    mmio_release();
    bar[GPGPU_REG_RING_TAIL / 4U] = ++ring->tail;
    bar[GPGPU_REG_RING_CTRL / 4U] = GPGPU_RING_ENABLE;
    mmio_mb();
    *(volatile u32 *)ring->card->bar[4].addr = 1U;
    return command.seqno;
}

static int raw_success(TuRing *ring, u64 iova)
{
    u32 before = tu_iommu_faults();
    u64 seqno = publish_raw(ring, iova, false, 4U);

    return tu_ring_wait(ring, seqno) || tu_iommu_faults() != before;
}

static int raw_write_success(TuRing *ring, u64 iova)
{
    u32 before = tu_iommu_faults();
    u64 seqno = publish_raw(ring, iova, true, 4U);

    return tu_ring_wait(ring, seqno) || tu_iommu_faults() != before;
}

/* Deliberately bypass the KMD map helper to exercise the hardware FQ. */
static int raw_fault_len(TuRing *ring, u64 iova, u32 bytes, bool write,
                         u64 fault_iova, u32 expected_rid, u32 prior_faults)
{
    TuIommuFault fault;
    u64 seqno = publish_raw(ring, iova, write, bytes);
    u64 completed;
    u32 observed;
    for (u32 spin = 0; spin < 1000000U; spin++) {
        if (tu_iommu_faults() > prior_faults)
            break;
    }
    fault = tu_iommu_last_fault();
    observed = tu_iommu_faults();
    completed = read64(ring, GPGPU_REG_COMPLETED_SEQ_LO,
                       GPGPU_REG_COMPLETED_SEQ_HI);
    if (observed <= prior_faults || fault.rid != expected_rid ||
        fault.iova != fault_iova || fault.access != (write ? 3U : 2U) ||
        fault.cause != (write ? 15U : 13U) ||
        completed >= seqno) {
        tu_puts("TU S05 FAULT CHECK seq="); tu_print_hex(seqno);
        tu_puts(" completed="); tu_print_hex(completed);
        tu_puts(" count="); tu_print_dec(observed);
        tu_puts(" prior="); tu_print_dec(prior_faults);
        tu_puts(" rid="); tu_print_hex(fault.rid);
        tu_puts(" access="); tu_print_hex(fault.access);
        tu_puts(" cause="); tu_print_hex(fault.cause);
        tu_puts(" iova="); tu_print_hex(fault.iova);
        tu_puts(" expected="); tu_print_hex(fault_iova);
        tu_puts("\n");
        return -1;
    }
    /* Worker quiet + reset acknowledgment before reusing any mapping. */
    if (tu_ring_init(ring, ring->card, ring->offset, ring->entries)) {
        tu_puts("TU S05 RESET CHECK FAIL\n");
        return -1;
    }
    observed = tu_iommu_faults();
    if (observed != prior_faults + 1U) {
        tu_puts("TU S05 FQ COUNT CHECK after=");
        tu_print_dec(observed);
        tu_puts(" prior=");
        tu_print_dec(prior_faults);
        tu_puts("\n");
        return -1;
    }
    return 0;
}

static int raw_fault(TuRing *ring, u64 iova, bool write,
                     u32 expected_rid, u32 prior_faults)
{
    return raw_fault_len(ring, iova, 4U, write, iova,
                         expected_rid, prior_faults);
}

int tu_test_stage05(void)
{
    DmaBuffer page = {0};
    DmaBuffer other = {0};
    TuIommuMap *read_only = 0;
    TuIommuMap *peer = 0;
    u64 iova = 0, peer_iova = 0, stale_iova = 0;
    u8 *bytes;
    int result = -1;
    u32 initialized = 0, faults;

    if (dma_alloc_pages(0, &page))
        return -1;
    bytes = page.cpu_addr;
    for (u32 i = 0; i < 64U; i++)
        bytes[i] = 0xa5U;
    for (u32 card = 0; card < tu_device_count; card++) {
        if (tu_ring_init(&rings[card], &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES))
            goto done;
        initialized++;
    }
    faults = tu_iommu_faults();
    if (tu_iommu_map(0, page.phys_addr, 64U, false,
                     &read_only, &iova))
        goto done;
    if (raw_fault(&rings[0], iova, true,
                  tu_devices[0].dev << 3, faults))
        goto done;
    faults = tu_iommu_faults();
    for (u32 i = 0; i < 64U; i++) {
        if (bytes[i] != 0xa5U)
            goto done; /* Read-only mapping must not admit device writes. */
    }
    if (tu_iommu_unmap(read_only))
        goto done;
    read_only = 0;
    /* Restore a read mapping, use it successfully, then invalidate it warm. */
    if (tu_iommu_map(0, page.phys_addr, 64U, false,
                     &read_only, &iova) || raw_success(&rings[0], iova) ||
        ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0xa5U ||
        tu_iommu_test_set_user_permission(read_only, false))
        goto done;
    faults = tu_iommu_faults();
    bytes[0] = 0x69U;
    if (raw_fault(&rings[0], iova, false,
                  tu_devices[0].dev << 3, faults) ||
        ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0xa5U ||
        tu_iommu_test_set_user_permission(read_only, true) ||
        raw_success(&rings[0], iova) ||
        ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0x69U ||
        tu_iommu_unmap(read_only))
        goto done;
    read_only = 0;
    faults = tu_iommu_faults();
    if (tu_iommu_live(0) ||
        raw_fault(&rings[0], iova, false,
                  tu_devices[0].dev << 3, faults) ||
        ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0x69U)
        goto done; /* Warm unmap must invalidate a previously used IOVA. */
    stale_iova = iova;
    if (dma_alloc_pages(0, &other))
        goto done;
    for (u32 i = 0; i < 64U; i++)
        ((u8 *)other.cpu_addr)[i] = 0x5aU;
    /* Rebind the just-invalidated IOVA to a different CPU page on the same
     * card.  Both device directions must now touch only the new backing. */
    if (tu_iommu_map(0, other.phys_addr, 64U, false,
                     &read_only, &iova) || iova != stale_iova ||
        read_only->physical == page.phys_addr ||
        raw_success(&rings[0], iova) ||
        ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0x5aU ||
        bytes[0] != 0x69U || tu_iommu_unmap(read_only))
        goto done;
    read_only = 0;
    ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] = 0x3cU;
    if (tu_iommu_map(0, other.phys_addr, 4U, true,
                     &read_only, &iova) || iova != stale_iova ||
        raw_write_success(&rings[0], iova) ||
        ((u8 *)other.cpu_addr)[0] != 0x3cU || bytes[0] != 0x69U ||
        tu_iommu_unmap(read_only))
        goto done;
    read_only = 0;
    tu_puts("TU S05 SAMEIOVA CHECK new-backing H2D D2H canary\n");
    faults = tu_iommu_faults();
    if (tu_iommu_map(0, page.phys_addr, 4U, true,
                     &read_only, &iova) ||
        raw_write_success(&rings[0], iova) ||
        tu_iommu_test_set_user_permission(read_only, false))
        goto done;
    bytes[0] = 0xa5U;
    faults = tu_iommu_faults();
    if (raw_fault(&rings[0], iova, true,
                  tu_devices[0].dev << 3, faults) ||
        bytes[0] != 0xa5U ||
        tu_iommu_test_set_user_permission(read_only, true) ||
        raw_write_success(&rings[0], iova) ||
        bytes[0] != ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] ||
        tu_iommu_unmap(read_only))
        goto done;
    read_only = 0;
    faults = tu_iommu_faults();
    if (tu_device_count > 1U) {
        bytes[0] = 0x69U; /* Independent A/B isolation baseline. */
        for (u32 i = 0; i < 64U; i++)
            ((u8 *)other.cpu_addr)[i] = 0x5aU;
        if (tu_iommu_map(0, page.phys_addr, 64U, false,
                         &read_only, &iova))
            goto done;
        if (raw_fault(&rings[1], iova, false,
                      tu_devices[1].dev << 3, faults))
            goto done; /* Card A's IOVA is absent from card B's domain. */
        faults = tu_iommu_faults();
        if (tu_iommu_map(1, other.phys_addr, 64U, false,
                         &peer, &peer_iova) || peer_iova != iova ||
            peer->physical == read_only->physical)
            goto done;
        if (raw_success(&rings[0], iova) ||
            raw_success(&rings[1], peer_iova) ||
            ((volatile u8 *)tu_devices[0].bar[2].addr)[0x2c000U] != 0x69U ||
            ((volatile u8 *)tu_devices[1].bar[2].addr)[0x2c000U] != 0x5aU)
            goto done;
        if (tu_iommu_unmap(peer) || tu_iommu_unmap(read_only))
            goto done;
        peer = read_only = 0;
    }
    if (tu_iommu_map(0, PHYSTOP - 32U, 64U, false,
                     &read_only, &iova) == 0 ||
        tu_iommu_live(0))
        goto done;
    tu_puts("TU S05 CHECK FQ permission stale domain rollback cards=");
    tu_print_dec(tu_device_count);
    tu_puts(" faults=");
    tu_print_dec(tu_iommu_faults());
    tu_puts("\n");
    result = 0;
done:
    for (u32 card = 0; card < initialized; card++) {
        if (tu_ring_reset(&rings[card]))
            return -1;
    }
    if ((peer && tu_iommu_unmap(peer)) ||
        (read_only && tu_iommu_unmap(read_only)))
        return -1;
    if (other.cpu_addr)
        dma_free_pages(&other);
    dma_free_pages(&page);
    return result;
}

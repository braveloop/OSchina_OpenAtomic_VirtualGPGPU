TGPU PCIe device on RISC-V virt
================================

The QEMU device and the Linux driver share wire ABI 14 and command
descriptor version 1. The definitions live in the parent project's
``userspace/include/abi/gpgpu_abi.h``. Linux ioctl structures are a
separate interface defined in ``userspace/include/abi/tgpu_uapi.h``.

Device and PCI layout
---------------------

``platform/boot/virt.sh`` attaches six independent GPGPU functions to
six PCIe root ports. The two other root-bus functions are the RISC-V
IOMMU and NVMe. The board's 32 GiB high MMIO window accommodates all
six 4 GiB BAR2 resources.

================== ================================================
PCI field          Current value
================== ================================================
Vendor / device    ``0x1234`` / ``0x1337``
Revision / class   ``0x01`` / ``0x0302`` (3D controller)
BAR0               1 MiB, 64-bit, non-prefetchable control MMIO
BAR2               ``vram_size`` bytes, 64-bit, prefetchable VRAM
BAR4               64 KiB, 32-bit, non-prefetchable doorbells
Interrupt pin      INTA# fallback
================== ================================================

The Linux driver requests four MSI-X vectors for compute completion,
DMA completion, errors and managed faults. The model also supports
MSI and INTx.

Configuration and execution
---------------------------

``-device gpgpu,vram_size=SIZE,num_cus=N,warps_per_cu=M,warp_size=W``
retains the legacy QEMU properties used for capability reporting.  Their
class defaults are 64 MiB, 4, 4, and 32 respectively.  The RV32 interpreter
uses a fixed 32-lane software Warp (``GPGPU_WARP_SIZE`` in
``hw/gpgpu/gpgpu_core.h``); changing ``warp_size`` does not resize its lane
arrays or turn it into a hardware configurable Warp.  The model requires eight Warp workers and
allows 1 through 32 resident slots per worker.

The RV32IMF SIMT interpreter keeps per-lane registers and program counters.
It schedules the lowest active PC mask in a Warp and can hold multiple
resident Warps on each of eight persistent workers.  Load values are fixed
at issue and retire after model latency; a recoverable managed fault waits
only the affected resident Slot.  Model cycles are simulation counters,
not host nanoseconds or measured physical GPU cycles.  Host Fast is a separate host-operator
backend and does not produce per-instruction RV32 events.

Grid and block dimensions are supplied in ``GPGPUCommand``.  The device
checks geometry (at most 1024 threads per block and 1,048,576 grid blocks)
and uses GPUVA through a context's two-level device page table.  The
64 KiB GPU page is indexed by VA bits ``[31:24]`` and ``[23:16]``.  CPU
Sv39 mappings are independent; an ordinary GPU leaf resolves only to BAR2
VRAM.  A managed page may initially lack a valid translation. The driver
can migrate a 64 KiB block, invalidate the stale GPU translation and
resume the waiting Warp with its fault token.

BAR0 control and status
-----------------------

All device registers are little-endian 32-bit MMIO.  A 64-bit quantity is
read or written through its ``LO`` and ``HI`` offsets, not an 8-byte MMIO
transaction.  The table gives the primary windows; exact offsets and bit
definitions are in ``userspace/include/abi/gpgpu_abi.h``.  ``DEV_CAPS`` at ``0x0008``
reports the wire ABI in this implementation, while geometry properties are
exposed separately by the device model.

============= =============================================================
BAR0 range    Current role
============= =============================================================
``0x0000``    Device ID, ABI, VRAM size, preload and sincos ranges
``0x0100``    Enable, reset, ready/busy/error and error bits
``0x0200``    IRQ enable, pending status and write-one acknowledge
``0x0300``    Direct dispatch setup and Warp worker count
``0x0400``    KMD-controlled DMA between IOVA and VRAM
``0x0500``    Compute Ring base, size, head/tail, seqno and control
``0x0540``    Independent Copy Ring and completion timeline
``0x0600``    Aggregate and indexed Fast performance counters
``0x0700``    GPU VM context root, generation, fault and invalidate
``0x0800``    Software SIMT model configuration and cycle counters
``0x0900``    One-record managed-fault mailbox and token action
``0x0a00``    Trace DMA mailbox and commit register
============= =============================================================

``IRQ_STATUS`` records events independently of ``IRQ_ENABLE``.  Acknowledge
through ``IRQ_ACK`` clears the selected pending bits, and INTx reflects
enabled pending status.  The status bits cover kernel completion, DMA
completion, error, and managed fault.  Reset changes the device generation,
cancels execution, waits for Host Fast writes to become quiescent, and only
then clears or reuses mappings and VRAM.  Generation rejects stale Fence
and IRQ completion; it cannot undo a write already made by a worker.

Submission and completion
-------------------------

The Linux KMD uses one Compute Ring and one Copy Ring per PCI function.
Their slots live in that function's VRAM and contain 64-byte
``GPGPUCommand`` records.  The command version remains 1 across wire ABI
updates.  Opcode 1 dispatches a kernel, 2 and 3 perform 1D/2D DMA, 4
records an Event, 5 follows an indirect buffer (IB), and 6 copies between
two VRAM objects on the same card.  IB pages contain at most 64 commands.

``GPGPU_DOORBELL_SUBMIT`` at BAR4 offset ``0x0000`` starts the Compute
queue; ``GPGPU_DOORBELL_COPY_SUBMIT`` at ``0x0004`` starts the Copy queue.
The device uses a deferred QEMU Bottom Half to advance each queue after
the MMIO write.  Each engine owns its head/tail and completed/fault seqno;
the driver pairs it with the device reset generation. Linux currently
serializes execution per card. Different PCI functions may execute in
parallel. The userspace library preserves a FIFO of tickets per stream.

A managed miss leaves the outer command pending. The driver services the
fault token using the direct DMA registers in BAR0 so migration need not
wait behind the faulting command. Resuming the instruction does not
publish a completion. The driver checks the final result before retiring
the job.

Source locations
----------------

* ``hw/gpgpu/gpgpu.c`` implements PCI configuration, BARs, queues and IRQs.
* ``hw/gpgpu/gpgpu_core.c`` schedules RV32 Warps.
* ``hw/gpgpu/gpgpu_vm.c`` translates GPU addresses and checks permissions.
* ``tests/qtest/iommu-riscv-test.c`` exercises a DMA crossing an unmapped page.
* The parent project's ``linux-6.18/drivers/gpu/tgpu/`` contains the KMD.

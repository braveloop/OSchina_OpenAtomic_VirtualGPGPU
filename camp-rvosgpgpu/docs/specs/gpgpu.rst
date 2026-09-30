RVOS GPGPU PCI device
====================

This specification describes the current QEMU device used by RVOS.  The
numeric device contract is defined in ``shared/gpgpu_abi.h``; the RVOS
user/kernel contract is defined separately in
``quard-star/os/include/rvos/gpgpu_uapi.h``.  The current wire ABI is 14,
the UAPI is 17, the SIMT model version is 2, and the 64-byte command
descriptor retains version 1.  These version numbers name different
interfaces and must not be substituted for one another.

Device and PCI layout
---------------------

The device is an educational software GPGPU, not a physical GPU or a CUDA
implementation.  Each PCI function owns its VRAM, command rings, GPU VM,
workers, fault state, counters, and reset generation.  The project launcher
``scripts/run-rvosgpgpu.sh`` creates six functions by default and accepts
one through six devices; each launched function receives a 4 GiB BAR2.
The QEMU class's bare ``-device gpgpu`` property default is still 64 MiB,
which is not the RVOS project's normal launch configuration.

================== ================================================
PCI field          Current value
================== ================================================
Vendor / device    ``0x1234`` / ``0x1337``
Revision / class   ``0x01`` / ``0x0302`` (3D controller)
BAR0               1 MiB, 64-bit, non-prefetchable control MMIO
BAR2               ``vram_size`` bytes, 64-bit, prefetchable VRAM
BAR4               64 KiB, 32-bit, non-prefetchable doorbells
Interrupt pin      INTA#; RVOS uses INTx through PLIC
================== ================================================

QEMU registers MSI and four MSI-X capability vectors, but the current RVOS
driver does not enable message interrupts.  Completion, DMA, error, and
managed-fault status bits are masked through BAR0 and asserted on INTx.
Across six functions the platform swizzles INTA# onto PLIC lines 14--17;
some functions share a line, so the driver checks each device's status.
The capability declaration does not imply that MSI-X vectors are used.

Configuration and execution
---------------------------

``-device gpgpu,vram_size=SIZE,num_cus=N,warps_per_cu=M,warp_size=W``
retains the legacy QEMU properties used for capability reporting.  Their
class defaults are 64 MiB, 4, 4, and 32 respectively.  The RV32 interpreter
uses a fixed 32-lane software Warp (``GPGPU_WARP_SIZE`` in
``hw/gpgpu/gpgpu_core.h``); changing ``warp_size`` does not resize its lane
arrays or turn it into a hardware configurable Warp.  The normal project
launch additionally configures eight Warp workers, eight Host Fast workers,
eight resident Warp slots per worker, and model memory latency 32 cycles.
``warp_workers`` is validated to exactly eight; resident slots may be
configured from 1 through 32.

The RV32IMF SIMT interpreter keeps per-lane registers and program counters.
It schedules the lowest active PC mask in a Warp and can hold multiple
resident Warps on each of eight persistent workers.  Load values are fixed
at issue and retire after model latency; a recoverable managed fault waits
only the affected resident Slot.  Model cycles are simulation counters,
not host nanoseconds or measured physical GPU cycles.  Qwen's selected
operators instead use Host Fast code and a dedicated asynchronous worker;
other Fast operators retain their implemented synchronous path.

Grid and block dimensions are supplied in ``GPGPUCommand``.  The device
checks geometry (at most 1024 threads per block and 1,048,576 grid blocks)
and uses GPUVA through a context's two-level device page table.  The
64 KiB GPU page is indexed by VA bits ``[31:24]`` and ``[23:16]``.  CPU
Sv39 mappings are independent; an ordinary GPU leaf resolves only to BAR2
VRAM.  Managed memory is a narrower same-numeric-VA scheme that migrates
64 KiB blocks between RAM and VRAM with exclusive ownership and replayable
RV32 faults.  It does not permit direct GPU access to host backing or
concurrent CPU/GPU access.

BAR0 control and status
-----------------------

All device registers are little-endian 32-bit MMIO.  A 64-bit quantity is
read or written through its ``LO`` and ``HI`` offsets, not an 8-byte MMIO
transaction.  The table gives the primary windows; exact offsets and bit
definitions are in ``shared/gpgpu_abi.h``.  ``DEV_CAPS`` at ``0x0008``
reports the wire ABI in this implementation, while geometry properties are
exposed separately by the device model.

============= =============================================================
BAR0 range    Current role
============= =============================================================
``0x0000``    Device ID, ABI, VRAM size, preload and sincos ranges
``0x0100``    Enable, reset, ready/busy/error and error bits
``0x0200``    IRQ enable, pending status and write-one acknowledge
``0x0300``    Direct dispatch setup and Warp worker count
``0x0400``    KMD-controlled physical RAM/VRAM DMA registers
``0x0500``    Compute Ring base, size, head/tail, seqno and control
``0x0540``    Independent Copy Ring and completion timeline
``0x0600``    Aggregate and indexed Fast performance counters
``0x0700``    GPU VM context root, generation, fault and invalidate
``0x0800``    Software SIMT model configuration and cycle counters
``0x0900``    One-record managed-fault mailbox and token action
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

The RVOS KMD uses one Compute Ring and one Copy Ring per PCI function.
Their slots live in that function's VRAM and contain 64-byte
``GPGPUCommand`` records.  The command version remains 1 across wire ABI
updates.  Opcode 1 dispatches a kernel, 2 and 3 perform 1D/2D DMA, 4
records an Event, 5 follows an indirect buffer (IB), and 6 copies between
two VRAM objects on the same card.  IB pages contain at most 64 commands;
Qwen's 219-node pure Compute graph uses four resident IB pages.

``GPGPU_DOORBELL_SUBMIT`` at BAR4 offset ``0x0000`` starts the Compute
queue; ``GPGPU_DOORBELL_COPY_SUBMIT`` at ``0x0004`` starts the Copy queue.
The device uses a deferred QEMU Bottom Half to advance each queue after
the MMIO write.  Each engine owns its head/tail and completed/fault seqno;
RVOS adds an engine-aware Fence and a Stream ticket that retires work in
logical order.  Independent Copy and Compute work may overlap, while a
Stream or Event dependency still orders its visible completion.  An IB's
outer descriptor has the completion identity; internal nodes do not each
allocate a hardware Fence.

Direct dispatch and physical DMA registers remain in BAR0 for the KMD's
controlled operations and diagnostics.  The production asynchronous
kernel path submits ring descriptors, so software must not infer that
writing ``GPGPU_REG_DISPATCH`` is the normal Runtime launch protocol.
For a faulting managed Warp, the Ring head and outer Fence stay pending
while KMD services the mailbox token; final DONE or FAILED consumes the
descriptor exactly once.

Memory and synchronization limits
---------------------------------

BAR2 is a device-private VRAM window, not a CPU allocation pool for
applications.  RVOS creates backing objects (BOs), reserves GPU virtual
addresses, binds BO ranges with permissions, and invalidates context or
range TLB entries when mappings change.  Read-only Qwen model data is
preloaded into VRAM by QEMU and imported by the KMD as a read-only BO.
Pinned host memory supports DMA but cannot be mapped as an ordinary GPU
load/store leaf.  Managed memory instead copies whole 64 KiB blocks and
retries a faulting RV32 instruction; Host Fast access to managed objects
is rejected.

``GPGPU_REG_BARRIER`` and ``GPGPU_REG_THREAD_MASK`` are defined in the
shared header as legacy control-window names.  The current interpreter
does not implement a true block-wide shared-memory barrier or the
previous draft's BALLOT/SHUFFLE register interface.  A 64 KiB shared
memory limit and dispatch field are validation bounds, not proof of a
complete CUDA block shared-memory programming model.  The active lane
mask and divergence behavior are internal interpreter state, not a
software-visible BAR0 synchronization protocol.

Source of truth
---------------

Use ``shared/gpgpu_abi.h`` for wire offsets, flags, opcodes and descriptor
layout; ``hw/gpgpu/gpgpu.c`` for PCI/BARs, rings, IRQ and reset;
``hw/gpgpu/gpgpu_core.c`` for RV32 scheduling; and
``quard-star/os/src/gpgpu_runtime.c`` plus ``gpgpu_umd.c`` for the RVOS
KMD contract.  This file intentionally describes implemented behavior.
The early single-queue, 64-vector MSI-X, register-only dispatch, and
block-barrier descriptions were pre-implementation sketches and are not
the current device contract.

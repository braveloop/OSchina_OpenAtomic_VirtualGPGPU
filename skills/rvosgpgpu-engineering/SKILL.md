---
name: rvosgpgpu-engineering
description: Use for all engineering, code review, optimization, documentation, and debugging work inside the QemuCamp_RV64OS_GPGPU project.
metadata:
  short-description: RVOS GPGPU project engineering rules
---

# RVOS GPGPU Engineering Skill

Use this skill for every task in the `QemuCamp_RV64OS_GPGPU` repository, including code changes, debugging, optimization, documentation, build fixes, performance analysis, README updates, and commit guidance.

## Project identity

This repository is an RVOS + QEMU GPGPU project. Preserve the project’s own RVOS operating system, native KMD/UMD path, QEMU PCI GPGPU device, GPUVM, command ring, fence/IRQ/reset model, SIMT interpreter, Host Fast kernels, and Qwen user-mode inference flow. Do not replace the project with Linux userspace, CUDA runtime, real RTX execution, or a generic emulator design unless the user explicitly asks for a separate experiment.

Use `RVOS` as the project OS name in new or updated text. Do not reintroduce `timeros` naming.

## Authority and reference rules

Do not invent new GPU driver, runtime, graph, memory, scheduler, or ABI designs from scratch when the change resembles existing industry mechanisms. Before material framework changes, compare the local design against official or primary references wherever possible:

- NVIDIA official CUDA documentation for CUDA Runtime/Driver semantics, streams, events, graphs, VMM, memory copy, pinned host memory, synchronization, and launch behavior.
- NVIDIA open kernel modules for KMD-facing concepts that are public there, such as GPU VA spaces, fault/reset style, memory object lifetime, channel/command submission boundaries, and locking patterns.
- AMDGPU Linux kernel driver and official AMD ROCm/HIP documentation for GPUVM, VM_BIND-like concepts, BO/resource lifetime, rings, IBs, fences, scheduler, reset, HIP Graph, streams, and events.
- AMD open-source UMD components, including ROCm/HIP runtime and Mesa/RADV/AMDGPU UMD-style code paths when working on UMD/API façade behavior.
- Linux kernel documentation and source for PCI, DMA, MM, wait queues, scheduler blocking/wakeup, locking, refcounting, file-backed mappings, and driver lifetime rules.

When network or local source inspection is used, record the adopted idea precisely: what was referenced, which concept was used, and what was intentionally not copied because this project is a teaching/QEMU/RVOS implementation rather than a production NVIDIA/AMD driver.

## Code change rules

Prefer small, direct implementations with clear ownership and short hot paths. Do not add repetitive code, parallel fallback mazes, speculative compatibility layers, or broad defensive scaffolding that is not required by the current ABI, tests, or failure model.

Before adding code, check whether an existing helper should be reused or generalized. If two paths share lifecycle, locking, fence, async-copy, stream, event, graph, MMIO, page-table, mapping-cache, worker-pool, or error propagation logic, consolidate the shared part instead of duplicating it.

Avoid over-defensive checks that make the code harder to reason about without protecting a real boundary. Keep necessary validation at trust boundaries:

- UAPI request version, size, reserved fields, owner/context handle, generation, permissions, and user pointer access.
- KMD object lifetime, refcount/in-flight/graph_refs, BO/imported/read-only rules, GPUVA range, PTE permissions, VM/reset generation, and rollback.
- Device wire ABI version, opcode, flags, seqno ordering, geometry bounds, VRAM bounds, and fault/reset reporting.

Do not scatter the same validation again in every internal helper once the invariant is established. State the invariant with a short comment when useful.

When replacing a framework, delete the obsolete framework in the same change. Do not leave old timers, old queue paths, old ABI branches, unused handles, stale compatibility paths, or dead comments behind. If an old path must remain for a real test or public fallback, label it clearly and keep it outside the hot path.

If an attempted fix has failed three times or the same symptom survives three consecutive approaches, stop iterating locally. Reframe the problem by checking NVIDIA/AMD/Linux official implementations or docs for the equivalent mechanism, then explain the corrected model before making the next change.

## Documentation rules

Keep documentation accurate to the current code. Do not exaggerate performance, hardware equivalence, CUDA compatibility, Linux compatibility, concurrency, memory model, or production-driver completeness.

Documentation in `docs/` must be written for a zero-background reader unless the user explicitly asks for a short note. Assume the reader does not yet understand GPU, PCIe, OS, KMD, UMD, CUDA, QEMU, RVOS, page tables, or model inference terminology. Before using any project term, define it in plain Chinese, explain why it exists, where it appears in the source tree, and how it connects to the previous concept. This applies especially to GPUVA, BO, VMA, page table, TLB, command ring, doorbell, fence, IRQ, reset generation, stream, event, graph, IB, Host Fast, SIMT, GEMV, SIMD, pinned host memory, DMA, PCIe bandwidth, QEMU `pci_dma_read/write`, KMD→QEMU paths, and Qwen decode.

For P06 and later feature-oriented documents in `docs/`, start the document with a plain-Chinese feature preface of roughly 230 Chinese characters before the deep implementation walkthrough. This preface must answer: what the new feature/mechanism does, what problem it solves in this RVOS GPGPU project, what role the same idea plays in real GPU systems or drivers, and which source-level path the reader should expect to follow in the body. Apply this to PCI/PCIe, MMIO, VRAM, DMA, command ring, doorbell, fence, IRQ, reset, GatedMLP or other fused operators, GPU page tables/GPUVA/TLB, Stream, Event, Graph/IB, Host Fast, memory pinning, and similar feature additions. Keep the preface concise but sufficiently concrete; the detailed zero-background explanation and code walkthrough still belong in the body.

Write documentation as code-and-explanation interleaved. Avoid pure prose that never anchors in code, and avoid dumping large code blocks without explaining why each state transition, lock, field, and error path exists. When including code, prefer complete logical blocks that a reader could retype, then immediately explain the key fields, invariants, data flow, ownership, and failure behavior. A code block without surrounding explanation is incomplete; an explanation without source-level anchors is also incomplete.

For major design or reproduction documents in `docs/`, the default length requirement is 1200-2000 lines. Do not write a short overview when the user asks for a dedicated P-series document, a reproduction document, or a “from zero” explanation. If the topic is genuinely too small to justify 1200 lines, explicitly say so before writing and keep the document dense rather than padded. Use dense, continuous explanations with useful headings; avoid sparse formatting, excessive blank lines, and many shallow “step 1/step 2” headings. The document should let the user understand and reproduce the development process from the document alone, including the exact source files to read, the core code blocks to retype, and the reasoning that connects each block.

When docs and code disagree, fix the docs or code before finishing. Make clear whether a performance number is a latest run, a historical high-water mark, or a diagnostic failure sample. Do not write a single peak as stable throughput.

Do not include `docs/` changes in Git commits. The user may want docs updated in the working tree, but `docs/` Markdown files are not to be staged or committed unless the user explicitly overrides this rule in the same turn.

## Verification rules

After code changes, verify in proportion to risk. At minimum use syntax/build checks relevant to the touched layer. For framework changes, prefer the project’s normal gates:

- `git diff --check`
- `./build-rvosgpgpu.sh`
- `./run-rvosgpgpu.sh` when runtime/QEMU/RVOS/KMD/UMD behavior changed

Report the exact tests run and the exact pass/fail markers. If performance was measured, report the full context: prompt type, prefill/decode distinction, generated-token count, worker configuration, Graph mode, faults, and whether the number is latest or historical.

Before presenting commit guidance, check `git status --short`. Ensure no `docs/` files are staged or included unless explicitly authorized.

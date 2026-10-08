---
name: rvosgpgpu-engineering
description: Use for all engineering, code review, optimization, documentation, and debugging work inside the OSchina_OpenAtomic_VirtualGPGPU project.
metadata:
  short-description: RVOS GPGPU project engineering rules
---

# RVOS GPGPU Engineering Skill

Use this skill for every task in the `OSchina_OpenAtomic_VirtualGPGPU` repository, including code changes, debugging, optimization, documentation, build fixes, performance analysis, README updates, and commit guidance.

## Highest-priority workspace and execution-location constraints

These rules take priority over the remaining workflow guidance unless the user explicitly overrides them in the current request:

- `/home/brave/OSchina_OpenAtomic_VirtualGPGPU` is the sole source workspace. Edit, statically review, and create commits only on the local machine. Apply every source, script, Skill, and private-documentation change locally first, then synchronize it one way to the private server.
- `/home/rdpuser/OSchina_OpenAtomic_VirtualGPGPU` in the server's `Ubuntu-24.04` WSL2 instance is the sole build, test, and run location. The server is an execution workspace, not a Git workspace: do not transfer `.git` metadata or configure remotes, and never run `git add`, `git commit`, `git push`, or `git pull` there.
- Keep the two managed source worktrees byte-identical by a reviewed manifest and per-file hashes. Never copy server files or generated artifacts back over the local source workspace. Remote build outputs, virtual environments, caches, and logs are execution-state exceptions and remain server-side.
- Do not delete or overwrite unknown remote files without confirmation. A later synchronization may remove only paths recorded in the previous managed manifest, and must move those paths to an external timestamped quarantine instead of deleting them or using repository-root `rsync --delete`.
- When Windows SSH must enter WSL, invoke the modern WSL binary at `C:\Program Files\WSL\wsl.exe` (a verified short-path spelling is acceptable only where Windows command-line quoting requires it).
- The private `docs/` worktree may be synchronized to this private server as managed content, but its Markdown files remain forbidden from Git staging or commits. Do not treat the root `docs` gitlink as a regular file.
- Never transfer Git metadata, local virtual environments, local build/output directories, logs, traces, caches, or other generated state. Transfer large model assets only through the explicit whitelist and verify their checksums before accepting a synchronization.

## Required model routing

Route every repository task through two explicit model stages when the runtime provides agent spawning with model overrides. This is a real agent handoff, not a claim that the current agent can change its own model in place.

1. **Planning stage:** create a planning agent with model `gpt-6-astra` and reasoning effort `high`. It must inspect the relevant current files, identify the smallest correct scope, compare material framework changes with the official NVIDIA/AMD/Intel/Linux sources required below, list invariants and obsolete paths to remove, and define proportionate verification. The planning agent is read-only: it must not edit the working tree.
2. **Execution stage:** after the planning result is available, create an execution agent with model `gpt-6-sol` and reasoning effort `high`. Give it the accepted plan, exact repository state and user constraints. This agent owns implementation, cleanup, builds, tests, and performance measurements.
3. **Final audit:** the primary agent may perform a read-only diff and result audit, then reports the outcome. Material fixes discovered during the audit must go through a new `gpt-6-astra` high planning pass followed by a `gpt-6-sol` high execution pass.

Use the canonical model identifiers exactly as written above. When specifying a model override, do not use a full-history fork mode that rejects overrides; pass a bounded recent-turn fork or no fork and include the necessary task context explicitly in the agent message. Run the two stages sequentially so the executor receives the planner's decisions and does not independently invent a competing design.

Do not silently substitute another model or reasoning effort. If agent spawning, either named model, or the `high` effort setting is unavailable or rejected, stop before making repository changes and tell the user which routing capability failed. Read-only status questions may still be answered, but any requested repository mutation must wait for the required route to become available.

## Project identity

This repository is an RVOS + QEMU GPGPU project. Preserve the project’s own RVOS operating system, native KMD/UMD path, QEMU PCI GPGPU device, GPUVM, command ring, fence/IRQ/reset model, SIMT interpreter, Host Fast kernels, and Qwen user-mode inference flow. Do not replace the project with Linux userspace, CUDA runtime, real RTX execution, or a generic emulator design unless the user explicitly asks for a separate experiment.

Use `RVOS` as the project OS name in new or updated text. Do not reintroduce `timeros` naming.

## Authority and reference rules

Do not invent new GPU driver, runtime, graph, memory, scheduler, or ABI designs from scratch when the change resembles existing industry mechanisms. Before material framework changes, compare the local design against official or primary references wherever possible:

- NVIDIA official CUDA documentation for CUDA Runtime/Driver semantics, streams, events, graphs, VMM, memory copy, pinned host memory, synchronization, and launch behavior.
- NVIDIA open kernel modules for KMD-facing concepts that are public there, such as GPU VA spaces, fault/reset style, memory object lifetime, channel/command submission boundaries, and locking patterns.
- AMDGPU Linux kernel driver and official AMD ROCm/HIP documentation for GPUVM, VM_BIND-like concepts, BO/resource lifetime, rings, IBs, fences, scheduler, reset, HIP Graph, streams, and events.
- AMD open-source UMD components, including ROCm/HIP runtime and Mesa/RADV/AMDGPU UMD-style code paths when working on UMD/API façade behavior.
- Intel's three public driver layers: the Linux `drm/xe` KMD documentation and source for VM_BIND, execution queues, submission, fences, reset and lifetime rules; Mesa's ANV Vulkan and Iris Gallium UMD paths for command-buffer, resource and synchronization ownership; and the oneAPI Level Zero specification together with Intel `compute-runtime` for queues, command lists, events, memory and compute-runtime boundaries. Use the current official projects at `https://docs.kernel.org/gpu/xe/`, `https://docs.mesa3d.org/drivers/anv.html`, `https://docs.mesa3d.org/sourcetree.html`, `https://github.com/oneapi-src/level-zero-spec`, and `https://github.com/intel/compute-runtime`.
- Linux kernel documentation and source for PCI, DMA, MM, wait queues, scheduler blocking/wakeup, locking, refcounting, file-backed mappings, and driver lifetime rules.

Treat all vendor references as generation- and backend-specific evidence, not a universal GPU blueprint. State the Intel generation/backend boundary when it matters (for example Xe versus legacy i915, ANV versus Iris, or Level Zero versus OpenCL), just as NVIDIA and AMD claims must name their applicable architecture/API path. Record the adopted idea precisely and state what was intentionally not copied: this project uses software-resident RV32 warps and deterministic model cycles inside QEMU, not physical NVIDIA SM, AMD CU, Intel Xe EU/thread scheduling, firmware protocols, or production command encodings.

## Code change rules

Prefer small, direct implementations with clear ownership and short hot paths. Do not add repetitive code, parallel fallback mazes, speculative compatibility layers, or broad defensive scaffolding that is not required by the current ABI, tests, or failure model.

Before adding code, check whether an existing helper should be reused or generalized. If two paths share lifecycle, locking, fence, async-copy, stream, event, graph, MMIO, page-table, mapping-cache, worker-pool, or error propagation logic, consolidate the shared part instead of duplicating it.

Avoid over-defensive checks that make the code harder to reason about without protecting a real boundary. Keep necessary validation at trust boundaries:

- UAPI request version, size, reserved fields, owner/context handle, generation, permissions, and user pointer access.
- KMD object lifetime, refcount/in-flight/graph_refs, BO/imported/read-only rules, GPUVA range, PTE permissions, VM/reset generation, and rollback.
- Device wire ABI version, opcode, flags, seqno ordering, geometry bounds, VRAM bounds, and fault/reset reporting.

Do not scatter the same validation again in every internal helper once the invariant is established. State the invariant with a short comment when useful.

When replacing a framework, delete the obsolete framework in the same change. Do not leave old timers, old queue paths, old ABI branches, unused handles, stale compatibility paths, or dead comments behind. If an old path must remain for a real test or public fallback, label it clearly and keep it outside the hot path.

If an attempted fix has failed three times or the same symptom survives three consecutive approaches, stop iterating locally. Reframe the problem by checking NVIDIA/AMD/Intel/Linux official implementations or docs for the equivalent mechanism, then explain the corrected model before making the next change.

## Documentation rules

Treat paragraph density as a hard quality gate rather than a cosmetic preference. A normal explanatory paragraph must organize one question or mechanism into 3-6 connected sentences, normally covering its definition or precondition, action or state change, result, and failure boundary. Do not write three consecutive standalone prose paragraphs that are each shorter than 60 characters and end in a full stop; do not insert two or more consecutive blank lines; and do not repeat the same sentence template six or more times. A list is not a loophole: use bullets only for genuinely parallel choices, fields, checks, or outcomes, and introduce and close the list with mechanism-level explanation when the reader needs causality.

The following sparse patterns are specifically forbidden: putting “entry parsing”, “matrix validation”, “worker completion”, “traffic statistics”, or “source location” into separate one-sentence paragraphs; placing every condition or action under headings such as “4.4” and “4.5” as its own short paragraph; and rendering a test sequence as one prose paragraph per step. Merge conditions, actions, state transitions, results, and failure handling that belong to the same mechanism into one 3-6 sentence paragraph, or use a real comparison table or parallel list. A source path must be embedded in the paragraph that explains why the file matters, or used to introduce a nearby code block; it must never hang alone as a “source location” line. Merge shallow subsections that contain only a few sentences into their parent mechanism instead of using headings to manufacture structure.

Do not improve density by merely deleting blank lines and gluing unrelated sentences into a wall of text. Preserve one-question-per-paragraph organization, keep continuous prose within the 20-line limit, and split at real changes of ownership, state, or failure mode. Code blocks should normally stay within 60 lines; split a longer block at logical boundaries, or state immediately before it why the block is indivisible. Every code block must be followed immediately by 3-6 connected sentences explaining inputs, outputs, ownership, invariants, state transitions, and failure behavior, rather than by several isolated caption-like lines.

Keep documentation accurate to the current code. Do not exaggerate performance, hardware equivalence, CUDA compatibility, Linux compatibility, concurrency, memory model, or production-driver completeness.

Use [`docs/移植-P32-CPU与GPU软件一致性和可恢复缺页迁移复现.md`](../../docs/移植-P32-CPU与GPU软件一致性和可恢复缺页迁移复现.md) as the primary layout, paragraph-density, and section-depth standard for major `docs/` work. Read it completely before drafting or substantially revising a P-series document. Use [`docs/移植-P28-CUDA-Graph捕获实例化与批量执行.md`](../../docs/移植-P28-CUDA-Graph捕获实例化与批量执行.md) only as the reference for code-and-explanation rhythm. Neither document is a factual template: choose headings that answer the current document's real questions, and do not mechanically copy section counts or technical claims.

Interleave code and explanation at natural logic boundaries. Keep a code block to about 50-60 lines or less; if one indivisible block must be longer, state why it cannot be split. Immediately follow each block with 3-6 sentences explaining inputs, outputs, ownership, invariants, state transitions, and failure behavior. Keep continuous prose to at most 20 physical lines, and never emit hundreds of consecutive lines of either code or prose. Replace repeated field/opcode templates with compact grouped tables plus one mechanism-level explanation; do not repeat a fixed sentence frame for every field or instruction.

Documentation in `docs/` must be written for a zero-background reader unless the user explicitly asks for a short note. Assume the reader does not yet understand GPU, PCIe, OS, KMD, UMD, CUDA, QEMU, RVOS, page tables, or model inference terminology. Before using any project term, define it in plain Chinese, explain why it exists, where it appears in the source tree, and how it connects to the previous concept. This applies especially to GPUVA, BO, VMA, page table, TLB, command ring, doorbell, fence, IRQ, reset generation, stream, event, graph, IB, Host Fast, SIMT, GEMV, SIMD, pinned host memory, DMA, PCIe bandwidth, QEMU `pci_dma_read/write`, KMD→QEMU paths, and Qwen decode.

For P04 and later feature-oriented documents in `docs/`, start the document with a plain-Chinese feature preface of roughly 230 Chinese characters before the deep implementation walkthrough. This preface must answer: what the new feature/mechanism does, what problem it solves in this RVOS GPGPU project, what role the same idea plays in real GPU systems or drivers, and which source-level path the reader should expect to follow in the body. Apply this to PCI/PCIe, MMIO, VRAM, DMA, command ring, doorbell, fence, IRQ, reset, GatedMLP or other fused operators, GPU page tables/GPUVA/TLB, Stream, Event, Graph/IB, Host Fast, memory pinning, and similar feature additions. Keep the preface concise but sufficiently concrete; the detailed zero-background explanation and code walkthrough still belong in the body.

Write documentation as code-and-explanation interleaved. Avoid pure prose that never anchors in code, and avoid dumping large code blocks without explaining why each state transition, lock, field, and error path exists. When including code, prefer complete logical blocks that a reader could retype, then immediately explain the key fields, invariants, data flow, ownership, and failure behavior. A code block without surrounding explanation is incomplete; an explanation without source-level anchors is also incomplete.

For major design or reproduction documents in `docs/`, the default length requirement is 1200-2000 lines. Do not write a short overview when the user asks for a dedicated P-series document, a reproduction document, or a “from zero” explanation. If the topic is genuinely too small to justify 1200 lines, explicitly say so before writing and keep the document dense rather than padded. Use dense, continuous explanations with useful headings; avoid sparse formatting, excessive blank lines, and many shallow “step 1/step 2” headings. The document should let the user understand and reproduce the development process from the document alone, including the exact source files to read, the core code blocks to retype, and the reasoning that connects each block.

When docs and code disagree, fix the docs or code before finishing. Make clear whether a performance number is a latest run, a historical high-water mark, or a diagnostic failure sample. Do not write a single peak as stable throughput.

Do not include `docs/` changes in Git commits. The user may want docs updated in the working tree, but `docs/` Markdown files are not to be staged or committed unless the user explicitly overrides this rule in the same turn.

## Verification rules

Before diagnosing any server build, test, or run failure, read [`references/test-failure-ledger.md`](references/test-failure-ledger.md). After resolving a new failure, append a concise row with date, stage/test, symptom, root cause, fix, verification/log, and no credentials or secrets. This ledger prevents rediscovering known causes; it does not replace current logs or justify applying an old fix without matching evidence.

After code changes, verify in proportion to risk. At minimum use syntax/build checks relevant to the touched layer. For framework changes, prefer the project’s normal gates:

- `git diff --check`
- `./rvosgpgpu.sh build`
- `./rvosgpgpu.sh run` when runtime/QEMU/RVOS/KMD/UMD behavior changed

Report the exact tests run and the exact pass/fail markers. If performance was measured, report the full context: prompt type, prefill/decode distinction, generated-token count, worker configuration, Graph mode, faults, and whether the number is latest or historical.

Before presenting commit guidance, check `git status --short`. Ensure no `docs/` files are staged or included unless explicitly authorized.

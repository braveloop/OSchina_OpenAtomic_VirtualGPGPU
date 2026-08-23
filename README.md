# RVOS GPGPU delivery

This bundle contains the three source trees used by the RVOS GPGPU system:

- `camp-rvosgpgpu`: QEMU 10.2.50, quard-star machine and GPGPU device.
- `linux-gpgpu-reference`: RV32 kernels, Linux reference Runtime and model tools.
- `quard-star`: OpenSBI, timeros and the native Qwen2-0.5B Runtime.

The default test asks Qwen2-0.5B-Instruct `你好` through the locked chat
template. timeros must generate eight greedy tokens matching the FP32 PyTorch
oracle. The expected decoded response is `你好！有什么可以帮助你的吗？`.
It then asks `请用一句话解释为什么天空是蓝色的。` with no expected-answer
array, records the tokens produced by the device argmax, and reports in-guest
prefill/TTFT, decode, and end-to-end throughput.

## Ubuntu 24.04

Assign WSL at least 8 GiB RAM, keep at least 4 GiB `MemAvailable` before the
model run, and reserve about 15 GiB disk space.

```bash
./rvosgpgpu.sh deps
./rvosgpgpu.sh all
```

`deps` installs the Ubuntu packages and the pinned tokenizer environment. `all`
checks the immutable model assets, builds QEMU 10 and timeros, runs the 17
device QTests plus eight KMD/ABI QTests, boots quard-star with 4 GiB VRAM, and
verifies the complete Qwen chat token sequence, executes the independent
no-oracle prompt, checks GPGPU performance counters, and exercises the timeros
scheduler-level GPU block/IRQ-wakeup path.
The 4 GiB BAR2 remains ABI-visible, while model weights use a private
file-backed mapping instead of a second anonymous copy. The default eight
fast-kernel workers split independent output columns without changing each
FP32 reduction order.
Build and run may also be invoked separately:

```bash
./rvosgpgpu.sh build
./rvosgpgpu.sh run
```

The final success lines are:

```text
RVOSGPGPU_BUILD_PASS qemu=10.2.50 fw=33554432
TIMEROS_OUTPUT_TEXT=你好！有什么可以帮助你的吗？
TIMEROS_CHALLENGE_TEXT=天空之所以是蓝色的，...
RVOSGPGPU_MEMORY guest=1G fast_threads=8 peak_kib=... anon_kib=... file_kib=... swap_kib=0
RVOSGPGPU_KMD_PASS plic=claim-ack-complete ras=hang-reset-generation perf=gated-mlp-counters scheduler=blocked-irq-wake spurious=0
RVOSGPGPU_RUN_PASS qtest=17/17 qwen_tokens=8 challenge=generated faults=0
```

`TIMEROS_CHALLENGE_TEXT` is decoded from the generated token log; the run
script now fails instead of substituting fixed text when the local tokenizer
is unavailable. Throughput interpretation and the latest measurements are in
`docs/移植-P20-Qwen多问题真实性与吞吐复现.md`.

The current delivery stores normal `.c`, `.h`, and `.cpp` source names. There
is no `.src` transport layer, extension-restoration step, or source checksum
manifest. The source tree is compiled and tested directly. Immutable model
assets are still checked against `model-assets/SHA256SUMS` before every build.

After transfer, the intended storage layout is one directory only:

```text
/home/<user>/QemuCamp_RV64OS_GPGPU/
	camp-rvosgpgpu/  linux-gpgpu-reference/  quard-star/  model-assets/  docs/
	rvosgpgpu.sh  build-rvosgpgpu.sh  run-rvosgpgpu.sh  README.md
```

The storage board is not a build target. Copy the normal source tree into WSL,
then use the project scripts to verify, build, test, and run it.

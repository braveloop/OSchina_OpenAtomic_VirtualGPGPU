# 第57章：Host Fast异步算子实现

配套程序：U56；运行时使用 `UNIT=56`。

[U55](56-six-card-sharding.md) 已用顺序分片验证卡身份与层间交接；U56 在私有确定性小形状上加入 Host Fast GEMV+bias 与 residual。Fast 经 TuWorkerPool 计算引擎接纳命令，沿用 GPUVM、Stream/Event、Fence、Bottom Half、IRQ 和 reset generation。固定程序验证异步完成和 reset 寿命；这两个受限操作按既有映射与队列合同访问数据。

这里的 U56 reference `examples/tutorial/reference/device/tu_fast.c` 用受限形状的标量 C 循环，没有显式 AVX2 intrinsic。正式 QEMU 设备的 `tgpgpuos/hw/gpgpu/gpgpu_fast.c` 才有按宿主能力选择的 AVX2 路径，八列广播与累加的具体过程见 {ref}`第 06 章 Host Fast与AVX2 <host-fast-avx2>`。两者涉及“宿主执行 Fast 算子”这一共同概念，却使用不同的标签、参数形状和实现边界，不能把 U56 私有镜像当成正式 Fast ABI，也不能把正式 AVX2 代码说成 U56 的验收内容。

```bash
make -C examples/tutorial run UNIT=56 PROFILE=reference DEVICES=1
make -C examples/tutorial run UNIT=56 PROFILE=reference DEVICES=6
make -C examples/tutorial build UNIT=56 PROFILE=development DEVICES=1
```

U56 把设备等级提升到 25，累计 marker 数为 57；U53–U55 仍保持等级 24。主链是 H2D → Fast GEMV → Event record → 另一 Stream wait → Fast residual → D2H。下文按边界、数值顺序和资源失败路径展开。

## 1. 私有标签与预检

### 1. 私有标签的范围

`examples/tutorial/support/tu_device_abi.h` 第 43–53 行：

```c
#define TU_GPU_CTA_LOCAL_MASK             0x1fff

/* U56 private Host Fast image.  Only the bounded GEMV and residual shapes
 * are recognized; this is not a public kernel ABI or a Qwen capability. */
#define TU_FAST_MAGIC                     0x54534654U
#define TU_FAST_VERSION                   1U
#define TU_FAST_GEMV                      1U
#define TU_FAST_RESIDUAL                  2U

/* U16/15 private two-level GPU-VA wire subset.  U14 BO handles and U15
 * reservations do not by themselves enable this device translation path. */
```

Fast 标签只属于 U56 的私有设备合同，不进入公开 GPGPU 命令 ABI。
版本与操作码限定为 GEMV 和 residual，未知值在 Module 装载时拒绝。
本章沿已有 Host Fast 命令与 Worker 生命周期接入受检形状，正式 Qwen 权重路径在 U59 验收。
设备等级到 25 才开放该路径，旧等级仍走原有 RV32 解释器。

### 2. Module 装载时核对标签

`examples/tutorial/reference/kernel/module.c` 第 375–410 行：

```c
    TuModule *module = NULL;
    TuModuleWorkspace *workspace;
    int status;
#if TU_HAS_UNIT_56
    u32 fast_op = 0;
#endif

    if (!owner || !module_handle || !image || !image_bytes ||
        image_bytes > TU_MODULE_IMAGE_MAX || (image_bytes & 3U) ||
        param_bytes > TU_MODULE_PARAMS_MAX || (entry_offset & 3U) ||
        entry_offset >= image_bytes)
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_56
    if (image_bytes >= sizeof(u32)) {
        u32 tag[4] = {0};
        u32 head;
        memcpy(&head, image, sizeof(head));
        if (head == TU_FAST_MAGIC) {
            if (image_bytes >= sizeof(tag))
                memcpy(tag, image, sizeof(tag));
            if (image_bytes != 4U * sizeof(u32) ||
                tag[1] != TU_FAST_VERSION || tag[3] || entry_offset ||
                (tag[2] != TU_FAST_GEMV &&
                 tag[2] != TU_FAST_RESIDUAL) ||
                param_bytes != (tag[2] == TU_FAST_GEMV ? 28U : 16U))
                return TU_UAPI_INVALID;
            fast_op = tag[2];
        }
    }
#endif
    *module_handle = 0;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    workspace = tu_module_workspace(context);
    if (workspace && workspace->active && !workspace->modules) {
```

标签仅在模块镜像恰好是四个字且版本、操作码、参数长度匹配时有效。
镜像从 U 态复制到内核缓冲后再读取，避免直接解引用不可信用户指针。
错误标签在分配 Module 私有 BO 前被拒绝，不会留下半构造资源。
普通 RV32 镜像仍保留原来的装载行为。

### 3. GPUVA范围校验

`examples/tutorial/reference/kernel/module.c` 第 705–748 行：

```c
static int tu_fast_check_span(TuTask *owner, TuContext *context,
                              u32 address, u32 bytes, u32 access)
{
    TuVmCopyEndpoint endpoint;
    int status;

    if (address < (1U << TU_VM_PAGE_SHIFT) || (address & 3U) || !bytes ||
        bytes > (1U << TU_VM_PAGE_SHIFT) -
                (address & ((1U << TU_VM_PAGE_SHIFT) - 1U)))
        return TU_UAPI_INVALID;
    status = tu_gpu_vm_copy_endpoint_acquire(owner, context, address,
                                              bytes, access, &endpoint);
    if (status == TU_UAPI_OK)
        tu_gpu_vm_copy_endpoint_release(&endpoint);
    return status;
}

static int tu_fast_check_params(TuTask *owner, TuContext *context,
                                 u32 op, const void *params, u32 bytes)
{
    u32 p[7] = {0};
    u32 k, n;
    int status;

    if (!params || bytes != (op == TU_FAST_GEMV ? 28U : 16U))
        return TU_UAPI_INVALID;
    memcpy(p, params, bytes);
    if (op == TU_FAST_GEMV) {
        k = p[4];
        n = p[5];
        if (!k || !n || k > 32U || n > 32U || k * n > 256U ||
            p[6] > 1U)
            return TU_UAPI_INVALID;
        status = tu_fast_check_span(owner, context, p[0], k * n * 4U,
                                     TU_VM_ACCESS_R);
        if (status != TU_UAPI_OK)
            return status;
        status = tu_fast_check_span(owner, context, p[1], k * 4U,
                                     TU_VM_ACCESS_R);
        if (status != TU_UAPI_OK)
            return status;
        if (p[6]) {
            status = tu_fast_check_span(owner, context, p[2], n * 4U,
                                         TU_VM_ACCESS_R);
```

预检先核对地址对齐、非零跨度和单个 64 KiB 页内连续性。
随后使用既有 GPU VM mapping/permission 查找与 BO lease，临时引用立刻释放。
输出需要写权限，权重、输入和 bias 需要读权限。
这个内核侧预检可同步拒绝只读或越界参数，worker 仍会对实际页表快照再验证一次。

### 4. 两种算子的有界形状

`examples/tutorial/reference/kernel/module.c` 第 749–792 行：

```c
            if (status != TU_UAPI_OK)
                return status;
        }
        return tu_fast_check_span(owner, context, p[3], n * 4U,
                                   TU_VM_ACCESS_W);
    }
    n = p[3];
    if (!n || n > 32U)
        return TU_UAPI_INVALID;
    status = tu_fast_check_span(owner, context, p[0], n * 4U,
                                 TU_VM_ACCESS_R);
    if (status != TU_UAPI_OK)
        return status;
    status = tu_fast_check_span(owner, context, p[1], n * 4U,
                                 TU_VM_ACCESS_R);
    if (status != TU_UAPI_OK)
        return status;
    return tu_fast_check_span(owner, context, p[2], n * 4U,
                               TU_VM_ACCESS_W);
}
#endif

static int tu_module_job_dispatch(TuModuleJob *job)
{
    TuModule *module = job->module;
    int status = tu_gpu_vm_submit_fenced(job->owner, job->context_handle,
                                          module->va + module->entry_offset,
                                          module->workspace->va, job->grid,
                                          job->block, job->shared,
                                          &job->ticket);

    if (status == TU_UAPI_BUSY) {
#if TU_HAS_UNIT_36
        job->ticket = 0; /* Reserve was rolled back before publication. */
        job->state = TU_MODULE_JOB_DISPATCH_READY;
        return TU_UAPI_NOT_READY;
#endif
    }
    if (status != TU_UAPI_OK)
        return tu_module_job_finish(job, status);
    job->state = TU_MODULE_JOB_RUNNING;
    return TU_UAPI_NOT_READY;
}

```

GEMV 限制 K、N 各不超过 32 且乘积不超过 256。
bias 开关必须是零或一，关闭时不读取 bias 地址。
residual 的长度限定在 1..32，三个 span 都按实际字节数检查。
非法形状不会占用 Stream 队列或触发设备故障。

## 2. Worker 内的受限执行

### 5. 物理访问的单一入口

`examples/tutorial/reference/device/tu_fast.c` 第 1–40 行：

> **示意片段**：说明 Fast 数值读取经统一 GPUVM 翻译入口验证权限与范围。

```c
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "tu_fast.h"

static bool fast_span(TuVmRun *vm, uint32_t va, uint32_t bytes,
                      uint32_t access, uint64_t *physical)
{
    return va >= (1U << TU_VM_PAGE_SHIFT) && !(va & 3U) &&
           tu_vm_translate(vm, va, bytes, access, true, physical);
}

static bool fast_read(TuVmRun *vm, uint64_t physical, void *out,
                      uint32_t bytes)
{
    return tu_memory_read(vm->memory, physical, out, bytes);
}

static bool fast_write(TuVmRun *vm, uint64_t physical, const void *data,
                       uint32_t bytes)
{
    return tu_memory_write(vm->memory, physical, data, bytes);
}

static void fast_shape_fault(TuVmRun *vm, uint32_t va)
{
    if (vm->fault && !vm->fault->valid)
        *vm->fault = (TuVmFault){.va = va, .context = vm->snapshot->context,
                                 .access = TU_VM_ACCESS_R,
                                 .reason = TU_VM_REASON_RANGE,
                                 .valid = true};
}

int tu_fast_execute(TuVmRun *vm, const GPGPUCommand *command,
                    const uint32_t *generation, uint32_t admitted)
{
    uint32_t tag[4], p[7];
    uint64_t code, args, w, x, b = 0, y;
    uint32_t k, n, count;
    float result[32];

```

Host Fast 不能把 GPUVA 直接当作主机指针。
每段数组先经过页表翻译，实际读写再调用统一内存访问接口。
形状故障写入私有 VM fault 记录，沿计算引擎的原有失败路径上报。
镜像识别与数值执行是同一受限文件，不存在任意 host 函数指针派发。

### 6. 代码标签与参数快照

`examples/tutorial/reference/device/tu_fast.c` 第 41–80 行：

```c
    /* The speculative tag read must not turn an ordinary RV32 image into a
     * Fast fault or change its TLB/fault observations. */
    if (!vm->snapshot->translated || command->kernel_addr > UINT32_MAX ||
        !tu_vm_translate(vm, command->kernel_addr, sizeof(tag),
                         TU_VM_ACCESS_X, false, &code) ||
        !fast_read(vm, code, tag, sizeof(tag)) ||
        tag[0] != TU_FAST_MAGIC)
        return -1;
    if (tag[1] != TU_FAST_VERSION || tag[3] ||
        (tag[2] != TU_FAST_GEMV && tag[2] != TU_FAST_RESIDUAL) ||
        command->version != GPGPU_CMD_VERSION ||
        command->opcode != GPGPU_CMD_DISPATCH ||
        command->grid_dim[0] != 1U || command->grid_dim[1] != 1U ||
        command->grid_dim[2] != 1U || command->block_dim[0] != 32U ||
        command->block_dim[1] != 1U || command->block_dim[2] != 1U ||
        command->shared_mem_size || command->kernel_args > UINT32_MAX) {
        fast_shape_fault(vm, (uint32_t)command->kernel_args);
        return 0;
    }
    count = tag[2] == TU_FAST_GEMV ? 7U : 4U;
    if (!fast_span(vm, (uint32_t)command->kernel_args, count * 4U,
                   TU_VM_ACCESS_R, &args) ||
        !fast_read(vm, args, p, count * 4U))
        return 0;
    if (tag[2] == TU_FAST_GEMV) {
        k = p[4];
        n = p[5];
        if (!k || !n || k > 32U || n > 32U || k * n > 256U ||
            p[6] > 1U || !fast_span(vm, p[0], k * n * 4U,
                                     TU_VM_ACCESS_R, &w) ||
            !fast_span(vm, p[1], k * 4U, TU_VM_ACCESS_R, &x) ||
            (p[6] && !fast_span(vm, p[2], n * 4U,
                                 TU_VM_ACCESS_R, &b)) ||
            !fast_span(vm, p[3], n * 4U, TU_VM_ACCESS_W, &y)) {
            fast_shape_fault(vm, p[3]);
            return 0;
        }
        for (uint32_t col = 0; col < n; ++col) {
            float acc = 0.0f;
            if (p[6] && !fast_read(vm, b + col * 4U, &acc, 4U))
```

推测性代码标签读取使用 execute 权限，但不修改普通 RV32 的 fault/TLB 观测。
只有 magic、版本、操作码和几何形状都正确，才选择 Fast 执行。
参数区也通过 GPU VM 读权限翻译，不能绕过 Module workspace 的映射。
错误或未翻译的普通镜像退回 RV32 解释器。

### 7. FP32顺序与复位

FP32 运算保持受检求值顺序；`reset` 发生时取消未完成的 Fast 工作，对应实现见 `examples/tutorial/reference/device/tu_fast.c` 第 81–120 行：

```c
                return 0;
            for (uint32_t row = 0; row < k; ++row) {
                float lhs, rhs;
                volatile float product;

                if (qatomic_read(generation) != admitted)
                    return 0;
                if (!fast_read(vm, w + (row * n + col) * 4U,
                               &lhs, 4U) ||
                    !fast_read(vm, x + row * 4U, &rhs, 4U))
                    return 0;
                product = lhs * rhs;
                acc = acc + product; /* Separate RNE multiply and add. */
            }
            result[col] = acc;
        }
    } else {
        n = p[3];
        if (!n || n > 32U ||
            !fast_span(vm, p[0], n * 4U, TU_VM_ACCESS_R, &w) ||
            !fast_span(vm, p[1], n * 4U, TU_VM_ACCESS_R, &x) ||
            !fast_span(vm, p[2], n * 4U, TU_VM_ACCESS_W, &y)) {
            fast_shape_fault(vm, p[2]);
            return 0;
        }
        for (uint32_t col = 0; col < n; ++col) {
            float lhs, rhs;

            if (qatomic_read(generation) != admitted)
                return 0;
            if (!fast_read(vm, w + col * 4U, &lhs, 4U) ||
                !fast_read(vm, x + col * 4U, &rhs, 4U))
                return 0;
            result[col] = lhs + rhs;
        }
    }
    if (qatomic_read(generation) != admitted)
        return 0;
    return fast_write(vm, y, result, n * 4U) ? 1 : 0;
}
```

每个输出列先取 bias，再按行序分别做乘法与加法，避免 FMA 改变 U48 的舍入序。
residual 逐元素相加，并在写目标前完成所有输入读取。
每轮检查工作代次，reset 后不能继续发布旧结果。
最终写入经 TuMemory，不能持有裸 VRAM 指针跨越设备内存规则。

### 8. 沿用计算 worker

`examples/tutorial/reference/device/tu_worker.c` 第 235–283 行：

> **示意片段**：说明 Fast 作业沿用 Compute Worker 出队与完成通知。

```c
            qemu_cond_wait(&pool->wake, &pool->lock);
        if (pool->stopping) {
            qemu_mutex_unlock(&pool->lock);
            return NULL;
        }
        cta = pool->next_cta[id];
        pool->next_cta[id] += TU_WORKER_COUNT;
        ++pool->jobs_started[id];
        ++pool->running;
#if TU_STAGE >= 17
        if (pool->trace.status != TU_ENGINE_TRACE_RUNNING) {
            TuEngineTrace next = pool->trace;

            next.begin_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            next.status = TU_ENGINE_TRACE_RUNNING;
            tu_worker_trace_publish(pool, &next);
        }
#endif
        command = pool->command;
#if TU_STAGE >= 14
        snapshot = pool->vm_snapshot;
        vm = (TuVmRun) {
            .vram = pool->vram,
            .vram_size = pool->vram_size,
#if TU_STAGE >= 17
            .memory = pool->memory,
#endif
            .snapshot = &snapshot,
            .tlb = TU_STAGE >= 15 ? &pool->tlb[id] : NULL,
            .fault = &vm_fault,
            .counts = &vm_counts,
#if TU_STAGE >= 19
            .wait_opaque = &wait_context,
            .wait_fault = tu_worker_wait_fault,
#endif
        };
#endif
        generation = pool->dispatch_generation;
#if TU_STAGE >= 22
        if (pool->cycle && pool->cycle->armed && cta == 0) {
            tu_cycle_emit(pool->cycle, TU_CYCLE_WORKER_BEGIN,
                          id, 0, 0, 0, 0, 0, 0);
            tu_cycle_emit(pool->cycle, TU_CYCLE_RESIDENT,
                          id, 0, 0, 0, 0, 0, 0);
        }
#endif
        qemu_mutex_unlock(&pool->lock);

#if TU_STAGE >= 25
```

worker 从现有计算队列获得命令、VM 快照、代次与引擎票据。
Fast 与 RV32 共用同一异步 worker 线程，不创建旁路同步执行线程。
trace 开始时间与 dispatch 身份在选择执行器之前固定。
Copy Engine、Fence 和 IRQ 的下游完成链没有被替换。

### 9. 完成与错误退休

`examples/tutorial/reference/device/tu_worker.c` 第 284–332 行：

```c
        int fast = tu_fast_execute(&vm, &command, &pool->work_generation,
                                   generation);
        if (fast >= 0)
            passed = fast > 0;
        else
            passed = tu_simt_execute(pool->vram, pool->vram_size, &command,
                                     &stats, cta, &pool->work_generation,
                                     generation, &cancelled_inside,
                                     &vm, pool->cycle, id);
#else
        passed = tu_simt_execute(pool->vram, pool->vram_size, &command,
                                 &stats, cta, &pool->work_generation,
                                 generation, &cancelled_inside
#if TU_STAGE >= 14
                                 , &vm
#endif
#if TU_STAGE >= 22
                                 , pool->cycle, id
#endif
                                 );
#endif

        qemu_mutex_lock(&pool->lock);
#if TU_STAGE >= 22
        if (pool->cycle && pool->cycle->armed && cta == 0) {
            tu_cycle_emit(pool->cycle, TU_CYCLE_RETIRE, id, 0, 0, 0,
                          0, stats.model_cycles, stats.model_cycles);
            tu_cycle_emit(pool->cycle, TU_CYCLE_WORKER_END, id, 0, 0, 0,
                          0, stats.model_cycles, stats.model_cycles);
            tu_cycle_close(pool->cycle, passed && !pool->reset_requested,
                           stats.model_cycles);
        }
#endif
        --pool->running;
        if (passed && !pool->reset_requested && !pool->faulted &&
            generation == qatomic_read(&pool->work_generation)) {
            ++pool->cta_completions;
            tu_worker_merge(&pool->stats, &stats);
#if TU_STAGE >= 14
            pool->vm_counts.hits += vm_counts.hits;
            pool->vm_counts.misses += vm_counts.misses;
#endif
        } else if (pool->reset_requested) {
            if (pool->reset_eligible && cancelled_inside)
                pool->reset_cancel_observed = true;
        } else if (!pool->faulted &&
                   generation == qatomic_read(&pool->work_generation)) {
            /* A real instruction fault invalidates queued and running CTAs;
             * it never publishes the dispatch's success fence. */
```

识别到 Fast 标签才执行有界 C 算子，否则调用原有 SIMT 解释器。
执行结果汇入同一个 pool 的完成、故障与取消分支。
完成 Bottom Half 仍由 worker 安静后调度，Fence/IRQ 因而沿原有链路更新。
Fast 不编造 RV32 issue、Warp PC 或模型周期记录，也不保证更快。

## 3. 用户异步流水

### 10. 测试形状与静态页

`examples/tutorial/tests/user/u56.c` 第 1–48 行：

```c
#include "transformer.h"
#include "tu_device_abi.h"

#define F_W 0U
#define F_X 64U
#define F_B 80U
#define F_Y 96U
#define F_R 112U
#define F_Z 128U
#define F_PAGE 65536U
#define F_READONLY_VA 0x60000U

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static const TuU32 gemv_image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                    TU_FAST_GEMV, 0U};
static const TuU32 add_image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                   TU_FAST_RESIDUAL, 0U};
static const TuU32 bad_image[4] = {TU_FAST_MAGIC, 0U, TU_FAST_GEMV, 0U};
_Alignas(4096) static TuU32 source[F_PAGE / 4U];
_Alignas(4096) static TuU32 result[F_PAGE / 4U];

static void header(TuUapiHeader *h, TuU32 bytes)
{
    h->version = TU_UAPI_VERSION;
    h->size = bytes;
    h->reserved[0] = h->reserved[1] = 0;
}

static TuS64 request(TuU32 op, void *arg, TuU32 bytes)
{
    for (TuU32 i = 0; i < 8192U; ++i) {
        TuS64 status = tu_gpu_request(op, arg, bytes);
        if (status != TU_UAPI_BUSY)
            return status;
        if (tu_user_yield() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_TIMEOUT;
}

static TuS64 stream_op(TuU32 op, TuU64 stream)
{
    TuStreamHandle q = {0};
    header(&q.header, sizeof(q));
    q.stream = stream;
    return request(op, &q, sizeof(q));
```

输入选择四阶单位权重、整数 FP32 输入、bias 和 residual，预期结果可逐字检查。
64 KiB 主机页与 arena 对齐，使异步 H2D/D2H 真正经过 Pin 和 Copy Engine。
私有标签镜像在用户态以四字常量提供，无需生产 Fast 文件。
输出以 poison 初始化，可识别写出目标范围的错误。

### 11. 异步调用封装

`examples/tutorial/tests/user/u56.c` 第 49–96 行：

```c
}

static TuS64 event_op(TuU32 op, TuU64 event, TuU64 stream)
{
    TuEventStreamOp q = {0};
    header(&q.header, sizeof(q));
    q.event = event;
    q.stream = stream;
    return request(op, &q, sizeof(q));
}

static TuS64 module_load(TuU64 context, const TuU32 image[4],
                         TuU32 parameters, TuU64 *module, TuU64 *function)
{
    TuModuleLoad load = {0};
    TuFunctionGet get = {0};
    TuS64 status;

    header(&load.header, sizeof(load));
    load.context = context;
    load.image_uva = (TuU64)(unsigned long)image;
    load.image_bytes = 16U;
    load.param_bytes = parameters;
    status = request(TU_UAPI_MODULE_LOAD, &load, sizeof(load));
    if (status != TU_UAPI_OK)
        return status;
    *module = load.module;
    header(&get.header, sizeof(get));
    get.module = load.module;
    get.name[0] = 'm'; get.name[1] = 'a';
    get.name[2] = 'i'; get.name[3] = 'n';
    status = request(TU_UAPI_FUNCTION_GET, &get, sizeof(get));
    if (status == TU_UAPI_OK)
        *function = get.function;
    return status;
}

static TuS64 unload(TuU64 module)
{
    TuModuleUnload q = {0};
    header(&q.header, sizeof(q));
    q.module = module;
    return request(TU_UAPI_MODULE_UNLOAD, &q, sizeof(q));
}

static TuS64 try_inflight_release(TuTransformer *session, TuU64 *module)
{
    TuModuleUnload unload_request = {0};
```

封装只填 UAPI 结构，不在 CPU 上计算 GEMV。
事件记录和跨流等待使用既有 Stream/Event API。
Module 装载既会检查合法 Fast 镜像，也会拒绝损坏的版本或参数布局。
每个调用的返回码仍由用户测试显式判断。

### 12. 异步资源回收尝试

`examples/tutorial/tests/user/u56.c` 第 97–144 行：

```c
    TuBoDestroy free_request = {0};

    header(&unload_request.header, sizeof(unload_request));
    unload_request.module = *module;
    header(&free_request.header, sizeof(free_request));
    free_request.context = session->context;
    free_request.handle = session->bo;
    {
        TuS64 status = tu_gpu_request(TU_UAPI_MODULE_UNLOAD,
                                      &unload_request,
                                      sizeof(unload_request));
        if (status == TU_UAPI_OK)
            *module = 0; /* Already retired at this linearization point. */
        else if (status != TU_UAPI_BUSY)
            return TU_UAPI_EXECUTION;
    }
    {
        TuS64 status = tu_gpu_request(TU_UAPI_BO_DESTROY,
                                      &free_request,
                                      sizeof(free_request));
        if (status != TU_UAPI_BUSY)
            return TU_UAPI_EXECUTION;
    }
    return TU_UAPI_OK;
}

static TuS64 pin(void *host, TuU32 access, TuU64 *out)
{
    TuHostRegister q = {0};
    TuS64 status;
    header(&q.header, sizeof(q));
    q.user_va = (TuU64)(unsigned long)host;
    q.bytes = F_PAGE;
    q.access = access;
    status = request(TU_UAPI_HOST_REGISTER, &q, sizeof(q));
    if (status == TU_UAPI_OK)
        *out = q.pin;
    return status;
}

static TuS64 unpin(TuU64 handle)
{
    TuHostUnregister q = {0};
    header(&q.header, sizeof(q));
    q.pin = handle;
    return request(TU_UAPI_HOST_UNREGISTER, &q, sizeof(q));
}

```

用户在 GEMV 已提交后尝试卸载 Module，并尝试销毁仍映射的 arena BO。
若工作仍持有引用，必须返回 BUSY；若已完成，卸载成功也是合法线性化结果。
固定侧另有确定性 prepared-job 引用断言，避免测试只靠竞争窗口。
Pin 与 Stream 也在完成后按逆序释放。

### 13. 只读映射与数据搬运

`examples/tutorial/tests/user/u56.c` 第 145–192 行：

```c
static TuS64 copy(TuTransformer *session, TuU64 stream, TuU64 pin_handle,
                  TuU32 direction)
{
    TuCopyAsync q = {0};
    header(&q.header, sizeof(q));
    q.context = session->context;
    q.stream = stream;
    q.pin = pin_handle;
    q.bo = session->bo;
    q.bytes = F_PAGE;
    q.direction = direction;
    return request(TU_UAPI_COPY_ASYNC, &q, sizeof(q));
}

static TuS64 readonly_open(TuTransformer *session, TuU64 *bo)
{
    TuBoCreate create = {0};
    TuVaReserve reserve = {0};
    TuVmMap map = {0};
    TuS64 status;

    header(&create.header, sizeof(create));
    create.context = session->context;
    create.bytes = F_PAGE;
    status = request(TU_UAPI_BO_CREATE, &create, sizeof(create));
    if (status != TU_UAPI_OK)
        return status;
    *bo = create.handle;
    header(&reserve.header, sizeof(reserve));
    reserve.context = session->context;
    reserve.address = F_READONLY_VA;
    reserve.bytes = F_PAGE;
    status = request(TU_UAPI_VA_RESERVE, &reserve, sizeof(reserve));
    if (status != TU_UAPI_OK || reserve.address != F_READONLY_VA)
        return status == TU_UAPI_OK ? TU_UAPI_EXECUTION : status;
    header(&map.header, sizeof(map));
    map.context = session->context;
    map.address = F_READONLY_VA;
    map.bo_handle = *bo;
    map.bytes = F_PAGE;
    map.permissions = TU_VM_ACCESS_R;
    return request(TU_UAPI_VM_MAP, &map, sizeof(map));
}

static TuS64 readonly_close(TuTransformer *session, TuU64 bo)
{
    TuVmUnmap unmap = {0};
    TuVaRelease release = {0};
```

只读 BO 是独立 GPUVA mapping，用于证明 Fast 输出必须具有写权限。
map 与 unmap 都走正常 VM UAPI，不能修改页表原始字节作弊。
异步复制描述符带 Context、Stream、Pin、BO 与长度。
两条 Stream 的数据依赖由事件建立，不用 host 读回作为中继。

### 14. 会话与错误标签

`examples/tutorial/tests/user/u56.c` 第 193–240 行：

```c
    TuBoDestroy destroy = {0};

    header(&unmap.header, sizeof(unmap));
    unmap.context = session->context;
    unmap.address = F_READONLY_VA;
    unmap.bytes = F_PAGE;
    header(&release.header, sizeof(release));
    release.context = session->context;
    release.address = F_READONLY_VA;
    release.bytes = F_PAGE;
    header(&destroy.header, sizeof(destroy));
    destroy.context = session->context;
    destroy.handle = bo;
    if (request(TU_UAPI_VM_UNMAP, &unmap, sizeof(unmap)) != TU_UAPI_OK ||
        request(TU_UAPI_VA_RELEASE, &release,
                sizeof(release)) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    return request(TU_UAPI_BO_DESTROY, &destroy, sizeof(destroy));
}

static TuS64 launch(TuTransformer *session, TuU64 stream, TuU64 function,
                    const TuU32 *p, TuU32 count)
{
    TuLaunchAsync q = {0};
    header(&q.header, sizeof(q));
    q.context = session->context;
    q.stream = stream;
    q.function = function;
    q.params_uva = (TuU64)(unsigned long)p;
    q.param_bytes = count * 4U;
    q.grid = 1U;
    q.block = 32U;
    return request(TU_UAPI_LAUNCH_ASYNC, &q, sizeof(q));
}

static int run_card(TuU32 card)
{
    TuTransformer session = {0};
    TuStreamCreate a = {0}, b = {0};
    TuEventCreate event = {0};
    TuEventHandle event_destroy = {0};
    TuU64 gm = 0, gf = 0, am = 0, af = 0, src_pin = 0, dst_pin = 0;
    TuU64 readonly_bo = 0;
    TuU64 bad_module = 0, bad_function = 0;
    TuU32 gemv[7] = {TU_TRANSFORMER_VA + F_W,
                     TU_TRANSFORMER_VA + F_X,
                     TU_TRANSFORMER_VA + F_B,
                     TU_TRANSFORMER_VA + F_Y, 4U, 4U, 1U};
```

测试会话仍使用每卡唯一 arena，另外加载两个小 Fast Module。
错误版本和错误参数长度在装载前被拒绝。
合法 GEMV 与 residual 使用同一 VA 布局和显式 K/N/长度。
失败阶段码只用于定位测试接口，不参与设备结果。

### 15. 权限、越界与形状负例

`examples/tutorial/tests/user/u56.c` 第 241–288 行：

```c
    TuU32 add[4] = {TU_TRANSFORMER_VA + F_Y,
                    TU_TRANSFORMER_VA + F_R,
                    TU_TRANSFORMER_VA + F_Z, 4U};
    int failed = 1;

    {
        TuS64 opened = tu_transformer_open(&session, card,
                            tu_user_gpu_transformer_bundle_start,
                            (TuU32)(tu_user_gpu_transformer_bundle_end -
                                    tu_user_gpu_transformer_bundle_start));
        if (opened != TU_UAPI_OK)
            return 100 + (int)session.position * 10 - (int)opened;
    }
    for (TuU32 i = 0; i < F_PAGE / 4U; ++i) {
        source[i] = 0xa5a5a5a5U;
        result[i] = 0U;
    }
    for (TuU32 row = 0; row < 4U; ++row)
        for (TuU32 col = 0; col < 4U; ++col)
            source[F_W / 4U + row * 4U + col] =
                row == col ? 0x3f800000U : 0U;
    source[F_X / 4U + 0U] = 0x3f800000U;
    source[F_X / 4U + 1U] = 0x40000000U;
    source[F_X / 4U + 2U] = 0x40400000U;
    source[F_X / 4U + 3U] = 0x40800000U;
    for (TuU32 i = 0; i < 4U; ++i) {
        source[F_B / 4U + i] = 0x3f800000U;
        source[F_R / 4U + i] = 0x3f800000U;
    }
    failed = 20;
    if (module_load(session.context, bad_image, 28U,
                    &bad_module, &bad_function) != TU_UAPI_INVALID ||
        module_load(session.context, gemv_image, 16U,
                    &bad_module, &bad_function) != TU_UAPI_INVALID ||
        module_load(session.context, gemv_image, 28U,
                    &gm, &gf) != TU_UAPI_OK ||
        module_load(session.context, add_image, 16U,
                    &am, &af) != TU_UAPI_OK)
        goto done;
    failed = 30;
    header(&a.header, sizeof(a)); a.context = session.context;
    header(&b.header, sizeof(b)); b.context = session.context;
    if (request(TU_UAPI_STREAM_CREATE, &a, sizeof(a)) != TU_UAPI_OK ||
        request(TU_UAPI_STREAM_CREATE, &b, sizeof(b)) != TU_UAPI_OK)
        goto done;
    failed = 35;
    if (readonly_open(&session, &readonly_bo) != TU_UAPI_OK)
        goto done;
```

错误参数长度、超出有界 K、跨页输出和只读输出均要求同步 INVALID。
这些输入不应进入计算队列，因此正常流水可以继续在同一 Context 上运行。
只读映射撤销后，原 arena 仍保持读写权限。
真正执行时 worker 会再次核验页表快照，预检不是权限旁路。

### 16. H2D 到 D2H 的依赖链

`examples/tutorial/tests/user/u56.c` 第 289–336 行：

> **示意片段**：说明 H2D、Fast GEMV、Event、residual 和 D2H 的跨流完成顺序。

```c
    {
        TuU32 invalid[7];
        for (TuU32 i = 0; i < 7U; ++i)
            invalid[i] = gemv[i];
        if (launch(&session, a.stream, gf, invalid, 6U) != TU_UAPI_INVALID)
            goto done;
        invalid[4] = 33U;
        if (launch(&session, a.stream, gf, invalid, 7U) != TU_UAPI_INVALID)
            goto done;
        invalid[4] = 4U;
        invalid[3] = TU_TRANSFORMER_VA + F_PAGE - 8U;
        if (launch(&session, a.stream, gf, invalid, 7U) != TU_UAPI_INVALID)
            goto done;
        invalid[3] = F_READONLY_VA;
        if (launch(&session, a.stream, gf, invalid, 7U) != TU_UAPI_INVALID)
            goto done;
    }
    if (readonly_close(&session, readonly_bo) != TU_UAPI_OK)
        goto done;
    readonly_bo = 0;
    failed = 41;
    header(&event.header, sizeof(event)); event.context = session.context;
    if (request(TU_UAPI_EVENT_CREATE, &event, sizeof(event)) != TU_UAPI_OK)
        goto done;
    failed = 42;
    if (pin(source, TU_HOST_ACCESS_READ, &src_pin) != TU_UAPI_OK)
        goto done;
    failed = 43;
    if (pin(result, TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE,
            &dst_pin) != TU_UAPI_OK)
        goto done;
    failed = 50;
    if (copy(&session, a.stream, src_pin, TU_BO_COPY_H2D) != TU_UAPI_OK ||
        launch(&session, a.stream, gf, gemv, 7U) != TU_UAPI_OK)
        goto done;
    if (try_inflight_release(&session, &gm) != TU_UAPI_OK)
        goto done;
    if (
        event_op(TU_UAPI_EVENT_RECORD, event.event, a.stream) != TU_UAPI_OK ||
        event_op(TU_UAPI_STREAM_WAIT_EVENT, event.event,
                 b.stream) != TU_UAPI_OK ||
        launch(&session, b.stream, af, add, 4U) != TU_UAPI_OK ||
        copy(&session, b.stream, dst_pin, TU_BO_COPY_D2H) != TU_UAPI_OK ||
        stream_op(TU_UAPI_STREAM_SYNC, b.stream) != TU_UAPI_OK ||
        stream_op(TU_UAPI_STREAM_SYNC, a.stream) != TU_UAPI_OK)
        goto done;
    failed = 60;
    for (TuU32 i = 0; i < 4U; ++i) {
```

源 Stream 先 H2D，再 Fast GEMV，并记录完成事件。
目标 Stream 等待该事件后执行 Fast residual，最后 D2H。
跨流等待使 residual 不会读取旧的 GEMV 输出。
同步两个 Stream 后才能检查数值与尾部 guard。

### 17. 数值与资源收尾

`examples/tutorial/tests/user/u56.c` 第 337–386 行：

```c
        const TuU32 expected_y[4] = {0x40000000U, 0x40400000U,
                                     0x40800000U, 0x40a00000U};
        const TuU32 expected_z[4] = {0x40400000U, 0x40800000U,
                                     0x40a00000U, 0x40c00000U};
        if (result[F_Y / 4U + i] != expected_y[i] ||
            result[F_Z / 4U + i] != expected_z[i])
            goto done;
    }
    failed = 70;
    for (TuU32 i = (F_Z + 16U) / 4U; i < F_PAGE / 4U; ++i)
        if (result[i] != 0xa5a5a5a5U)
            goto done;
    failed = 0;
done:
    if (readonly_bo && readonly_close(&session, readonly_bo) != TU_UAPI_OK &&
        !failed) failed = 10;
    if (src_pin && unpin(src_pin) != TU_UAPI_OK && !failed) failed = 2;
    if (dst_pin && unpin(dst_pin) != TU_UAPI_OK && !failed) failed = 3;
    if (event.event) {
        header(&event_destroy.header, sizeof(event_destroy));
        event_destroy.event = event.event;
        if (request(TU_UAPI_EVENT_DESTROY, &event_destroy,
                    sizeof(event_destroy)) != TU_UAPI_OK && !failed) failed = 4;
    }
    if (a.stream && stream_op(TU_UAPI_STREAM_DESTROY,
                              a.stream) != TU_UAPI_OK && !failed) failed = 5;
    if (b.stream && stream_op(TU_UAPI_STREAM_DESTROY,
                              b.stream) != TU_UAPI_OK && !failed) failed = 6;
    if (gm && unload(gm) != TU_UAPI_OK && !failed) failed = 7;
    if (am && unload(am) != TU_UAPI_OK && !failed) failed = 8;
    if (tu_transformer_close(&session) != TU_UAPI_OK && !failed) failed = 9;
    return failed;
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    (void)slot;
    header(&query.header, sizeof(query));
    if (request(TU_UAPI_DEVICE_QUERY, &query, sizeof(query)) != TU_UAPI_OK ||
        (query.count != 1U && query.count != 6U) ||
        tu_user_yield() != TU_UAPI_OK)
        return 1;
    for (TuU32 card = 0; card < query.count; ++card) {
        int status = run_card(card);
        if (status)
            return 10 + status;
    }
    return 0;
}
```

四个 GEMV 结果应为 2、3、4、5，residual 后应为 3、4、5、6。
目标后方整页 guard 保持 poison，表明 Fast 没有宽写。
Pin、Event、Stream、Module、只读 BO 与 arena 逐项清理并核对返回码。
两个 Task 与每张可见卡都执行这一闭环。

## 4. 资源引用与 reset

### 18. 作业引用固定

固定程序在异步作业接受时保留 `prepared-job` 引用，避免提交后资源提前释放；代码见 `examples/tutorial/tests/units/u56.c` 第 1–55 行：

```c
#include "tu_test_support.h"
#include "tu_engine_abi.h"
#include "tu_device_abi.h"
#include "context.h"
#include "bo.h"
#include "gpuva.h"
#include "gpu_vm.h"
#include "module.h"
#include "task.h"

static int prepared_hold(u32 card)
{
    static const u32 image[4] = {TU_FAST_MAGIC, TU_FAST_VERSION,
                                 TU_FAST_GEMV, 0U};
    static const char main_name[8] = {'m', 'a', 'i', 'n'};
    static const u32 params[7] = {0x40000U, 0x40040U, 0x40050U,
                                  0x40060U, 4U, 4U, 1U};
    TuTask owner = {0};
    u64 context = 0, bo = 0, va = 0, module = 0, function = 0, job = 0;
    u32 device = ~0U;
    int result = -1;

    owner.slot = 0U;
    owner.generation = 0x5400U + card;
    if (tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
        tu_bo_create(&owner, context, 65536U, &bo) != TU_UAPI_OK ||
        tu_gpuva_reserve(&owner, context, 0x40000U,
                          65536U, &va) != TU_UAPI_OK ||
        tu_gpu_vm_map(&owner, context, va, bo, 0U, 65536U,
                       TU_VM_ACCESS_R | TU_VM_ACCESS_W) != TU_UAPI_OK ||
        tu_module_load(&owner, context, image, sizeof(image),
                       sizeof(params), 0U, &module) != TU_UAPI_OK ||
        tu_module_function_get(&owner, module, main_name,
                               &function) != TU_UAPI_OK ||
        tu_module_job_prepare(&owner, context, function, params,
                              sizeof(params), 1U, 32U, 0U,
                              &job, &device) != TU_UAPI_OK ||
        device != card ||
        tu_module_unload(&owner, module) != TU_UAPI_BUSY ||
        tu_bo_destroy(&owner, context, bo) != TU_UAPI_BUSY ||
        tu_module_job_cancel(job) != TU_UAPI_OK ||
        tu_module_unload(&owner, module) != TU_UAPI_OK ||
        tu_gpu_vm_unmap(&owner, context, va, 65536U) != TU_UAPI_OK ||
        tu_gpuva_release(&owner, context, va, 65536U) != TU_UAPI_OK ||
        tu_bo_destroy(&owner, context, bo) != TU_UAPI_OK ||
        tu_context_destroy(&owner, context) != TU_UAPI_OK)
        goto done;
    result = 0;
done:
    if (result)
        tu_puts("TU U56 PREPARED HOLD FAIL\n");
    tu_task_release(&owner);
    return result;
}

```

固定侧创建一个合法 Fast Module、普通 BO 与读写 GPUVM mapping。
job_prepare 建立 Context 与 Module 引用，但尚未派发；此时 unload 和 BO destroy 必须 BUSY。
取消终态释放执行引用后，卸载、unmap 和销毁才可依次完成。
这里没有把准备中的工作伪装成已完成的 GPU 计算。

### 19. 票据与引用门禁

`examples/tutorial/tests/units/u56.c` 第 56–91 行：

```c
static u64 read64(const TuPciDevice *card, u32 lo, u32 hi)
{
    volatile u32 *base = (volatile u32 *)card->bar[0].addr;
    u32 first, last, low;
    do {
        first = base[hi / 4U];
        low = base[lo / 4U];
        last = base[hi / 4U];
    } while (first != last);
    return ((u64)last << 32) | low;
}

int tu_test_unit56(void)
{
    u64 before[TU_CARD_COUNT], accepted, completed;
    for (u32 card = 0; card < tu_device_count; ++card) {
        if (tu_bo_rebase_idle_card(card))
            return -1;
        before[card] = read64(&tu_devices[card],
                              TU_REG_COMPUTE_ACCEPTED_LO,
                              TU_REG_COMPUTE_ACCEPTED_HI);
    }
    if (tu_run_user_unit(56U))
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        accepted = read64(&tu_devices[card], TU_REG_COMPUTE_ACCEPTED_LO,
                          TU_REG_COMPUTE_ACCEPTED_HI);
        completed = read64(&tu_devices[card], TU_REG_COMPUTE_DONE_LO,
                           TU_REG_COMPUTE_DONE_HI);
        if (accepted < before[card] + 4U || completed != accepted) {
            tu_puts("TU U56 TICKET DIAG card="); tu_print_dec(card);
            tu_puts(" before="); tu_print_dec(before[card]);
            tu_puts(" accepted="); tu_print_dec(accepted);
            tu_puts(" completed="); tu_print_dec(completed);
            tu_puts("\n");
            return -1;
```

用户任务正常退出后，固定侧核对每卡 compute accepted/done 票据。
完成数必须追上接纳数，不能只看用户程序的返回值。
随后 prepared_hold 再检查 Module 与 BO 引用在取消前不能释放。
任何一步失败都不发布 U56 marker。

### 20. 设备 reset 后重跑

`examples/tutorial/tests/units/u56.c` 第 92–116 行：

```c
        }
    }
    for (u32 card = 0; card < tu_device_count; ++card)
        if (prepared_hold(card))
            return -1;
    /* All user Modules, Streams, Pins and arena mappings have been released.
     * Reinitialize the real BO ring, which resets its card, then rerun the
     * same ELF in fresh Tasks to prove post-reset construction and IRQ. */
    for (u32 card = 0; card < tu_device_count; ++card)
        if (tu_ring_init(tu_bo_device_ring(card), &tu_devices[card],
                         TU_RING_OFFSET, TU_RING_ENTRIES) != 0)
            return -1;
    if (tu_run_user_unit(56U))
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        accepted = read64(&tu_devices[card], TU_REG_COMPUTE_ACCEPTED_LO,
                          TU_REG_COMPUTE_ACCEPTED_HI);
        completed = read64(&tu_devices[card], TU_REG_COMPUTE_DONE_LO,
                           TU_REG_COMPUTE_DONE_HI);
        if (accepted < 4U || completed != accepted)
            return -1;
    }
    tu_puts("TU U56 CHECK fast=gemv-residual stream=2 event=1 tickets=4 guards=1 reset-replay=1\n");
    return 0;
}
```

所有用户资源释放后，BO ring 对设备做真实 reset。
相同 ELF 在新的 Task 和设备代次中再次运行，重新建立映射、Fence 与 Event。
第二轮仍要求每卡 accepted/done 票据一致。
这项检查覆盖 reset 后的新 Task 重新建映射、Fence 与 Event；在途 Fast 作业的准备态引用由 U58 单独检查。

## 5. 可见事实与未采用能力

设备读取镜像与参数时要求 execute/read 权限，各数据 span 则按方向检查 read/write 权限、长度、对齐和单页连续性。内核预检拒绝明显无效的形状与 mapping；接纳后的 worker 对真实 GPUVM 快照再检查一次。reset 改变 generation 后，旧工作不写最终结果，也不能发布旧 Fence/IRQ。正常运行不产生 U47 的 RV32 issue/PC Cycle 记录；Fast 只继承普通引擎票据和完成通知。

[CUDA 异步执行](https://docs.nvidia.com/cuda/cuda-programming-guide/02-basics/asynchronous-execution.html)、[HIP Streams](https://rocm.docs.amd.com/projects/HIP/en/latest/reference/hip_runtime_api/modules/stream_management.html) 与 [Level Zero command queues](https://oneapi-src.github.io/level-zero-spec/level-zero/latest/core/api/apis/command_queue.html) 提供队列、事件和依赖参照。本实现的跨流等待与资源回收由 RVOS/QEMU 私有 API 承担；[U57](../part-12-integrated-system/58-fast-mapping-cache.md) 会在这条 Fast 路径上研究映射缓存。

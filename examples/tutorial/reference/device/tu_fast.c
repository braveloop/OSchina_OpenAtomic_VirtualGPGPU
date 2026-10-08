#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "tu_fast.h"

static bool fast_span(TuVmRun *vm, uint32_t va, uint32_t bytes,
                      uint32_t access, uint64_t *physical)
{
    return va >= (1U << TU_VM_PAGE_SHIFT) && !(va & 3U) &&
#if TU_STAGE >= 26
           tu_vm_fast_translate(vm, va, bytes, access, physical);
#else
           tu_vm_translate(vm, va, bytes, access, true, physical);
#endif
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

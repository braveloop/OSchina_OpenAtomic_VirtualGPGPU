#include <rvos/os.h>
#include <rvos/stdio.h>
#include <rvos/address.h>
#include <rvos/gpgpu.h>

void __sys_write(size_t fd, const char* data, size_t len)
{
    if(fd == stdout || fd == stderr)
    {
        char bytes[128];
        size_t copied = 0;

        while (copied < len) {
            size_t chunk = len - copied < sizeof(bytes)
                         ? len - copied : sizeof(bytes);
            if (copy_from_user(bytes, (u64)data + copied, chunk) != 0) {
                return;
            }
            for (size_t index = 0; index < chunk; index++) {
                sbi_console_putchar(bytes[index]);
            }
            copied += chunk;
        }
    }
    else
    {
        panic("Unsupported fd in sys_write!");
    }
}

int __sys_read(size_t fd, char* data, size_t len)
{
    if (fd == stdin) {
        int c;

        assert(len == 1);
        c = sbi_console_getchar();
        if (c == -1) {
            return -1;
        }
        u8 byte = c;
        if (copy_to_user((u64)data, &byte, 1) != 0) {
            return -1;
        }
        return 1;
    }
    return -1;
}

void __sys_yield()
{
    schedule();
}

uint64_t __sys_gettime()
{
    return get_time_us();
}

uint64_t __SYSCALL(size_t syscall_id, reg_t arg1, reg_t arg2, reg_t arg3) {
        switch (syscall_id)
        {
        
        case __NR_write:
            __sys_write(arg1, (const char *)arg2, arg3);
            return 0;
        case __NR_read:
            return __sys_read(arg1, (char *)arg2, arg3);
        case __NR_sched_yield:
            __sys_yield();
            return 0;
        case __NR_gettimeofday:
            return __sys_gettime();
        case __NR_exit:
            task_exit_current();
        case __NR_gpu_wait_test:
#if RVOS_SHARED_HOST_FIXTURE
            if (arg1) {
                return gpu_umd_shared_host_test_control(arg1, arg2, arg3);
            }
#endif
            return gpu_scheduler_wait_selftest();
        case __NR_gpu:
            return gpu_umd_syscall((u32)arg1, arg2, arg3);
        case __NR_task_barrier:
            if (arg1) {
                task_boot_gate_complete((u32)arg1, arg2 != 0);
            } else {
                return task_boot_gate_wait();
            }
            return 0;
        case __NR_gpu_stats:
            gpu_dump_stats(gpu_device_get(0));
            return 0;
        default:
            printk("Unsupported syscall id:%d\n",syscall_id);
            return (uint64_t)-1;
        }
}

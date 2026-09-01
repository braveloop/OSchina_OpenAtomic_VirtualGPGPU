#include <rvos/os.h>
#include <rvos/stdio.h>
#include <rvos/address.h>
#include <rvos/gpgpu.h>

char * translated_byte_buffer(const char* data , size_t len)
{
    u64  user_satp = current_user_token();  
    PageTable  pt ;
    pt.root_ppn.value = MAKE_PAGETABLE(user_satp);

    u64 start_va = (u64)data;
    u64 end_va = start_va + len;
    VirtPageNum vpn = floor_virts(virt_addr_from_size_t(start_va));
    PageTableEntry* pte = find_pte(&pt , vpn);
    
    //拿到物理页地址
    int mask = ~( (1 << 10) -1 );
    u64 phyaddr = ( pte->bits & mask) << 2 ;
    //拿到偏移地址
    u64 page_offset = start_va & 0xFFF;
    u64 data_d = phyaddr + page_offset;
    return (char*) data_d;
}
void __sys_write(size_t fd, const char* data, size_t len)
{

    if(fd == stdout || fd == stderr)
    {

       char* str =  translated_byte_buffer(data,len);
       printk("%s",str);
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
        char* str = translated_byte_buffer(data , len);
        str[0] = c;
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
            return gpu_scheduler_wait_selftest();
        case __NR_gpu:
            return gpu_umd_syscall((u32)arg1, arg2, arg3);
        case __NR_task_barrier:
            if (arg1) {
                task_boot_gate_complete();
            } else {
                task_boot_gate_wait();
            }
            return 0;
        case __NR_gpu_stats:
            gpu_dump_stats();
            return 0;
        default:
            printk("Unsupported syscall id:%d\n",syscall_id);
            return (uint64_t)-1;
        }
}

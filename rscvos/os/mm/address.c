#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/spinlock.h>

PhysAddr phys_addr_from_size_t(uint64_t v) {
    PhysAddr addr;
    addr.value = v & ((1ULL << PA_WIDTH_SV39) - 1);
    return addr;
}

/* 从物理页号转换为实际物理地址 */
PhysAddr phys_addr_from_phys_page_num(PhysPageNum ppn)
{
    PhysAddr addr;
    addr.value = ppn.value << PAGE_SIZE_BITS ;
    return addr;
}

VirtAddr virt_addr_from_size_t(uint64_t v) {
    VirtAddr addr;
    addr.value = v & ((1ULL << VA_WIDTH_SV39) - 1);
    return addr;
}

/* 物理地址向下取整 */
PhysPageNum floor_phys(PhysAddr phys_addr) {
    PhysPageNum phys_page_num;
    phys_page_num.value = phys_addr.value / PAGE_SIZE;
    return phys_page_num;
}

/* 物理地址向上取整 */
PhysPageNum ceil_phys(PhysAddr phys_addr) {
    PhysPageNum phys_page_num;
    phys_page_num.value = (phys_addr.value + PAGE_SIZE - 1) / PAGE_SIZE;
    return phys_page_num;
}

/* 虚拟地址向下取整 */
VirtPageNum floor_virts(VirtAddr virt_addr) {
    VirtPageNum virt_page_num;
    virt_page_num.value = virt_addr.value / PAGE_SIZE;
    return virt_page_num;
}

/* 把虚拟地址转换为虚拟页号 */
VirtPageNum virt_page_num_from_virt_addr(VirtAddr virt_addr)
{
    VirtPageNum vpn;
    vpn.value =  virt_addr.value / PAGE_SIZE;
    return vpn;
}




/* 新建一个页表项 */
PageTableEntry PageTableEntry_new(PhysPageNum ppn, uint8_t PTEFlags) {
    PageTableEntry entry;
    entry.bits = (ppn.value << 10) | PTEFlags;
    return entry;
}

/* 判断页表项是否为空 */
PageTableEntry PageTableEntry_empty() {
    PageTableEntry entry;
    entry.bits = 0;
    return entry;
}

/* 获取下级页表的物理页号 */
PhysPageNum PageTableEntry_ppn(PageTableEntry *entry) {
    PhysPageNum ppn;
    ppn.value = (entry->bits >> 10) & ((1ul << 44) - 1);
    return ppn;
}

/* 获取页表项的标志位 */
uint8_t PageTableEntry_flags(PageTableEntry *entry) {
    return entry->bits & 0xFF;
}

/* 判断页表项是否为空 */
bool PageTableEntry_is_valid(PageTableEntry *entry) {
    uint8_t entryFlags = PageTableEntry_flags(entry);
    return (entryFlags & PTE_V) != 0;
}

PageTableEntry* get_pte_array(PhysPageNum ppn)
{
    // 先从物理页号转换为物理地址
    PhysAddr addr = phys_addr_from_phys_page_num(ppn);
    return (PageTableEntry*) addr.value;
}

// void* get_mut(PhysPageNum ppn) {

//     PhysAddr addr = phys_addr_from_phys_page_num(ppn);
//     return (void*)addr.value; // Assuming addr is a valid memory address
// }



/* 内存分配器 */
#define FRAME_RECYCLE_PAGES ((PHYSTOP - KERNBASE) / PAGE_SIZE)
typedef struct 
{
    uint64_t current;   //空闲内存的起始物理页号
    uint64_t  end;      //空闲内存的结束物理页号
    Stack recycled;     // 
    u64 recycled_bits[(FRAME_RECYCLE_PAGES + 63U) / 64U];
}StackFrameAllocator;
static RvosSpinLock frame_allocator_lock = RVOS_SPINLOCK_INITIALIZER;

void StackFrameAllocator_new(StackFrameAllocator* allocator) {
    allocator->current = 0;
    allocator->end = 0;
    initStack(&allocator->recycled);
    memset(allocator->recycled_bits, 0, sizeof(allocator->recycled_bits));
}

void StackFrameAllocator_init(StackFrameAllocator *allocator, PhysPageNum l, PhysPageNum r) {
    allocator->current = l.value;
    allocator->end = r.value;
}

PhysPageNum StackFrameAllocator_alloc(StackFrameAllocator *allocator) {
    PhysPageNum ppn;
    reg_t flags = spin_lock_irqsave(&frame_allocator_lock);
    if (allocator->recycled.top >= 0) {
        ppn.value = pop(&(allocator->recycled));
        u64 index = ppn.value - (KERNBASE >> PAGE_SIZE_BITS);

        allocator->recycled_bits[index / 64U] &= ~(1ULL << (index % 64U));
    } else {
        if (allocator->current == allocator->end) {
            ppn.value = 0; // Return 0 as None
        } else {
            ppn.value = allocator->current++;
        }
    }
    spin_unlock_irqrestore(&frame_allocator_lock, flags);
    if (!ppn.value) {
        return ppn;
    }
    /* 清空此页内存 ： 注意不能覆盖内核代码区，分配的内存只能是未使用部分*/
    PhysAddr addr = phys_addr_from_phys_page_num(ppn);
    memset((void *)addr.value, 0, PAGE_SIZE);
    return ppn;
}

void StackFrameAllocator_dealloc(StackFrameAllocator *allocator, PhysPageNum ppn) {
    uint64_t ppnValue = ppn.value;
    reg_t flags = spin_lock_irqsave(&frame_allocator_lock);
    u64 index;
    u64 mask;
    // 检查回收的页面之前一定被分配出去过
    if (ppnValue < (KERNBASE >> PAGE_SIZE_BITS) ||
        ppnValue >= allocator->current) {
        spin_unlock_irqrestore(&frame_allocator_lock, flags);
        printk("Frame ppn=%lx has not been allocated!\n", ppnValue);
        return;
    }
    index = ppnValue - (KERNBASE >> PAGE_SIZE_BITS);
    mask = 1ULL << (index % 64U);
    if (allocator->recycled_bits[index / 64U] & mask) {
        spin_unlock_irqrestore(&frame_allocator_lock, flags);
        return;
    }
    // 回收物理内存页号
    allocator->recycled_bits[index / 64U] |= mask;
    push(&(allocator->recycled), ppnValue);
    spin_unlock_irqrestore(&frame_allocator_lock, flags);
}





#define DMA_REUSE_MAX_ORDER 5U
StackFrameAllocator FrameAllocatorImpl;
static u64 dma_free_head[DMA_REUSE_MAX_ORDER + 1U];
extern char kernelend[];
void frame_alloctor_init()
{
    // 初始化时 kernelend 需向上取整
    StackFrameAllocator_new(&FrameAllocatorImpl);
    StackFrameAllocator_init(&FrameAllocatorImpl, \
            ceil_phys(phys_addr_from_size_t((u64)kernelend)), \
            ceil_phys(phys_addr_from_size_t(PHYSTOP)));
}

int dma_alloc_pages(u32 order, DmaBuffer *buffer)
{
    u64 pages;
    u64 first;
    reg_t flags;

    if (!buffer || order > 12) {
        return -1;
    }
    pages = 1ULL << order;
    flags = spin_lock_irqsave(&frame_allocator_lock);
    if (order <= DMA_REUSE_MAX_ORDER && dma_free_head[order]) {
        buffer->phys_addr = dma_free_head[order];
        dma_free_head[order] = *(u64 *)buffer->phys_addr;
    } else {
        first = (FrameAllocatorImpl.current + pages - 1) & ~(pages - 1);
        if (first > FrameAllocatorImpl.end ||
            pages > FrameAllocatorImpl.end - first) {
            u64 end = FrameAllocatorImpl.end;
            u64 current = FrameAllocatorImpl.current;
            spin_unlock_irqrestore(&frame_allocator_lock, flags);
            printk("DMA ALLOC FAIL order=%d first=%lx end=%lx current=%lx\n",
                   order, first << PAGE_SIZE_BITS,
                   end << PAGE_SIZE_BITS, current << PAGE_SIZE_BITS);
            return -1;
        }
        FrameAllocatorImpl.current = first + pages;
        buffer->phys_addr = first << PAGE_SIZE_BITS;
    }
    spin_unlock_irqrestore(&frame_allocator_lock, flags);
    buffer->cpu_addr = (void *)buffer->phys_addr;
    buffer->size = pages << PAGE_SIZE_BITS;
    buffer->order = order;
    memset(buffer->cpu_addr, 0, buffer->size);
    return 0;
}

void dma_free_pages(DmaBuffer *buffer)
{
    if (!buffer || !buffer->cpu_addr || buffer->order > 12) {
        return;
    }
    if (buffer->order <= DMA_REUSE_MAX_ORDER) {
        /* A recycled 4 KiB page cannot satisfy a later contiguous DMA
         * request. Keep small blocks intact for Context reinitialization. */
        reg_t flags = spin_lock_irqsave(&frame_allocator_lock);

        *(u64 *)buffer->cpu_addr = dma_free_head[buffer->order];
        dma_free_head[buffer->order] = buffer->phys_addr;
        spin_unlock_irqrestore(&frame_allocator_lock, flags);
    } else {
        u64 first = buffer->phys_addr >> PAGE_SIZE_BITS;
        u64 pages = 1ULL << buffer->order;

        for (u64 page = 0; page < pages; page++) {
            StackFrameAllocator_dealloc(&FrameAllocatorImpl,
                                        (PhysPageNum){ .value = first + page });
        }
    }
    buffer->cpu_addr = NULL;
    buffer->phys_addr = 0;
    buffer->size = 0;
    buffer->order = 0;
}

#if RVOS_IOMMU_FIXTURE
u64 frame_allocator_highwater(void)
{
    reg_t flags = spin_lock_irqsave(&frame_allocator_lock);
    u64 highwater = FrameAllocatorImpl.current << PAGE_SIZE_BITS;

    spin_unlock_irqrestore(&frame_allocator_lock, flags);
    return highwater;
}
#endif




/* 拿到虚拟页号的三级索引，按照从高到低的顺序返回 */
void indexes(VirtPageNum vpn, size_t* result) 
{
    size_t idx[3];
    for (int i = 2; i >= 0; i--) {
        idx[i] = vpn.value & 0x1ff;   // 1_1111_1111 = 0x1ff
        vpn.value >>= 9;
    }

    for (int i = 0; i < 3; i++) {
        result[i] = idx[i];
    }
}





PageTableEntry* find_pte_create(PageTable* pt,VirtPageNum vpn)
{
    
    // 拿到虚拟页号的三级索引，保存到idx数组中
    size_t idx[3];
    indexes(vpn, idx); 
    //根节点
    PhysPageNum ppn = pt->root_ppn;
    //从根节点开始遍历，如果没有pte，就分配一页内存，然后创建一个
    for (int i = 0; i < 3; i++) 
    {
        //拿到具体的页表项
        PageTableEntry* pte =  &get_pte_array(ppn)[idx[i]];
            if (i == 2) {
                return pte;
            }
        //如果此项页表为空
            if (!PageTableEntry_is_valid(pte)) {
                //分配一页物理内存
                PhysPageNum frame =  StackFrameAllocator_alloc(&FrameAllocatorImpl);
               //新建一个页表项
               *pte =  PageTableEntry_new(frame,PTE_V);
            }
        //取出进入下级页表的物理页号
        ppn = PageTableEntry_ppn(pte);
    }
}

void kfree_page(PhysPageNum page)
{
    StackFrameAllocator_dealloc(&FrameAllocatorImpl, page);
}

PhysPageNum kalloc(void)
{
    PhysPageNum frame =  StackFrameAllocator_alloc(&FrameAllocatorImpl);
    return frame;
}

PageTableEntry* find_pte(PageTable* pt, VirtPageNum vpn)
{
    // 拿到虚拟页号的三级索引，保存到idx数组中
    size_t idx[3];
    indexes(vpn, idx); 
    //根节点
    PhysPageNum ppn = pt->root_ppn;
    //从根节点开始遍历，如果没有pte，就返回空
    for (int i = 0; i < 3; i++) 
    {
        //拿到具体的页表项
        PageTableEntry* pte =  &get_pte_array(ppn)[idx[i]];
            if (i == 2) {
                return pte;
            }
        //如果此项页表为空
            if (!PageTableEntry_is_valid(pte)) {
                return NULL;
            }
        //取出进入下级页表的物理页号
        ppn = PageTableEntry_ppn(pte);
    }
    
}

void PageTable_map(PageTable* pt,VirtAddr va, PhysAddr pa, u64 size ,uint8_t pteflgs)
{
    if(size == 0)
        panic("mappages: size");
    
    PhysPageNum ppn = floor_phys(pa);
    VirtPageNum vpn = floor_virts(va);
    u64 last = (va.value + size - 1) / PAGE_SIZE;
    for(;;)
    {
        PageTableEntry* pte = find_pte_create(pt,vpn);
        assert(!PageTableEntry_is_valid(pte));
        *pte = PageTableEntry_new(ppn,PTE_V | pteflgs);
         
        if( vpn.value == last )
            break;
        
        // 一页一页映射
        vpn.value+=1;
        ppn.value+=1;
    }
}

void PageTable_unmap(PageTable* pt, VirtPageNum vpn)
{
    PageTableEntry* pte = find_pte(pt,vpn);

    if (!pte || !PageTableEntry_is_valid(pte)) {
        return;
    }
    *pte = PageTableEntry_empty();
}

void PageTable_unmap_range(PageTable *pt, u64 address, u64 size)
{
    u64 start;
    u64 end;

    if (!pt || !size || address >= MAXVA ||
        address + size < address || address + size > MAXVA) {
        return;
    }
    start = PGROUNDDOWN(address);
    end = PGROUNDUP(address + size);
    for (u64 current = start; current < end; current += PAGE_SIZE) {
        PageTable_unmap(pt, floor_virts(virt_addr_from_size_t(current)));
    }
    sfence_vma();
}

int PageTable_user_range(PageTable *pt, u64 address, size_t size,
                         u8 required_flags, u64 *physical_address,
                         bool *physically_contiguous)
{
    u64 current;
    u64 end;
    u64 first = 0;
    u64 previous_page = 0;
    bool contiguous = true;

    if (!pt || !size || address >= MAXVA ||
        address + size < address || address + size > MAXVA) {
        return -1;
    }
    end = address + size;
    for (current = PGROUNDDOWN(address); current < end;
         current += PAGE_SIZE) {
        PageTableEntry *pte = find_pte(
            pt, floor_virts(virt_addr_from_size_t(current)));
        u64 physical_page;

        if (!pte || (pte->bits & (PTE_V | PTE_U | required_flags)) !=
                    (PTE_V | PTE_U | required_flags)) {
            return -1;
        }
        physical_page = (pte->bits >> 10) << PAGE_SIZE_BITS;
        if (current == PGROUNDDOWN(address)) {
            first = physical_page + (address & (PAGE_SIZE - 1));
        } else if (physical_page != previous_page + PAGE_SIZE) {
            contiguous = false;
        }
        previous_page = physical_page;
    }
    if (physical_address) {
        *physical_address = first;
    }
    if (physically_contiguous) {
        *physically_contiguous = contiguous;
    }
    return 0;
}

static int copy_user(void *kernel_buffer, u64 user_address, size_t size,
                     bool to_user)
{
    PageTable page_table;
    u8 *kernel_bytes = kernel_buffer;

    if ((!kernel_buffer && size) || user_address >= MAXVA ||
        user_address + size < user_address ||
        user_address + size > MAXVA) {
        return -1;
    }
    page_table.root_ppn.value = MAKE_PAGETABLE(current_user_token());
    while (size) {
        u64 page_offset = user_address & (PAGE_SIZE - 1);
        size_t chunk = PAGE_SIZE - page_offset;
        PageTableEntry *pte = find_pte(
            &page_table, floor_virts(virt_addr_from_size_t(user_address)));
        u64 physical;
        u64 required = PTE_V | PTE_U | (to_user ? PTE_W : PTE_R);

        if (!pte || !PageTableEntry_is_valid(pte)) {
            if (gpu_umd_managed_cpu_fault(user_address, to_user) != 0) {
                return -1;
            }
            pte = find_pte(
                &page_table,
                floor_virts(virt_addr_from_size_t(user_address)));
        }
        if (!pte || (pte->bits & required) != required) {
            return -1;
        }
        if (chunk > size) {
            chunk = size;
        }
        physical = ((pte->bits >> 10) << PAGE_SIZE_BITS) + page_offset;
        if (to_user) {
            memcpy((void *)physical, kernel_bytes, chunk);
        } else {
            memcpy(kernel_bytes, (const void *)physical, chunk);
        }
        user_address += chunk;
        kernel_bytes += chunk;
        size -= chunk;
    }
    return 0;
}

int copy_from_user(void *destination, u64 source, size_t size)
{
    return copy_user(destination, source, size, false);
}

int copy_to_user(u64 destination, const void *source, size_t size)
{
    return copy_user((void *)source, destination, size, true);
}

extern char etext[];
extern char trampoline[];

PageTable kvmmake(void)
{
    PageTable pt;
    PhysPageNum root_ppn =  kalloc();
    pt.root_ppn = root_ppn;

    // map kernel text executable and read-only.
    PageTable_map(&pt,virt_addr_from_size_t(KERNBASE),phys_addr_from_size_t(KERNBASE), \
                    (u64)etext-KERNBASE , PTE_R | PTE_X ) ;
    // map kernel data and the physical RAM we'll make use of. 
    PageTable_map(&pt,virt_addr_from_size_t((u64)etext),phys_addr_from_size_t((u64)etext ), \
                    PHYSTOP - (u64)etext , PTE_R | PTE_W ) ;
    // map the trampoline for trap entry/exit to the highest virtual address in the kernel.
    PageTable_map(&pt, virt_addr_from_size_t(TRAMPOLINE), phys_addr_from_size_t((u64)trampoline), \
                    PAGE_SIZE, PTE_R | PTE_X );

    //allocate and map a kernel stack for each process.
    proc_mapstacks(&pt);
    
    return pt;
}

PageTable kernel_pagetable;
u64 kernel_satp;
void kvminit()
{
  kernel_pagetable = kvmmake();
  kernel_satp = MAKE_SATP(kernel_pagetable.root_ppn.value);
}

void kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();
  w_satp(kernel_satp);
  // flush stale entries from the TLB.
  sfence_vma();
  reg_t satp = r_satp();
}

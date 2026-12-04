#ifndef RVOS_ADDRESS_H
#define RVOS_ADDRESS_H

#include <rvos/os.h>

#define PAGE_SIZE 0x1000      // 4kb  一页的大小
#define PAGE_SIZE_BITS   0xc  // 12   页内偏移地址长度

#define PA_WIDTH_SV39 56      //物理地址长度
#define VA_WIDTH_SV39 39      //虚拟地址长度
#define PPN_WIDTH_SV39 (PA_WIDTH_SV39 - PAGE_SIZE_BITS)  // 物理页号 44位 [55:12]
#define VPN_WIDTH_SV39 (VA_WIDTH_SV39 - PAGE_SIZE_BITS)  // 虚拟页号 27位 [38:12]

//内核开始地址
#define KERNBASE 0x80200000L  
//物理地址结束地址
#define PHYSTOP (KERNBASE + 160*1024*1024)


// Sv39的最大地址空间 512G
#define MAXVA (1L << (9 + 9 + 9 + 12 - 1))

//跳板页开始位置
#define TRAMPOLINE (MAXVA - PAGE_SIZE)

//计算应用内核栈的地址，每个应用的内核栈下都有一个无效的守卫页
#define KSTACK(p) (TRAMPOLINE - ((p)+1)* 2*PAGE_SIZE)

//Sv39 分页机制
#define SATP_SV39 (8ULL << 60)
#define MAKE_SATP(pagetable) (SATP_SV39 | (((u64)pagetable)))
#define SATP_PPN_MASK ((1ULL << 44) - 1)
#define MAKE_PAGETABLE(satp) ((satp) & SATP_PPN_MASK)
//Trap页开始位置
#define TRAPFRAME (TRAMPOLINE - PAGE_SIZE)


#define PGROUNDUP(sz)  (((sz)+PAGE_SIZE-1) & ~(PAGE_SIZE-1))
#define PGROUNDDOWN(a) (((a)) & ~(PAGE_SIZE-1))
/* 物理地址 */
typedef struct {
    uint64_t value; 
} PhysAddr;

/* 虚拟地址 */
typedef struct {
    uint64_t value;
} VirtAddr;

/* 物理页号 */
typedef struct  {
    uint64_t value;
} PhysPageNum;

/* 虚拟页号 */
typedef struct {
    uint64_t value;
} VirtPageNum;


/* 定义页表项 */
typedef struct  
{
    uint64_t bits;
}PageTableEntry;

// 定义位掩码常量
#define PTE_V (1 << 0)   //有效位
#define PTE_R (1 << 1)   //可读属性
#define PTE_W (1 << 2)   //可写属性
#define PTE_X (1 << 3)   //可执行属性
#define PTE_U (1 << 4)   //用户访问模式
#define PTE_G (1 << 5)   //全局映射
#define PTE_A (1 << 6)   //访问标志位
#define PTE_D (1 << 7)   //脏位

/* 定义页表 */
typedef struct {
    PhysPageNum root_ppn; //根节点
}PageTable;

typedef struct DmaBuffer {
    void *cpu_addr;
    u64 phys_addr;
    u64 size;
    u32 order;
} DmaBuffer;




void frame_alloctor_init();
void kvminit();
void kvminithart();
PhysPageNum kalloc(void);
void kfree_page(PhysPageNum page);
int dma_alloc_pages(u32 order, DmaBuffer *buffer);
void dma_free_pages(DmaBuffer *buffer);
#if RVOS_IOMMU_FIXTURE
u64 frame_allocator_highwater(void);
#endif
void PageTable_map(PageTable* pt,VirtAddr va, PhysAddr pa, u64 size ,uint8_t pteflgs);
void PageTable_unmap(PageTable *pt, VirtPageNum vpn);
void PageTable_unmap_range(PageTable *pt, u64 address, u64 size);
PageTableEntry* find_pte(PageTable* pt, VirtPageNum vpn);
bool PageTableEntry_is_valid(PageTableEntry *entry);
int PageTable_user_range(PageTable *pt, u64 address, size_t size,
                         u8 required_flags, u64 *physical_address,
                         bool *physically_contiguous);
int copy_from_user(void *destination, u64 source, size_t size);
int copy_to_user(u64 destination, const void *source, size_t size);

VirtAddr virt_addr_from_size_t(uint64_t v);
PhysAddr phys_addr_from_size_t(uint64_t v);
PhysAddr phys_addr_from_phys_page_num(PhysPageNum ppn);
VirtPageNum virt_page_num_from_virt_addr(VirtAddr virt_addr);
VirtPageNum floor_virts(VirtAddr virt_addr);
#endif

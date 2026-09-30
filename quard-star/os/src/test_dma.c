#include <rvos/os.h>
#include <rvos/gpgpu.h>
#include <rvos/vram.h>

#define DMA_TEST_ORDER 12U
#define DMA_TEST_MAX   (16U * 1024U * 1024U)

void test_gpu_dma(void)
{
    static const u32 sizes[] = {
        4U * 1024U, 64U * 1024U, 1024U * 1024U, DMA_TEST_MAX,
    };
    DmaBuffer source;
    DmaBuffer destination;
    u64 vram_offset = vram_alloc(gpu_device_get(0), DMA_TEST_MAX);

    if (vram_offset == VRAM_ALLOC_FAIL ||
        dma_alloc_pages(DMA_TEST_ORDER, &source) != 0 ||
        dma_alloc_pages(DMA_TEST_ORDER, &destination) != 0) {
        panic("GPU DMA allocation failed");
    }

    for (u32 test = 0; test < sizeof(sizes) / sizeof(sizes[0]); test++) {
        u32 size = sizes[test];
        u64 words = size / sizeof(u64);
        u64 *source_words = source.cpu_addr;
        u64 *destination_words = destination.cpu_addr;

        for (u64 index = 0; index < words; index++) {
            source_words[index] = 0x9e3779b97f4a7c15ULL ^
                                  (index * 0x100000001b3ULL) ^ size;
            destination_words[index] = 0;
        }
        u64 start = r_mtime();
        if (gpu_dma_copy(gpu_device_get(0), source.phys_addr, vram_offset, size, true,
                         GPU_TIMEOUT_SPINS) != 0 ||
            gpu_dma_copy(gpu_device_get(0), destination.phys_addr, vram_offset, size, false,
                         GPU_TIMEOUT_SPINS) != 0) {
            panic("GPU DMA copy failed");
        }
        u64 ticks = r_mtime() - start;
        for (u64 index = 0; index < words; index++) {
            if (source_words[index] != destination_words[index]) {
                printk("GPU DMA mismatch size=%d word=%lx\n", size, index);
                panic("GPU DMA data mismatch");
            }
        }
        u64 mib_per_sec = ticks ?
            ((u64)size * 2 * 10000000ULL) / (ticks * 1024 * 1024) : 0;
        printk("GPU DMA PASS bytes=%d ticks=%lx roundtrip_MiBps=%lx\n",
               size, ticks, mib_per_sec);
    }
    dma_free_pages(&destination);
    dma_free_pages(&source);
    {
        DmaBuffer control;
        u64 physical;

        if (dma_alloc_pages(5, &control) != 0) {
            panic("GPU DMA control allocation failed");
        }
        physical = control.phys_addr;
        *(u64 *)control.cpu_addr = ~(u64)0;
        dma_free_pages(&control);
        if (dma_alloc_pages(5, &control) != 0 ||
            control.phys_addr != physical ||
            *(u64 *)control.cpu_addr != 0) {
            panic("GPU DMA control recycle failed");
        }
        dma_free_pages(&control);
        printk("GPU DMA RECYCLE PASS order=5 zeroed=1\n");
    }
    gpu_dump_stats(gpu_device_get(0));
}

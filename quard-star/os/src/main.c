#include <rvos/os.h>
#include <rvos/pci.h>
#include <rvos/gpgpu.h>
#include <rvos/gpu_kernels.h>
#include <rvos/vram.h>
#include <rvos/weights.h>
#include <rvos/qwen.h>
#include <rvos/plic.h>
extern int sbi_console_getchar(void);

PciDevice g_gpu;
bool g_gpu_found = false;

void os_main()
{
   printk("hello RVOS!\n");

   // 内存分配器初始化
   frame_alloctor_init();

   g_gpu_found = pci_find_device(
      GPGPU_VENDOR_ID, GPGPU_DEVICE_ID, &g_gpu);
   if (!g_gpu_found) {
      panic("GPGPU PCI device not found");
   }
   pci_enable_device(&g_gpu);
   pci_dump_device(&g_gpu);
   
   //初始化内存
   kvminit();
   gpu_map_kernel_mmio();

   for (size_t app_id = 0; app_id < get_num_app(); app_id++) {
      load_app(app_id);
      app_init(app_id);
   }
   //映射内核
   kvminithart();
   set_kernel_trap_entry();
   plic_init();
   gpu_selftest();
   if (gpu_init() != 0) {
      panic("gpu_init failed");
   }
   int weight_status = weights_init();
   if (weight_status < 0) {
      panic("weights_init failed");
   }
   u64 zone_b_start = weight_status == 0
                    ? weights_reserved_end() : VRAM_CTRL_SIZE;
   if (vram_init(g_gpu.bar[2].size, zone_b_start) != 0) {
      panic("vram_init failed");
   }
   if (gpu_vm_system_init() != 0) {
      panic("gpu system VM init failed");
   }
   if (gpu_umd_init() != 0) {
      panic("gpu UMD DMA pool init failed");
   }
   vram_selftest();
   gpuva_selftest();
   gpu_kernel_table_selftest();
   test_vec_add();
   test_float_ops();
   test_gemm();
   test_gpu_dma();
   gpu_irq_selftest();
   if (weight_status == 0) {
      test_preloaded_resources();
      test_gpu_ras();
      qwen_reference_test();
      /* Freeze the regression counters before the independent, no-oracle
       * challenge so the P18 command and VRAM-traffic contract stays exact. */
      gpu_dump_stats();
      qwen_challenge_test();
   }

   if (gpu_enable_async_ring() != 0) {
      panic("gpu async ring enable failed");
   }

   // while (1)
   // {
   //       int str =  sbi_console_getchar();
   //       if(str != -1)
   //       {
   //          printk("%c",str);
   //       }

   // }
   timer_init();

   run_first_task();
}

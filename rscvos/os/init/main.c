#include <rvos/os.h>
#include <rvos/pci.h>
#include <rvos/platform.h>
#include <rvos/of.h>
#include <rvos/gpgpu.h>
#include <rvos/gpu_kernels.h>
#include <rvos/vram.h>
#include <rvos/weights.h>
#include <rvos/plic.h>
#include <rvos/iommu.h>
extern int sbi_console_getchar(void);

extern int gpu_boot_weight_status;
extern int rvos_driver_init(u64 hartid);

void os_main(u64 hartid, const void *dtb)
{
   if (sbi_services_probe() != 0)
      panic("SBI required services unavailable");
   printk("hello RVOS!\n");
   if (of_open(dtb))
      panic("OF DT open failed");
   if (timer_configure_from_dt() != 0)
      panic("timer DT configuration failed");
   // 内存分配器初始化
   frame_alloctor_init();
   //初始化内存
   kvminit();

   for (size_t app_id = 0; app_id < get_num_app(); app_id++) {
      load_app(app_id);
      app_init(app_id);
   }
   //映射内核
   kvminithart();
   set_kernel_trap_entry();
   int status = rvos_driver_init(hartid);
   if (status) {
      printk("RVOS driver init failed: %d\n", status);
      panic("RVOS driver init failed");
   }
   int weight_status = gpu_boot_weight_status;
   if (gpu_umd_init() != 0) {
      panic("gpu UMD DMA pool init failed");
   }
   vram_selftest(gpu_device_get(0));
   gpuva_selftest();
   gpu_kernel_table_selftest();
   test_vec_add();
   test_float_ops();
   test_gemm();
   test_gpu_dma();
   gpu_irq_selftest(gpu_device_get(0));
   if (weight_status == 0) {
      test_preloaded_resources();
      test_gpu_ras();
   }

   for (u32 ordinal = 0; ordinal < gpu_pci_device_count; ordinal++) {
      if (gpu_enable_async_ring(gpu_device_get(ordinal)) != 0) {
         panic("gpu async ring enable failed");
      }
   }
#if RVOS_IOMMU_STRICT_MODE
   rvos_iommu_strict_fixture();
#endif
#if RVOS_IOMMU_FIXTURE
   gpu_iommu_dma_fixture();
#endif
   gpu_shared_irq_selftest();
   gpu_multidevice_reset_selftest();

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

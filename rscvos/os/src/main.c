#include <rvos/os.h>
#include <rvos/pci.h>
#include <rvos/gpgpu.h>
#include <rvos/gpu_kernels.h>
#include <rvos/vram.h>
#include <rvos/weights.h>
#include <rvos/plic.h>
#include <rvos/iommu.h>
extern int sbi_console_getchar(void);

PciDevice gpu_pci_devices[GPU_MAX_DEVICES];
u32 gpu_pci_device_count;

void os_main()
{
   printk("hello RVOS!\n");

   // 内存分配器初始化
   frame_alloctor_init();

   gpu_pci_device_count = pci_find_devices(
      GPGPU_VENDOR_ID, GPGPU_DEVICE_ID, gpu_pci_devices, GPU_MAX_DEVICES);
   if (!gpu_pci_device_count) {
      panic("GPGPU PCI device not found");
   }
   for (u32 ordinal = 0; ordinal < gpu_pci_device_count; ordinal++) {
      pci_enable_device(&gpu_pci_devices[ordinal]);
      pci_dump_device(&gpu_pci_devices[ordinal]);
   }
   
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
   if (rvos_iommu_init() != 0) {
      panic("IOMMU initialization failed");
   }
   gpu_selftest(&gpu_pci_devices[0]);
   int weight_status = 1;
   for (u32 ordinal = 0; ordinal < gpu_pci_device_count; ordinal++) {
      GpuDevice *gpu = gpu_device_get(ordinal);
      int card_weight_status;

      if (gpu_init(gpu, &gpu_pci_devices[ordinal]) != 0) {
         panic("gpu_init failed");
      }
      card_weight_status = weights_init(gpu, &gpu_pci_devices[ordinal]);
      if (card_weight_status < 0) {
         panic("weights_init failed");
      }
      if (!ordinal) {
         weight_status = card_weight_status;
      }
      u64 zone_b_start = card_weight_status == 0
                       ? weights_reserved_end(gpu) : VRAM_CTRL_SIZE;
      if (vram_init(gpu, gpu_pci_devices[ordinal].bar[2].size,
                    zone_b_start) != 0) {
         panic("vram_init failed");
      }
      if (gpu_vm_system_init(gpu) != 0) {
         panic("gpu system VM init failed");
      }
   }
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

#include <rvos/os.h>
#include <rvos/pci.h>
#include <rvos/mmio.h>
#include <rvos/gpgpu_abi.h>

void gpu_selftest(const PciDevice *device)
{
    u64 control = device->bar[0].addr;
    u64 vram = device->bar[2].addr;
    const u32 pattern[4] = {
        0xdeadbeef, 0xcafebabe, 0x12345678, 0xa5a5a5a5
    };

    u32 device_id = mmio_read32(control + GPGPU_REG_DEV_ID);
    u32 vram_low = mmio_read32(control + GPGPU_REG_VRAM_SIZE_LO);
    u32 vram_high = mmio_read32(control + GPGPU_REG_VRAM_SIZE_HI);
    printk("GPU DEV_ID=%x VRAM=%x_%x\n",
           device_id, vram_high, vram_low);

    if (device_id != GPGPU_DEV_ID_VALUE) {
        panic("GPGPU DEV_ID mismatch");
    }

    for (int index = 0; index < 4; index++) {
        mmio_write32(vram + index * 4, pattern[index]);
    }
    mmio_mb();

    for (int index = 0; index < 4; index++) {
        u32 value = mmio_read32(vram + index * 4);
        if (value != pattern[index]) {
            printk("VRAM[%d] want=%x got=%x\n",
                   index, pattern[index], value);
            panic("GPGPU VRAM loopback failed");
        }
    }

    u64 last = vram + GPU_VRAM_WINDOW_SIZE - 4;
    mmio_write32(last, 0x5a5a5a5a);
    mmio_mb();
    if (mmio_read32(last) != 0x5a5a5a5a) {
        panic("GPGPU VRAM window end failed");
    }

    printk("GPU SELFTEST PASS window_end=%lx\n", last);
}

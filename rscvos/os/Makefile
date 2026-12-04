
CROSS_COMPILE = riscv64-unknown-elf-
.DEFAULT_GOAL := os.elf
CFLAGS = -nostdlib -fno-builtin -mcmodel=medany -g \
	-march=rv64imac_zicsr_zifencei -mabi=lp64

RVOS_IOMMU_STRICT_MODE ?= 0
ifneq ($(words $(RVOS_IOMMU_STRICT_MODE)),1)
$(error RVOS_IOMMU_STRICT_MODE must be one value)
endif
ifneq ($(filter $(RVOS_IOMMU_STRICT_MODE),0 1 2),$(RVOS_IOMMU_STRICT_MODE))
$(error RVOS_IOMMU_STRICT_MODE must be 0, 1 (map), or 2 (unmap))
endif
CFLAGS += -DRVOS_IOMMU_STRICT_MODE=$(RVOS_IOMMU_STRICT_MODE)
RVOS_IOMMU_FIXTURE ?= 0
ifneq ($(words $(RVOS_IOMMU_FIXTURE)),1)
$(error RVOS_IOMMU_FIXTURE must be one value)
endif
ifneq ($(filter $(RVOS_IOMMU_FIXTURE),0 1),$(RVOS_IOMMU_FIXTURE))
$(error RVOS_IOMMU_FIXTURE must be 0 or 1)
endif
CFLAGS += -DRVOS_IOMMU_FIXTURE=$(RVOS_IOMMU_FIXTURE)
RVOS_SHARED_HOST_FIXTURE ?= 0
ifneq ($(filter $(RVOS_SHARED_HOST_FIXTURE),0 1),$(RVOS_SHARED_HOST_FIXTURE))
$(error RVOS_SHARED_HOST_FIXTURE must be 0 or 1)
endif
CFLAGS += -DRVOS_SHARED_HOST_FIXTURE=$(RVOS_SHARED_HOST_FIXTURE)

GDB = riscv64-unknown-elf-gdb
# riscv64-unknown-elf-gcc 工具链可以同时编译汇编和 C 代码
CC = ${CROSS_COMPILE}gcc
OBJCOPY = ${CROSS_COMPILE}objcopy
OBJDUMP = ${CROSS_COMPILE}objdump

GPU_KERNEL_DIR := drivers/gpu/rvos/kernels
GPU_KERNEL_BUILD := build/gpu-kernels
GPU_KERNEL_NAMES := \
	argmax broadcast_add divergence embedding_lookup fmadd gemm pv pv_decode \
	qkt_decode qkt_scale rmsnorm rope shuffle silu softmax softmax16 \
	softmax_decode vec_add vexp vmul memcpy_dev
GPU_KERNEL_ELFS := $(GPU_KERNEL_NAMES:%=$(GPU_KERNEL_BUILD)/%.elf)
GPU_KERNEL_BINS := $(GPU_KERNEL_NAMES:%=$(GPU_KERNEL_BUILD)/%.bin)
KBIN_OBJS := $(GPU_KERNEL_NAMES:%=build/obj/gpu-kernels/%_bin.o)
.SECONDARY: $(GPU_KERNEL_ELFS) $(GPU_KERNEL_BINS)

KERNEL_C := \
	init/main.c init/driver.c \
	arch/riscv/kernel/trap.c \
	kernel/task.c kernel/syscall.c kernel/printk.c kernel/spinlock.c kernel/loader.c \
	mm/address.c \
	lib/stack.c lib/assert.c lib/string.c lib/vsprintf.c \
	drivers/base/core.c drivers/base/platform.c drivers/device-tree/fdt.c drivers/pci/pci.c \
	drivers/pci/controller/pci_ecam.c drivers/pci/controller/pci_platform.c \
	drivers/irqchip/plic.c drivers/iommu/riscv_iommu.c \
	drivers/firmware/sbi.c drivers/clocksource/riscv_timer.c \
	drivers/gpu/rvos/gpu_pci_driver.c drivers/gpu/rvos/gpgpu_runtime.c \
	drivers/gpu/rvos/gpgpu_umd.c drivers/gpu/rvos/gpu_vm.c \
	drivers/gpu/rvos/gpuva.c drivers/gpu/rvos/vram.c \
	drivers/gpu/rvos/weights.c drivers/gpu/rvos/gpu_kernels.c \
	drivers/gpu/rvos/tests/gpu_selftest.c \
	drivers/gpu/rvos/tests/test_vec_add.c \
	drivers/gpu/rvos/tests/test_float_ops.c \
	drivers/gpu/rvos/tests/test_gemm.c \
	drivers/gpu/rvos/tests/test_preload.c \
	drivers/gpu/rvos/tests/test_dma.c
KERNEL_S := arch/riscv/kernel/entry.S arch/riscv/kernel/kerneltrap.S \
	arch/riscv/kernel/switch.S
KERNEL_OBJS := $(KERNEL_C:%.c=build/obj/%.o) $(KERNEL_S:%.S=build/obj/%.o)
KERNEL_OBJS += build/obj/generated/link_app.o
# Preserve the former kernel link closure while the shared syscall/printf
# implementation lives with its userspace source owners.
KERNEL_OBJS += build/obj/userspace/app.o build/obj/userspace/printf.o

OPENSBI_DIR := ../opensbi-1.2
LIBFDT_DIR := $(OPENSBI_DIR)/lib/utils/libfdt
LIBFDT_FLAGS := -I$(OPENSBI_DIR)/include -I$(LIBFDT_DIR)
FDT_OBJS := build/obj/libfdt/fdt.o build/obj/libfdt/fdt_ro.o \
	build/obj/libfdt/fdt_check.o build/obj/libfdt/sbi_string.o
OBJS := $(KERNEL_OBJS) $(FDT_OBJS) $(KBIN_OBJS)
INCLUDE := -I./include

$(GPU_KERNEL_BUILD)/%.elf: $(GPU_KERNEL_DIR)/%.S
	@mkdir -p $(dir $@)
	${CC} -march=rv32imf_zicsr_zifencei -mabi=ilp32f \
		-nostdlib -Wl,--build-id=none -Wl,-Ttext=0x0 -o $@ $<

$(GPU_KERNEL_BUILD)/%.bin: $(GPU_KERNEL_BUILD)/%.elf
	${OBJCOPY} -O binary $< $@
	${OBJDUMP} -d $< > $(GPU_KERNEL_BUILD)/$*.dump

# objcopy sees basename.bin in its working directory, preserving
# _binary_<kernel>_bin_start/end symbols consumed by gpu_kernels.c.
build/obj/gpu-kernels/%_bin.o: $(GPU_KERNEL_BUILD)/%.bin
	@mkdir -p $(dir $@)
	cp $< $(dir $@)/$*.bin
	cd $(dir $@) && $(OBJCOPY) -I binary -O elf64-littleriscv -B riscv \
		--rename-section .data=.rodata,alloc,load,readonly,data,contents \
		$*.bin $*_bin.o
	rm -f $(dir $@)/$*.bin

build/obj/userspace/%.o: ../userspace/lib/%.c
	@mkdir -p $(dir $@)
	${CC} ${CFLAGS} $(INCLUDE) -c -o $@ $<

build/obj/libfdt/%.o: $(LIBFDT_DIR)/%.c
	@mkdir -p $(dir $@)
	${CC} ${CFLAGS} $(LIBFDT_FLAGS) -c -o $@ $<
build/obj/libfdt/sbi_string.o: $(OPENSBI_DIR)/lib/sbi/sbi_string.c
	@mkdir -p $(dir $@)
	${CC} ${CFLAGS} -I$(OPENSBI_DIR)/include -c -o $@ $<

build/obj/drivers/device-tree/fdt.o: drivers/device-tree/fdt.c
	@mkdir -p $(dir $@)
	${CC} ${CFLAGS} $(INCLUDE) $(LIBFDT_FLAGS) -c -o $@ $<

build/obj/%.o: %.c
	@mkdir -p $(dir $@)
	${CC} ${CFLAGS} $(INCLUDE) -c -o $@ $<
build/obj/%.o: %.S
	@mkdir -p $(dir $@)
	${CC} ${CFLAGS} $(INCLUDE) -c -o $@ $<

build/embed_apps: scripts/embed_apps.c
	@mkdir -p $(dir $@)
	gcc -std=c11 -O2 -Wall -Wextra -o $@ $<
build_app: build/embed_apps
.PHONY: build_app

# Make invokes the userspace sub-build once per kernel build, including under -j.
.PHONY: user-apps
user-apps:
	$(MAKE) -C ../userspace all
build/generated/link_app.S: build/embed_apps user-apps
	@mkdir -p $(dir $@)
	./build/embed_apps ../userspace/bin $@
build/obj/generated/link_app.o: build/generated/link_app.S
	@mkdir -p $(dir $@)
	${CC} ${CFLAGS} $(INCLUDE) -c -o $@ $<

os.elf: arch/riscv/kernel/os.ld $(OBJS)
	${CC} ${CFLAGS} -T $< -Wl,-Map=os.map -o $@ $(OBJS)
	${OBJCOPY} -O binary $@ os.bin

.PHONY: debug clean
# Keep the existing GDB entry point.
debug:
	@echo "os debug start..."
	@${GDB} os.elf -q -x ./gdbinit
clean:
	rm -rf build os.bin

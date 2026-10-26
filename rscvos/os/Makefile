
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

GDB = riscv64-unknown-elf-gdb
# riscv64-unknown-elf-gcc 工具链可以同时编译汇编和 C 代码
CC = ${CROSS_COMPILE}gcc
OBJCOPY = ${CROSS_COMPILE}objcopy
OBJDUMP = ${CROSS_COMPILE}objdump

GPU_KERNEL_DIR = ./gpu-kernels
GPU_KERNEL_BUILD = ./gpu-kernel-build
GPU_KERNEL_NAMES = \
	argmax \
	broadcast_add \
	divergence \
	embedding_lookup \
	fmadd \
	gemm \
	pv \
	pv_decode \
	qkt_decode \
	qkt_scale \
	rmsnorm \
	rope \
	shuffle \
	silu \
	softmax \
	softmax16 \
	softmax_decode \
	vec_add \
	vexp \
	vmul \
	memcpy_dev
GPU_KERNEL_ELFS = $(GPU_KERNEL_NAMES:%=$(GPU_KERNEL_BUILD)/%.elf)
GPU_KERNEL_BINS = $(GPU_KERNEL_NAMES:%=$(GPU_KERNEL_BUILD)/%.bin)
KBIN_OBJS = $(GPU_KERNEL_NAMES:%=%_bin.o)
.SECONDARY: $(GPU_KERNEL_ELFS) $(GPU_KERNEL_BINS)

SRCS_ASM = \
	entry.S \
	kerneltrap.S \
	switch.S \
	link_app.S \

SRCS_C = \
	sbi.c \
	main.c \
	printk.c \
	trap.c \
	syscall.c \
	string.c \
	app.c \
	timer.c \
	stack.c \
	address.c \
	task.c \
	spinlock.c \
	assert.c \
	vsprintf.c \
	printf.c \
	loader.c \
	pci_ecam.c \
	pci_enumerate.c \
	iommu.c \
	plic.c \
	gpu_vm.c \
	gpuva.c \
	gpu_selftest.c \
	gpgpu_runtime.c \
	gpgpu_umd.c \
	test_vec_add.c \
	gpu_kernels.c \
	test_float_ops.c \
	vram.c \
	test_gemm.c \
	weights.c \
	test_preload.c \
	test_dma.c \

INCLUDE:=-I./include
SRC:=./src
LIB:=./lib
# 将源文件替换为 .o 文件
OBJS = $(SRCS_ASM:.S=.o)
OBJS += $(SRCS_C:.c=.o)


$(GPU_KERNEL_BUILD):
	mkdir -p $@

$(GPU_KERNEL_BUILD)/%.elf: $(GPU_KERNEL_DIR)/%.S | $(GPU_KERNEL_BUILD)
	${CC} -march=rv32imf_zicsr_zifencei -mabi=ilp32f \
		-nostdlib -Wl,--build-id=none -Wl,-Ttext=0x0 -o $@ $<

$(GPU_KERNEL_BUILD)/%.bin: $(GPU_KERNEL_BUILD)/%.elf
	${OBJCOPY} -O binary $< $@
	${OBJDUMP} -d $< > $(GPU_KERNEL_BUILD)/$*.dump

%_bin.o: $(GPU_KERNEL_BUILD)/%.bin
	cp $< $*.bin
	${OBJCOPY} -I binary -O elf64-littleriscv -B riscv \
		--rename-section .data=.rodata,alloc,load,readonly,data,contents \
		$*.bin $@
	rm -f $*.bin

os.elf: ${OBJS} ${KBIN_OBJS}
	${CC} ${CFLAGS} -T os.ld -Wl,-Map=os.map -o os.elf $^
	${OBJCOPY} -O binary os.elf os.bin

%.o : $(SRC)/%.c
	${CC} ${CFLAGS} $(INCLUDE) -c -o $@ $<

%.o : $(LIB)/%.c
	${CC} ${CFLAGS} $(INCLUDE) -c -o $@ $<

%.o : $(SRC)/%.S
	${CC} ${CFLAGS} $(INCLUDE) -c -o $@ $<

build_app: build.c
	gcc $< -o build.out
.PHONY : debug
debug: 
	@echo "os debug start..."
	@${GDB} os.elf -q -x ./gdbinit

.PHONY : clean
clean:
	rm -rf *.o *.bin *.out $(GPU_KERNEL_BUILD)

CROSS_DEVICE ?= riscv64-unknown-elf
CROSS_HOST   ?= $(shell command -v riscv64-linux-gnu-gcc >/dev/null 2>&1 && \
	printf '%s' riscv64-linux-gnu || printf '%s' riscv64-unknown-elf)

CXX      := $(CROSS_DEVICE)-g++
OBJCOPY  := $(CROSS_DEVICE)-objcopy
OBJDUMP  := $(CROSS_DEVICE)-objdump
READELF  := $(CROSS_DEVICE)-readelf
NM       := $(CROSS_DEVICE)-nm
HOST_CC  := $(CROSS_HOST)-gcc
HOST_AR  := $(CROSS_HOST)-ar

KERNELS := \
	argmax broadcast_add divergence embedding_lookup fmadd gemm pv pv_decode \
	qkt_decode qkt_scale rmsnorm rope shuffle silu softmax softmax16 \
	softmax_decode vec_add vexp vmul

DEVICE_CXXFLAGS := -std=c++17 -O2 -ffreestanding -nostdlib -fno-builtin \
	-fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit \
	-fno-unwind-tables -fno-asynchronous-unwind-tables -fno-stack-protector \
	-fno-pic -fno-pie -ffp-contract=off \
	-fno-reorder-blocks -fno-reorder-blocks-and-partition \
	-msmall-data-limit=0 -mno-relax \
	-march=rv32imf_zicsr_zifencei -mabi=ilp32f
HOST_CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -ffreestanding \
	-march=rv64gc -mabi=lp64d -I.

RV32_OBJS := $(KERNELS:%=build/%.rv32.o)
ELFS      := $(KERNELS:%=%.elf)
BINS      := $(KERNELS:%=%.bin)
DUMPS     := $(KERNELS:%=%.dump)
BLOB_OBJS := $(KERNELS:%=build/%_bin.o)
REGISTRY  := build/gpgpu_kernels.o
LIB       := libgpgpu_kernels.a

.DEFAULT_GOAL := all
.DELETE_ON_ERROR:
.SECONDARY: $(ELFS) $(BINS) $(RV32_OBJS)

.PHONY: all clean list deploy audit
all: $(BINS) $(DUMPS) $(LIB)
audit: $(BINS)

build:
	mkdir -p $@

build/%.rv32.o: %.cpp device_intrinsics.hpp Makefile | build
	$(CXX) $(DEVICE_CXXFLAGS) -c -o $@ $<

%.elf: build/%.rv32.o device-kernel.ld
	$(CXX) $(DEVICE_CXXFLAGS) -nostartfiles -nodefaultlibs \
		-Wl,--build-id=none -Wl,--no-relax -Wl,-T,device-kernel.ld -o $@ $<

%.bin: %.elf audit-kernel.sh
	$(OBJCOPY) -O binary $< $@
	bash ./audit-kernel.sh $< $@ $(READELF) $(NM) $(OBJDUMP)

%.dump: %.elf
	$(OBJDUMP) -d $< > $@

build/%_bin.o: %.bin | build
	cp $< build/$*.bin
	cd build && $(OBJCOPY) -I binary -O elf64-littleriscv -B riscv \
		--rename-section .data=.rodata,alloc,load,readonly,data,contents \
		$*.bin $*_bin.o
	rm -f build/$*.bin

$(REGISTRY): gpgpu_kernels.c gpgpu_kernels.h Makefile | build
	$(HOST_CC) $(HOST_CFLAGS) -c -o $@ $<

$(LIB): $(BLOB_OBJS) $(REGISTRY)
	rm -f $@
	$(HOST_AR) rcs $@ $^
	@test "$$($(HOST_AR) t $@ | wc -l)" -eq "$(shell expr $(words $(KERNELS)) + 1)"

registry-smoke.elf: registry_smoke.c gpgpu_kernels.h $(LIB)
	$(HOST_CC) $(HOST_CFLAGS) -nostdlib -static -fno-pie -no-pie \
		-Wl,--build-id=none -Wl,-e,_start -o $@ $< $(LIB)

list:
	@printf 'Kernels: %s\n' '$(KERNELS)'

deploy: $(BINS)
	scp -P 12055 $(BINS) root@localhost:/tmp/

clean:
	rm -rf build $(ELFS) $(BINS) $(DUMPS) $(LIB) registry-smoke.elf

CROSS_COMPILE = riscv64-unknown-elf-
CFLAGS = -nostdlib -fno-builtin -mcmodel=medany \
	-march=rv64imac_zicsr_zifencei -mabi=lp64

CC = ${CROSS_COMPILE}gcc
OBJCOPY = ${CROSS_COMPILE}objcopy
OBJDUMP = ${CROSS_COMPILE}objdump
INCLUDE:=-I../include

LIB = ../lib

.PHONY: all clean

all: gpuumd gpuwait tgpucuda tgpuqwen

gpuumd: gpuumd.c $(LIB)/*.c
	${CC} ${CFLAGS} $(INCLUDE) -T user.ld -Wl,-Map=gpuumd.map -o bin/gpuumd $^

gpuwait: gpuwait.c $(LIB)/*.c
	${CC} ${CFLAGS} $(INCLUDE) -T user.ld -Wl,-Map=gpuwait.map -o bin/gpuwait $^

tgpucuda: tgpucuda.c $(LIB)/*.c
	${CC} ${CFLAGS} $(INCLUDE) -T user.ld -Wl,-Map=tgpucuda.map -o bin/tgpucuda $^

tgpuqwen: tgpuqwen.c $(LIB)/*.c
	${CC} ${CFLAGS} $(if $(filter 1,$(RVOSGPGPU_QWEN_DIAGNOSTIC)),-DQWEN_DIAGNOSTIC,) $(INCLUDE) -T user.ld -Wl,-Map=tgpuqwen.map -o bin/tgpuqwen $^

clean:
	rm -f bin/gpuumd bin/gpuwait bin/tgpucuda bin/tgpuqwen bin/write bin/time \
		gpuumd.map gpuwait.map tgpucuda.map tgpuqwen.map write.map time.map

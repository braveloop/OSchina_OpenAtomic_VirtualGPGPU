CROSS_COMPILE = riscv64-unknown-elf-
CFLAGS = -nostdlib -fno-builtin -mcmodel=medany \
	-march=rv64imac_zicsr_zifencei -mabi=lp64

CC = ${CROSS_COMPILE}gcc
OBJCOPY = ${CROSS_COMPILE}objcopy
OBJDUMP = ${CROSS_COMPILE}objdump
INCLUDE:=-I../include

LIB = ../lib

.PHONY: all clean objdump_time objdump_write

all: gpuumd gpuwait tgpucuda write time

gpuumd: gpuumd.c $(LIB)/*.c
	${CC} ${CFLAGS} $(INCLUDE) -T user.ld -Wl,-Map=gpuumd.map -o bin/gpuumd $^

gpuwait: gpuwait.c $(LIB)/*.c
	${CC} ${CFLAGS} $(INCLUDE) -T user.ld -Wl,-Map=gpuwait.map -o bin/gpuwait $^

tgpucuda: tgpucuda.c $(LIB)/*.c
	${CC} ${CFLAGS} $(INCLUDE) -T user.ld -Wl,-Map=tgpucuda.map -o bin/tgpucuda $^

write: write.c $(LIB)/*.c
	${CC} ${CFLAGS} $(INCLUDE) -T user.ld -Wl,-Map=write.map -o bin/write $^

time: time.c $(LIB)/*.c
	${CC} ${CFLAGS} $(INCLUDE) -T user.ld -Wl,-Map=time.map -o bin/time $^

objdump_time:
	${OBJDUMP} -d bin/time > time.txt
objdump_write:
	${OBJDUMP} -d bin/write > write.txt

clean:
	rm -f bin/gpuumd bin/gpuwait bin/tgpucuda bin/write bin/time \
		gpuumd.map gpuwait.map tgpucuda.map write.map time.map

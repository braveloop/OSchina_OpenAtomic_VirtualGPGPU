CROSS_COMPILE = riscv64-unknown-elf-
CFLAGS = -nostdlib -fno-builtin -mcmodel=medany \
	-march=rv64imac_zicsr_zifencei -mabi=lp64
RVOS_SHARED_HOST_FIXTURE ?= 0
ifneq ($(filter $(RVOS_SHARED_HOST_FIXTURE),0 1),$(RVOS_SHARED_HOST_FIXTURE))
$(error RVOS_SHARED_HOST_FIXTURE must be 0 or 1)
endif
CFLAGS += -DRVOS_SHARED_HOST_FIXTURE=$(RVOS_SHARED_HOST_FIXTURE)
CC = ${CROSS_COMPILE}gcc
KERNEL_DIR := ../os
INCLUDE := -I$(KERNEL_DIR)/include
USER_LIBS := lib/app.c lib/printf.c lib/gpu_runtime.c \
	lib/tgpu_runtime_api.c $(KERNEL_DIR)/lib/string.c \
	$(KERNEL_DIR)/lib/vsprintf.c
USER_HEADERS := $(wildcard $(KERNEL_DIR)/include/rvos/*.h)
APPS := gpuumd gpuwait tgpucuda tgpuqwen

.PHONY: all clean
all: $(APPS:%=bin/%)

bin:
	mkdir -p $@

bin/%: %.c $(USER_LIBS) $(USER_HEADERS) user.ld | bin
	${CC} ${CFLAGS} $(if $(and $(filter tgpuqwen,$*),$(filter 1,$(RVOSGPGPU_QWEN_DIAGNOSTIC))),-DQWEN_DIAGNOSTIC,) \
		$(INCLUDE) -T user.ld -Wl,-Map=$*.map -o $@ $< $(USER_LIBS)

clean:
	rm -f $(APPS:%=bin/%) bin/write bin/time \
		$(APPS:%=%.map) write.map time.map

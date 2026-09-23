CC     = riscv64-linux-gnu-gcc
AR     = riscv64-linux-gnu-ar
CFLAGS = -I.. -I../include
KERNEL_DIR = ../../kernels
KERNEL_LIB = $(KERNEL_DIR)/libgpgpu_kernels.a
CFLAGS += -I$(KERNEL_DIR)

SRC = ../libgpgpu.c ../src/buddy.c ../src/slab_cache.c ../src/kv_cache.c ../src/weight_loader.c ../src/transformer.c

# 自动发现当前目录下所有的 .c 源文件（你的测试程序）
C_SRCS := $(wildcard *.c)
# 生成的可执行文件名：将 .c 替换为 空（去掉后缀）
TARGETS := $(C_SRCS:.c=)

.DEFAULT_GOAL := all

.PHONY: all deploy clean FORCE
FORCE:

# 默认目标：编译所有可执行文件
all: $(KERNEL_LIB) $(TARGETS)

$(KERNEL_LIB): FORCE
	$(MAKE) -C $(KERNEL_DIR) libgpgpu_kernels.a

test_kernel_registry: test_kernel_registry.c $(KERNEL_DIR)/gpgpu_kernels.h $(KERNEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(KERNEL_LIB)

# 模式规则：如何从任意 .c 文件生成对应的可执行文件
%: %.c $(SRC) $(KERNEL_LIB)
	$(CC) $(CFLAGS) -o $@ $< $(SRC) -lm $(KERNEL_LIB)

# 部署：将所有可执行文件 scp 到远程
deploy:
	scp -P 12055 $(TARGETS) root@localhost:/root/

# 清理：删除所有生成的可执行文件
clean:
	rm -f $(TARGETS)

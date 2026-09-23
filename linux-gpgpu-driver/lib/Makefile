CC     = riscv64-linux-gnu-gcc
AR     = riscv64-linux-gnu-ar
LD     = riscv64-linux-gnu-ld
KERNEL_DIR = ../kernels
KERNEL_LIB = $(KERNEL_DIR)/libgpgpu_kernels.a
KERNEL_BUNDLE = src/gpgpu_kernel_bundle.o
CFLAGS = -Wall -I./include -I. -I$(KERNEL_DIR)

SRC = src/buddy.c src/slab_cache.c src/kv_cache.c libgpgpu.c src/weight_loader.c src/transformer.c
OBJ = $(SRC:.c=.o)

.DEFAULT_GOAL := libgpgpu.a

.PHONY: FORCE clean
FORCE:

libgpgpu.a: $(OBJ) $(KERNEL_BUNDLE)
	$(AR) rcs $@ $^

$(KERNEL_LIB): FORCE
	$(MAKE) -C $(KERNEL_DIR) libgpgpu_kernels.a

$(KERNEL_BUNDLE): $(KERNEL_LIB)
	$(LD) -r --whole-archive $(KERNEL_LIB) --no-whole-archive -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJ) $(KERNEL_BUNDLE) libgpgpu.a
	$(MAKE) -C $(KERNEL_DIR) clean

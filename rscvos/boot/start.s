# fence.i is part of Zifencei in current RISC-V toolchains.
	.option arch, +zifencei

# 一个字一个字的循环加载固件到 DRAM处
	.macro load_data,_src_start,_dst_start,_dst_end
	bgeu	\_dst_start, \_dst_end, 2f
1:
	lw      t0, (\_src_start)
	sw      t0, (\_dst_start)
	addi    \_src_start, \_src_start, 4
	addi    \_dst_start, \_dst_start, 4
	bltu    \_dst_start, \_dst_end, 1b
2:
	.endm

	.section .text
	.globl _start
	.type _start,@function

_start:
	/* Hart 0 is the only flash-to-DRAM copier.  Secondary Harts must not
	 * read a destination while Hart 0 is still overwriting it. */
	csrr	t0, mhartid
	beqz	t0, .Lhart0_load
	la	t0, __boot_release
.Lwait_release:
	lw	t1, 0(t0)
	beqz	t1, .Lwait_release
	fence	r, rw
	j	.Llaunch

.Lhart0_load:
	//load opensbi_fw.bin 
	//[0x20200000:0x20400000] --> [0x80000000:0x80200000]
    li		a0,	0x202
	slli	a0,	a0, 20      //a0 = 0x20200000
    li		a1,	0x800
	slli	a1,	a1, 20      //a1 = 0x80000000
    li		a2,	0x802
	slli	a2,	a2, 20      //a2 = 0x80200000
	load_data a0,a1,a2

	//load qemu_sbi.dtb
	//[0x20080000:0x20100000] --> [0x82200000:0x82280000]
    li		a0,	0x2008
	slli	a0,	a0, 16       //a0 = 0x20080000
    li		a1,	0x822
	slli	a1,	a1, 20       //a1 = 0x82200000
    li		a2,	0x8228
	slli	a2,	a2, 16       //a2 = 0x82280000
	load_data a0,a1,a2

	//load trusted_fw.bin
	//[0x20400000:0x20800000] --> [0xb0000000:0xb0400000]
    li		a0,	0x204
	slli	a0,	a0, 20      //a0 = 0x20400000
    li		a1,	0xb00
	slli	a1,	a1, 20      //a1 = 0xb0000000
    li		a2,	0xb04
	slli	a2,	a2, 20      //a2 = 0xb0400000
	load_data a0,a1,a2
	
	# //load qemu_uboot.dtb
	# //[0x20100000:0x20180000] --> [0x82000000:0x82080000]
    # li		a0,	0x201
	# slli	a0,	a0, 20       //a0 = 0x20100000
	# li		a1,	0x820
	# slli	a1,	a1, 20       //a1 = 0x82000000
    # li		a2,	0x8208
	# slli	a2,	a2, 16       //a2 = 0x82080000
	# load_data a0,a1,a2

	//load os.bin (6 MiB)
	//[0x20800000:0x20E00000] --> [0x80200000:0x80800000]
    li		a0,	0x208
	slli	a0,	a0, 20      //a0 = 0x20800000
    li		a1,	0x802
	slli	a1,	a1, 20      //a1 = 0x80200000
    li		a2,	0x808
	slli	a2,	a2, 20      //a2 = 0x80800000
	load_data a0,a1,a2
.Llaunch:
	fence.i
    csrr    a0, mhartid
    li		a1,	0x822
	slli	a1,	a1, 20       //a1 = 0x82200000
    li	    t0,	0x800
	slli	t0,	t0, 20       //t0 = 0x80000000
    jr      t0

    .end

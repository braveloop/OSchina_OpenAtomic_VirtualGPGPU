# SPDX-License-Identifier: GPL-2.0
# Keep the Linux, QEMU and U-Boot trees clean. Run one top-level goal at a time.
.NOTPARALLEL:
.PHONY: all sources qemu kernel firmware uboot busybox userspace image run test qtest security trace bench
all sources qemu kernel firmware uboot busybox userspace image run test qtest security trace bench:
	@bash scripts/tgpu-linux.sh $@

.PHONY: where help
export TOPIC
where:
	@python3 scripts/where.py

help:
	@echo 'make where [TOPIC=...]             按目录、模块或入口函数查找源码'
	@echo 'make all                           构建整套系统和开发镜像'
	@echo 'make run                           运行已构建的镜像'
	@echo 'make kernel uboot image            更新内核、启动代码和镜像（重建开发盘）'
	@echo 'make test / security / trace       功能测试、启动故障测试、轨迹采集'
	@echo 'make qtest / bench                 设备测试、Qwen 推理基准'

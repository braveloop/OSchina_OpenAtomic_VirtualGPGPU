# SPDX-License-Identifier: GPL-2.0
# Keep the Linux, QEMU and U-Boot trees clean. Run one top-level goal at a time.
.NOTPARALLEL:
.PHONY: all sources qemu kernel firmware uboot busybox userspace image run test qtest security trace bench test-chat
all sources qemu kernel firmware uboot busybox userspace image run test qtest security trace bench test-chat:
	@bash scripts/tgpu-linux.sh $@

SUITES := qemu uboot kunit kselftest ltp igt runtime security
.PHONY: test-all $(addprefix test-,$(SUITES))
test-all $(addprefix test-,$(SUITES)):
	@python3 -B tests/suites/run.py $(@:test-%=%)

.PHONY: boot-log boot-time boot-live boot-status
boot-time: private boot_flags := --summary
boot-live: private boot_flags := --follow
boot-status: private boot_flags := --status
boot-log boot-time boot-live boot-status:
	@python3 -B platform/qemu/bootlog.py $(boot_flags) $${UART:+--port "$$UART"} $${BOOT_DIR:+"$$BOOT_DIR"}

.PHONY: where core help
export TOPIC
where:
	@python3 scripts/where.py

core:
	@python3 scripts/where.py --core

help:
	@echo 'make core [TOPIC=...]              查核心重写文件、函数区间和行数'
	@echo 'make where [TOPIC=...]             按目录、模块或入口函数查找源码'
	@echo 'make all                           构建整套系统和开发镜像'
	@echo 'make run                           先看 SE，再看 AP，开发态按提示回车进入 Linux'
	@echo 'make run LOG_LEVEL=NORMAL          可选 ERROR/WARN/INFO/DEBUG（默认）/TRACE 或 NORMAL/RELEASE'
	@echo 'make boot-status LOG_LEVEL=TRACE   统计两路启动行数和耗时，过滤只影响显示'
	@echo 'make boot-log / boot-time           合并最近一次启动的双串口日志 / 查看关键时间点'
	@echo 'make boot-live [UART=se|ap]         实时查看串口，自动跟随下一次启动'
	@echo 'make boot-status [BOOT_DIR=...]     查看固件包、系统槽、启动阶段和排查建议'
	@echo 'make kernel uboot image            更新内核、启动代码和镜像（重建开发盘）'
	@echo 'make test / security / trace       功能测试、启动故障测试、轨迹采集'
	@echo 'make qtest / bench                 设备测试、Qwen 推理基准'
	@echo 'make test-chat                     检查 Qwen 分词、单卡和六卡多轮对话、退出及关机'
	@echo 'make test-all                      运行八组测试，生成 JSON 和 JUnit 报告'
	@echo 'make test-<组名>                   $(SUITES)'

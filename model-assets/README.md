# Qwen2-0.5B-Instruct 模型资产

本目录存放宿主机准备的推理输入。运行向量加、检查启动和采集 RV32 Trace 都不需要这些文件。

## 1. 准备模型

在仓库根目录执行 `python3 scripts/model/prepare-qwen-assets.py --check`。如果出现 `QWEN_ASSETS_PASS`，可以直接运行 `make bench`。文件缺失时按[第 26 章](../manuscripts/part-08-inference/26-weights.md)从本地快照转换或下载固定版本。

## 2. 每份文件由谁使用

- `qwen2-0.5b-fp32.bin` 保存整套 FP32 权重。单卡运行用完整文件，六卡运行由[分片脚本](../scripts/model/prepare-qwen-shards.sh)切成 `card0` 至 `card5` 六份。
- `sincos.bin` 保存旋转位置编码表。驱动给当前 Context 建立只读映射。
- `tokenizer/` 保存文本和 token ID 的转换材料。测速输入 ID 已写在[客体程序](../tests/linux/qwen.c)中。
- [SHA256SUMS](SHA256SUMS) 用于校验基础文件。六份分片由脚本逐段对照完整文件，长度相同也要核对内容。

## 3. 校验失败时

先查完整权重，再查出错卡的分片起点和长度，最后核对 QEMU 启动时给该卡指定的文件。分片顺序及复现命令见[第 29 章](../manuscripts/part-08-inference/29-sharding.md)。使用与分发条件见[模型许可](LICENSE.Qwen2-0.5B-Instruct)。

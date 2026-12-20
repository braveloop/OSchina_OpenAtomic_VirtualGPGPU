# Qwen2-0.5B-Instruct 模型资产

本目录存放宿主机准备的推理输入。运行向量加、检查启动和采集 RV32 Trace 都不需要这些文件。

## 1. 准备模型

文件缺失时按[第 15 章](../manuscripts/15-inference.md)从本地快照转换或下载固定版本。在宿主仓库根目录执行以下命令。

```bash
python3 scripts/model/prepare-qwen-assets.py --check
bash scripts/model/prepare-qwen-shards.sh
make run
```

脚本会核对完整文件和每个分片的内容。看到 Linux 提示符 `~ #` 后输入 `qwen tgpu=1` 或 `qwen tgpu=6`。单卡和六卡可在同次开机中轮流使用，`/exit` 返回 Shell。固定测速另用 `make bench`。首次使用旧镜像需重新构建，`make image` 会重建开发盘。

## 2. 每份文件由谁使用

- `qwen2-0.5b-fp32.bin` 保存整套 FP32 权重。单卡运行用完整文件，六卡运行由[分片脚本](../scripts/model/prepare-qwen-shards.sh)切成 `card0` 至 `card5` 六份。
- `sincos.bin` 保存旋转位置编码表。驱动给当前 Context 建立只读映射。
- `tokenizer/` 保存文本和 token ID 的转换材料。构建时[词表生成器](../userspace/qwen/build_vocab.py)把词表和合并规则编入客体 `/bin/qwen`。只有[固定测速](../tests/linux/qwen.c)直接使用预先记录的输入 ID。
- [SHA256SUMS](SHA256SUMS) 用于校验基础文件。六份分片由脚本逐段对照完整文件，长度相同也要核对内容。

## 3. 校验失败时

先查完整权重，再查出错卡的分片起点和长度，最后核对 QEMU 启动时给该卡指定的文件。分片顺序及复现命令见[第 15 章](../manuscripts/15-inference.md)。使用与分发条件见[模型许可](LICENSE.Qwen2-0.5B-Instruct)。

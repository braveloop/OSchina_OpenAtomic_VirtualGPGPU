/* SPDX-License-Identifier: GPL-2.0 */
#ifndef QWEN_INFERENCE_H
#define QWEN_INFERENCE_H
#include "tgpu.h"
#include "abi/gpgpu_abi.h"

enum { MAX_OPS = 9 * 24 + 3, QWEN_CONTEXT = 1024 };
struct stage {
    TgpuContext ctx;
    TgpuMemory mem;
    struct tgpu_fast_op ops[MAX_OPS];
    unsigned count, sequence;
    int unbatched;
};

int qwen_open(struct stage *stages, unsigned cards, unsigned sequence, int unbatched);
int qwen_forward(struct stage *stages, unsigned cards, uint32_t pos, uint32_t token,
                 uint32_t *next);
void qwen_close(struct stage *stages, unsigned cards);
#endif

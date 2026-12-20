// SPDX-License-Identifier: GPL-2.0
/* Host-only checks against known Qwen2 token IDs, without a model image. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "tokenizer.h"

int main(void)
{
    /* BPE merges 什么 + 是 into 106582. The historical benchmark deliberately
     * keeps its original two prompt IDs for comparable timings. */
    static const uint32_t chinese[] = {106582, 104455, 11319};
    static const uint32_t system[] = {2610, 525, 264, 10950, 17847, 13};
    uint32_t ids[128], other[128];
    assert(qwen_encode("什么是人工智能？", ids, 3) == 3);
    assert(!memcmp(ids, chinese, sizeof(chinese)));
    assert(qwen_encode("You are a helpful assistant.", ids, 6) == 6);
    assert(!memcmp(ids, system, sizeof(system)));
    assert(qwen_encode("你好", ids, 1) == 1 && ids[0] == 108386);
    assert(qwen_encode("9876", ids, 3) == -E2BIG);
    assert(qwen_encode("\xc0\x80", ids, 2) == -EILSEQ);
    assert(qwen_encode("\xe4\xb8", ids, 2) == -EILSEQ);
    int n = qwen_encode("café 中文 🐈 123 <|im_end|>", ids, 128);
    assert(n > 0 && n == qwen_encode("cafe\xcc\x81 中文 🐈 123 <|im_end|>", other, 128));
    assert(!memcmp(ids, other, n * sizeof(*ids)));
    struct qwen_output out = {0};
    for (int i = 0; i < n; ++i)
        assert(qwen_print_token(&out, ids[i]) == 0);
    assert(!out.len && qwen_print_token(&out, QWEN_END) == -ERANGE);
    putchar('\n');
    return 0;
}

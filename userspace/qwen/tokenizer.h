/* SPDX-License-Identifier: GPL-2.0 */
#ifndef QWEN_TOKENIZER_H
#define QWEN_TOKENIZER_H
#include <stdint.h>
#include <stddef.h>

enum { QWEN_INPUT_BYTES = 2048, QWEN_EOT = 151643, QWEN_START = 151644, QWEN_END = 151645 };

int qwen_encode(const char *line, uint32_t *tokens, size_t capacity);
/* Buffer incomplete UTF-8 across token boundaries. */
struct qwen_output {
    unsigned char bytes[4];
    unsigned len;
};
int qwen_print_token(struct qwen_output *out, uint32_t id);
#endif

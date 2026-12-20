// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include "qwen.h"
#include "tokenizer.h"

enum { MAX_REPLY = 256 };
#define LEN(a) (sizeof(a) / sizeof((a)[0]))

/* tokenizer_config.json uses ChatML with the default system turn
 * "You are a helpful assistant." Only the new turn needs prefill. */
static int answer(struct stage *stages, unsigned cards, unsigned *pos, const char *line)
{
    static const uint32_t system_turn[] = {
        QWEN_START, 8948, 198, 2610, 525, 264, 10950, 17847, 13, QWEN_END, 198
    };
    static const uint32_t end_turn[] = { QWEN_END, 198 };
    static const uint32_t user[] = { QWEN_START, 872, 198 };
    static const uint32_t assistant[] = { QWEN_END, 198, QWEN_START, 77091, 198 };
    struct qwen_output out = {0};
    uint32_t prompt[QWEN_CONTEXT], id;
    unsigned n = *pos ? LEN(end_turn) : LEN(system_turn);
    memcpy(prompt, *pos ? end_turn : system_turn, n * sizeof(*prompt));
    memcpy(prompt + n, user, sizeof(user));
    n += LEN(user);
    int count = qwen_encode(line, prompt + n, QWEN_CONTEXT - n - LEN(assistant));
    if (count == -EILSEQ) {
        puts("输入不是有效的 UTF-8，请重新输入。");
        return 0;
    }
    if (count < 0 || *pos + n + count + LEN(assistant) >= QWEN_CONTEXT) {
        puts("上下文空间不足，请缩短问题或用 /clear 开始新对话。");
        return 0;
    }
    if (!count)
        return 0;
    n += count;
    memcpy(prompt + n, assistant, sizeof(assistant));
    n += LEN(assistant);

    fputs("Qwen > ", stdout);
    for (unsigned i = 0; i < n; i++) {
        int rc = qwen_forward(stages, cards, *pos, prompt[i], i + 1 == n ? &id : NULL);
        if (rc)
            return rc;
        ++*pos;
    }
    unsigned generated = 0;
    while (id != QWEN_END && id != QWEN_EOT && id != QWEN_START &&
           generated < MAX_REPLY && *pos < QWEN_CONTEXT) {
        int rc = qwen_print_token(&out, id);
        if (rc)
            return rc;
        /* Commit even the last displayed token to the session's KV cache. */
        rc = qwen_forward(stages, cards, *pos, id, &id);
        if (rc)
            return rc;
        ++*pos;
        ++generated;
    }
    putchar('\n');
    if (*pos == QWEN_CONTEXT)
        puts("[上下文已满，输入 /clear 开始新对话]");
    else if (generated == MAX_REPLY && id < QWEN_EOT)
        puts("[已达到单次回复上限，可输入“继续”]");
    return 0;
}

static int chat(struct stage *stages, unsigned cards)
{
    unsigned pos = 0;
    char line[QWEN_INPUT_BYTES + 2];
    printf("Qwen2-0.5B-Instruct | tgpu=%u | 上下文 %u tokens\n", cards, QWEN_CONTEXT);
    puts("输入问题后按 Enter。/clear 清空对话，/exit 返回 Linux。");
    for (;;) {
        fputs("You > ", stdout);
        if (!fgets(line, sizeof(line), stdin)) {
            putchar('\n');
            return ferror(stdin) ? -EIO : 0;
        }
        if (!strchr(line, '\n') && !feof(stdin)) {
            int c;
            while ((c = getchar()) != EOF && c != '\n')
                ;
            printf("单行最多 %u 字节，请缩短问题。\n", QWEN_INPUT_BYTES);
            continue;
        }
        line[strcspn(line, "\r\n")] = 0;
        if (!strcmp(line, "/exit") || !strcmp(line, "/quit"))
            return 0;
        if (!strcmp(line, "/clear")) {
            /* Reusing position zero makes the previous prefix invisible. */
            pos = 0;
            puts("已清空对话。");
            continue;
        }
        if (*line && line[strspn(line, " \t")]) {
            int rc = answer(stages, cards, &pos, line);
            if (rc)
                return rc;
        }
    }
}

int main(int argc, char **argv)
{
    struct stage stages[6] = {0};
    if (argc != 2 || (strcmp(argv[1], "tgpu=1") && strcmp(argv[1], "tgpu=6"))) {
        fprintf(stderr, "Usage: qwen tgpu=1 | qwen tgpu=6\n");
        return 2;
    }
    unsigned cards = argv[1][5] - '0';
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("正在初始化 %u 张 TGPU ...\n", cards);
    int rc = qwen_open(stages, cards, QWEN_CONTEXT, 0);
    if (!rc) {
        struct termios old, tty;
        int restore = tcgetattr(STDIN_FILENO, &old) == 0;
        if (restore) {
            tty = old;
            tty.c_iflag |= IUTF8;  /* Erase an entire Chinese character on Backspace. */
            tcsetattr(STDIN_FILENO, TCSANOW, &tty);
        }
        rc = chat(stages, cards);
        if (restore)
            tcsetattr(STDIN_FILENO, TCSANOW, &old);
    } else if (rc == -ENODATA || rc == -EINVAL) {
        fputs("当前卡缺少对应的 Qwen 权重。请在宿主准备模型和分片后重新启动 make run。\n", stderr);
    }
    qwen_close(stages, cards);
    if (rc)
        fprintf(stderr, "Qwen failed: %s\n", strerror(-rc));
    return !!rc;
}

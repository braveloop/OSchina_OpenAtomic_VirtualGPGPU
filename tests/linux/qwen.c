// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "qwen.h"

enum { SEQ = 128, MAX_NEW = 48 };
/* <|im_start|>user\n什么是人工智能？<|im_end|>\n<|im_start|>assistant\n */
static const uint32_t standard[] = {
    151644, 872, 198, 99245, 20412, 104455, 11319, 151645, 198, 151644, 77091, 198
};
/* The two historical prompts include the system turn. */
static const uint32_t regression[] = {
    151644, 8948, 198, 2610, 525, 264, 10950, 17847, 13, 151645,
    198, 151644, 872, 198, 108386, 151645, 198, 151644, 77091, 198,
};
static const uint32_t challenge[] = {
    151644, 8948, 198, 2610, 525, 264, 10950, 17847, 13, 151645,
    198, 151644, 872, 198, 14880, 11622, 105321, 104136, 100678,
    101916, 20412, 105681, 9370, 1773, 151645, 198, 151644, 77091, 198,
};
#define LENGTH(a) (sizeof(a) / sizeof((a)[0]))
_Static_assert(LENGTH(challenge) + MAX_NEW <= SEQ, "KV cache capacity");
_Static_assert(MAX_OPS <= TGPU_BATCH_MAX, "batch capacity");
static int unbatched;
#define TRY(call) do { int rc = (call); if (rc) { \
    fprintf(stderr, "%s: %s\n", #call, strerror(-rc)); return rc; } } while (0)

/* An invalid entry in the second IB must reject the entire list before
 * ringing the first doorbell. Use a private stream for the expected error. */
static int check_batch_rejection(struct stage *s)
{
    struct tgpu_fast_op ops[GPGPU_IB_MAX_COMMANDS + 1];
    struct tgpu_perf before, after;
    TgpuStream stream;

    for (unsigned i = 0; i < LENGTH(ops); i++)
        ops[i] = s->ops[0];
    ops[GPGPU_IB_MAX_COMMANDS].arg_offset = 1;
    TRY(tgpuGetPerf(s->ctx, &before));
    TRY(tgpuStreamCreate(s->ctx, &stream));
    int rc = tgpuLaunchFastBatchAsync(s->ctx, stream, s->mem, ops, LENGTH(ops));
    int status = tgpuStreamDestroy(s->ctx, stream);
    TRY(tgpuGetPerf(s->ctx, &after));
    if (rc || status != -EINVAL || after.doorbells != before.doorbells ||
        after.fast != before.fast)
        return -EIO;
    puts("QWEN_BATCH rejected malformed second IB before submission");
    return 0;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        exit(1);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int counters(struct stage *stages, unsigned cards, struct tgpu_perf *total)
{
    *total = (struct tgpu_perf){0};
    for (unsigned i = 0; i < cards; i++) {
        struct tgpu_perf p;
        TRY(tgpuGetPerf(stages[i].ctx, &p));
        total->fast += p.fast;
        total->doorbells += p.doorbells;
        total->exec_ns += p.exec_ns;
    }
    return 0;
}

static int bench(struct stage *stages, unsigned cards, const char *profile)
{
    const uint32_t *prompt = standard;
    unsigned inputs = LENGTH(standard), limit = 32;
    struct tgpu_perf before, after;
    uint32_t ids[MAX_NEW], warmup;
    if (!strcmp(profile, "challenge")) {
        prompt = challenge;
        inputs = LENGTH(challenge);
        limit = MAX_NEW;
    } else if (!strcmp(profile, "regression")) {
        prompt = regression;
        inputs = LENGTH(regression);
        limit = 8;
    } else if (strcmp(profile, "standard")) {
        return -EINVAL;
    }
    TRY(qwen_open(stages, cards, SEQ, unbatched));
    if (!unbatched)
        TRY(check_batch_rejection(stages));
    /* Start over at position 0: it overwrites the only warmup KV entry. */
    TRY(qwen_forward(stages, cards, 0, prompt[0], &warmup));
    TRY(counters(stages, cards, &before));
    uint64_t start = now_ns();
    for (unsigned i = 0; i < inputs; i++)
        TRY(qwen_forward(stages, cards, i, prompt[i],
                    (prompt != standard || i + 1 == inputs) ? ids : NULL));
    uint64_t first = now_ns();
    unsigned n = 1;
    while (n < limit && ids[n - 1] != 151645 && ids[n - 1] != 151643) {
        TRY(qwen_forward(stages, cards, inputs + n - 1, ids[n - 1], &ids[n]));
        n++;
    }
    uint64_t end = now_ns();
    TRY(counters(stages, cards, &after));
    uint64_t ops = (inputs + n - 1) * MAX_OPS - (prompt == standard ? 2 * (inputs - 1) : 0);
    printf("QWEN_PERF profile=%s submit=%s fast=%llu doorbells=%llu exec_ns=%llu\n",
           profile, unbatched ? "single" : "batch",
           (unsigned long long)(after.fast - before.fast),
           (unsigned long long)(after.doorbells - before.doorbells),
           (unsigned long long)(after.exec_ns - before.exec_ns));
    if (after.fast - before.fast != ops || n < 2 || first <= start || end <= first)
        return -ERANGE;
    printf("QWEN cards=%u input=%u generated=%u prefill_ns=%llu decode_ns=%llu\n",
           cards, inputs, n, (unsigned long long)(first - start), (unsigned long long)(end - first));
    printf("QWEN_IDS");
    for (unsigned i = 0; i < n; i++)
        printf(" %u", ids[i]);
    puts("");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 4 || (strcmp(argv[1], "1") && strcmp(argv[1], "6")) ||
        (argc == 4 && strcmp(argv[3], "single") && strcmp(argv[3], "batch")))
        return 2;
    unbatched = argc == 4 && !strcmp(argv[3], "single");
    unsigned cards = atoi(argv[1]);
    struct stage stages[6] = {0};
    int ret = bench(stages, cards, argc >= 3 ? argv[2] : "standard");
    qwen_close(stages, cards);
    if (ret)
        fprintf(stderr, "Qwen failed: %s\n", strerror(-ret));
    return !!ret;
}

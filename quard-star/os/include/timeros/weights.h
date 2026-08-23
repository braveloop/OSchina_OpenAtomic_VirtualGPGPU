#ifndef TOS_WEIGHTS_H
#define TOS_WEIGHTS_H

#include <timeros/types.h>

#define WEIGHTS_EXPECTED_BASE 0x10000000ULL
#define WEIGHTS_EXPECTED_SIZE 2520669696ULL
#define SINCOS_EXPECTED_BASE  0x0f000000ULL
#define SINCOS_EXPECTED_SIZE  524288ULL
#define WEIGHTS_EMBEDDING_SIZE 544538624ULL
#define WEIGHTS_LAYER_SIZE 59649536ULL
#define WEIGHTS_FINAL_NORM_OFFSET 1976127488ULL
#define WEIGHTS_LM_HEAD_OFFSET 1976131072ULL

int weights_init(void);
u64 weights_base(void);
u64 sincos_base(void);
u64 weights_reserved_end(void);
void test_preloaded_resources(void);

#endif

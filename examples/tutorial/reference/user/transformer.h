#ifndef RVOS_TUTORIAL_TRANSFORMER_H
#define RVOS_TUTORIAL_TRANSFORMER_H

#include "runtime.h"

#define TU_TRANSFORMER_HIDDEN 8U
#define TU_TRANSFORMER_Q_HEADS 2U
#define TU_TRANSFORMER_KV_HEADS 1U
#define TU_TRANSFORMER_HEAD_DIM 4U
#define TU_TRANSFORMER_FFN 12U
#define TU_TRANSFORMER_VOCAB 8U
#define TU_TRANSFORMER_MAX_SEQ 8U
#define TU_TRANSFORMER_ARENA 65536U
#define TU_TRANSFORMER_VA 0x40000U

enum TuTransformerOp {
    TU_TRANSFORMER_GEMV,
    TU_TRANSFORMER_RMSNORM,
    TU_TRANSFORMER_APPEND,
    TU_TRANSFORMER_QK,
    TU_TRANSFORMER_SOFTMAX,
    TU_TRANSFORMER_PV,
    TU_TRANSFORMER_SWIGLU,
    TU_TRANSFORMER_RESIDUAL,
    TU_TRANSFORMER_ROPE,
    TU_TRANSFORMER_EMBED,
    TU_TRANSFORMER_ARGMAX
};

typedef struct TuTransformer {
    TuU64 context;
    TuU64 resource_epoch;
    TuU64 bo;
    TuU64 module;
    TuU64 function;
    TuU32 card;
    TuU32 position;
    TuU32 failed;
    TuU32 reserved;
    TuU32 mapped;
} TuTransformer;

TuS64 tu_transformer_open(TuTransformer *session, TuU32 card,
                          const unsigned char *image, TuU32 image_bytes);
TuS64 tu_transformer_copy(TuTransformer *session, TuU32 offset,
                          void *host, TuU32 bytes, TuU32 direction);
TuS64 tu_transformer_launch(TuTransformer *session, TuU32 operation,
                            const TuU32 *arguments, TuU32 words,
                            TuU32 grid, TuU32 block, TuU32 shared);
TuS64 tu_transformer_step(TuTransformer *session, TuU32 position);
TuS64 tu_transformer_layer(TuTransformer *session, TuU32 layer,
                           TuU32 position);
TuS64 tu_transformer_embed(TuTransformer *session, TuU32 token);
TuS64 tu_transformer_head(TuTransformer *session);
TuS64 tu_transformer_close(TuTransformer *session);

#endif

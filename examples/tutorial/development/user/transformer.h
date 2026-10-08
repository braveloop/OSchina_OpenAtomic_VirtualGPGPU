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
    TU_TRANSFORMER_GEMV, TU_TRANSFORMER_RMSNORM,
    TU_TRANSFORMER_APPEND, TU_TRANSFORMER_QK,
    TU_TRANSFORMER_SOFTMAX, TU_TRANSFORMER_PV,
    TU_TRANSFORMER_SWIGLU, TU_TRANSFORMER_RESIDUAL,
    TU_TRANSFORMER_ROPE, TU_TRANSFORMER_EMBED,
    TU_TRANSFORMER_ARGMAX
};
typedef struct TuTransformer {
    TuU64 context, resource_epoch, bo, module, function;
    TuU32 card, position, failed, reserved, mapped;
} TuTransformer;
TuS64 tu_transformer_open(TuTransformer *, TuU32,
                          const unsigned char *, TuU32);
TuS64 tu_transformer_copy(TuTransformer *, TuU32, void *, TuU32, TuU32);
TuS64 tu_transformer_launch(TuTransformer *, TuU32, const TuU32 *,
                            TuU32, TuU32, TuU32, TuU32);
TuS64 tu_transformer_step(TuTransformer *, TuU32);
TuS64 tu_transformer_layer(TuTransformer *, TuU32, TuU32);
TuS64 tu_transformer_embed(TuTransformer *, TuU32);
TuS64 tu_transformer_head(TuTransformer *);
TuS64 tu_transformer_close(TuTransformer *);
#endif

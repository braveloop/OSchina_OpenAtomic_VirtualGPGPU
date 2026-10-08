#ifndef RVOS_TUTORIAL_OPERATORS_H
#define RVOS_TUTORIAL_OPERATORS_H

#include "runtime.h"

typedef struct TuOperatorSpan {
    TuU32 address;
    TuU32 bytes;
} TuOperatorSpan;

typedef struct TuGemvShape {
    TuU32 k;
    TuU32 n;
    TuU32 with_bias;
    TuOperatorSpan weight;
    TuOperatorSpan input;
    TuOperatorSpan bias;
    TuOperatorSpan output;
} TuGemvShape;

TuS64 tu_operator_gemv_validate(const TuGemvShape *shape);

#endif

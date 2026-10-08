#include "operators.h"

static int span_valid(TuOperatorSpan span, TuU32 needed)
{
    return span.address && !(span.address & 3U) &&
           span.bytes >= needed && needed &&
           (TuU64)span.address + span.bytes <= 0x100000000ULL;
}

static int disjoint(TuOperatorSpan first, TuOperatorSpan second)
{
    return (TuU64)first.address + first.bytes <= second.address ||
           (TuU64)second.address + second.bytes <= first.address;
}

TuS64 tu_operator_gemv_validate(const TuGemvShape *shape)
{
    TuU32 weights, vector, result;

    if (!shape || !shape->k || shape->k > 1024U ||
        !shape->n || shape->n > 128U || shape->with_bias > 1U ||
        shape->k * shape->n > 16384U)
        return TU_UAPI_INVALID;
    weights = shape->k * shape->n * 4U;
    vector = shape->k * 4U;
    result = shape->n * 4U;
    if (!span_valid(shape->weight, weights) ||
        !span_valid(shape->input, vector) ||
        !span_valid(shape->output, result) ||
        (shape->with_bias && !span_valid(shape->bias, result)) ||
        !disjoint(shape->weight, shape->input) ||
        !disjoint(shape->weight, shape->output) ||
        !disjoint(shape->input, shape->output))
        return TU_UAPI_INVALID;
    if (shape->with_bias &&
        (!disjoint(shape->weight, shape->bias) ||
         !disjoint(shape->input, shape->bias) ||
         !disjoint(shape->bias, shape->output)))
        return TU_UAPI_INVALID;
    return TU_UAPI_OK;
}

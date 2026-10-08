#include "transformer.h"
#include "transformer_layout.h"
#include "transformer_oracle_generated.h"

#define POISON 0xdeadbeefU

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static TuTransformer session;
static TuU32 arena_seed[TU_TRANSFORMER_ARENA / 4U];
static TuU32 readback[40];

static int near_fp(TuU32 actual, TuU32 expected)
{
    TuU32 a, b;
    if ((actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    a = actual & 0x80000000U ? ~actual : actual ^ 0x80000000U;
    b = expected & 0x80000000U ? ~expected : expected ^ 0x80000000U;
    return a >= b ? a - b <= 8192U : b - a <= 8192U;
}

static int compare(TuU32 offset, const unsigned int *expected,
                   TuU32 words)
{
    if (words > 40U ||
        tu_transformer_copy(&session, offset, readback, words * 4U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < words; ++i)
        if (!near_fp(readback[i], expected[i]))
            return -1;
    return 0;
}

static int check_scores(TuU32 position)
{
    for (TuU32 head = 0; head < 2U; ++head) {
        if (tu_transformer_copy(&session, TU_T_SCORES + head * 32U,
                                readback, 32U, TU_BO_COPY_D2H) != TU_UAPI_OK)
            return -1;
        for (TuU32 p = 0; p < 8U; ++p)
            if (p <= position ?
                !near_fp(readback[p], tu_t_expected_scores[position][head * 8U + p]) :
                readback[p] != POISON)
                return -1;
        if (tu_transformer_copy(&session, TU_T_PROBS + head * 32U,
                                readback, 32U, TU_BO_COPY_D2H) != TU_UAPI_OK)
            return -1;
        for (TuU32 p = 0; p < 8U; ++p)
            if (p <= position ?
                !near_fp(readback[p], tu_t_expected_probs[position][head * 8U + p]) :
                readback[p] != POISON)
                return -1;
    }
    return 0;
}

static int check_cache(TuU32 position)
{
    if (tu_transformer_copy(&session, TU_T_KCACHE, readback,
                            8U * 4U * 4U, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 p = 0; p < 8U; ++p)
        for (TuU32 j = 0; j < 4U; ++j)
            if (p <= position ?
                !near_fp(readback[p * 4U + j], tu_t_expected_kr[p][j]) :
                readback[p * 4U + j] != POISON)
                return -1;
    if (tu_transformer_copy(&session, TU_T_VCACHE, readback,
                            8U * 4U * 4U, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 p = 0; p < 8U; ++p)
        for (TuU32 j = 0; j < 4U; ++j)
            if (p <= position ?
                !near_fp(readback[p * 4U + j], tu_t_expected_v[p][j]) :
                readback[p * 4U + j] != POISON)
                return -1;
    return 0;
}

static int check_layer(TuU32 position)
{
#define CHECK(name, offset, words) \
    if (compare(offset, tu_t_expected_##name[position], words)) return -1
    CHECK(n1, TU_T_N1, 8U);
    CHECK(q, TU_T_Q, 8U);
    CHECK(k, TU_T_K, 4U);
    CHECK(v, TU_T_V, 4U);
    CHECK(qr, TU_T_QR, 8U);
    CHECK(kr, TU_T_KR, 4U);
    CHECK(attention, TU_T_ATTENTION, 8U);
    CHECK(o, TU_T_O, 8U);
    CHECK(resid1, TU_T_RESID1, 8U);
    CHECK(n2, TU_T_N2, 8U);
    CHECK(gate, TU_T_GATE, 12U);
    CHECK(up, TU_T_UP, 12U);
    CHECK(swiglu, TU_T_SWIGLU, 12U);
    CHECK(down, TU_T_DOWN, 8U);
    CHECK(final, TU_T_FINAL, 8U);
#undef CHECK
    if (check_scores(position) || check_cache(position) ||
        tu_transformer_copy(&session, TU_T_FINAL + 32U,
                            readback, 16U, TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < 4U; ++i)
        if (readback[i] != POISON)
            return -1;
    return 0;
}

static int one_card(TuU32 card)
{
    TuU32 bytes = (TuU32)(tu_user_gpu_transformer_bundle_end -
                           tu_user_gpu_transformer_bundle_start);
    int result = 10;
    {
        TuS64 opened = tu_transformer_open(&session, card,
                            tu_user_gpu_transformer_bundle_start, bytes);
        if (opened != TU_UAPI_OK)
            return result + (int)session.position * 10 - (int)opened;
    }
    result = 20;
    for (TuU32 i = 0; i < TU_TRANSFORMER_ARENA / 4U; ++i)
        arena_seed[i] = POISON;
    if (tu_transformer_copy(&session, 0U, arena_seed,
                            TU_TRANSFORMER_ARENA,
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_LAYER_BASE,
                            (void *)tu_t_weights[0],
                            sizeof(tu_t_weights[0]),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_GAMMA1,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_GAMMA2,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_ROPE,
                            (void *)tu_t_rope, sizeof(tu_t_rope),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        goto done;
    for (TuU32 p = 0; p < 2U; ++p) {
        result = 30 + (int)p * 10;
        if (tu_transformer_copy(&session, TU_T_X,
                                (void *)tu_t_embedding[0], 32U,
                                TU_BO_COPY_H2D) != TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U, p) != TU_UAPI_OK)
            goto done;
        result += 1;
        if (check_layer(p))
            goto done;
        result += 1;
        if (tu_transformer_step(&session, p) != TU_UAPI_OK)
            goto done;
    }
    result = 60;
    if (tu_transformer_step(&session, 4U) != TU_UAPI_INVALID ||
        tu_transformer_layer(&session, 0U, 2U) != TU_UAPI_INVALID)
        goto done;
    result = 0;
done:
    if (tu_transformer_close(&session) != TU_UAPI_OK)
        result = 70;
    if (!result) {
        if (tu_transformer_open(&session, card,
                                tu_user_gpu_transformer_bundle_start,
                                bytes) != TU_UAPI_OK ||
            session.position != 0U || session.failed ||
            tu_transformer_close(&session) != TU_UAPI_OK)
            result = 80;
    }
    return result;
}

int main(int slot)
{
    TuU32 count = 0;
    TuDeviceQuery request = {0};
    (void)slot;
    request.header.version = TU_UAPI_VERSION;
    request.header.size = sizeof(request);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &request,
                       sizeof(request)) != TU_UAPI_OK)
        return 1;
    count = request.count;
    if (!count || count > 6U || tu_user_yield() != TU_UAPI_OK)
        return 2;
    for (TuU32 card = 0; card < count; ++card)
        {
            int status = one_card(card);
            if (status)
                return status;
        }
    return 0;
}

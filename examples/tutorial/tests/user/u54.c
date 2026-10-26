#include "transformer.h"
#include "transformer_layout.h"
#include "transformer_oracle_generated.h"

#define POISON 0xdeadbeefU
#define EOS 7U

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static TuTransformer session;
static TuU32 arena_seed[TU_TRANSFORMER_ARENA / 4U];
static TuU32 output[8];

static int near_fp(TuU32 actual, TuU32 expected)
{
    TuU32 a, b;
    if ((actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    a = actual & 0x80000000U ? ~actual : actual ^ 0x80000000U;
    b = expected & 0x80000000U ? ~expected : expected ^ 0x80000000U;
    return a >= b ? a - b <= 8192U : b - a <= 8192U;
}

static int seed(TuU32 card)
{
    TuU32 bytes = (TuU32)(tu_user_gpu_transformer_bundle_end -
                           tu_user_gpu_transformer_bundle_start);
    if (tu_transformer_open(&session, card,
                            tu_user_gpu_transformer_bundle_start,
                            bytes) != TU_UAPI_OK)
        return -1;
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
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_EMBED,
                            (void *)tu_t_embedding, sizeof(tu_t_embedding),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_HEAD,
                            (void *)tu_t_head, sizeof(tu_t_head),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    return 0;
}

static int check_vector(TuU32 offset, const unsigned int *expected)
{
    if (tu_transformer_copy(&session, offset, output, 32U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < 8U; ++i)
        if (!near_fp(output[i], expected[i]))
            return -1;
    return 0;
}

static int run_prompt(TuU32 card, TuU32 prompt, TuU32 budget)
{
    TuU32 generated = 0, token = POISON;
    int result = -1;
    if (seed(card))
        goto done;
    for (TuU32 p = 0; p < 2U; ++p)
        if (tu_transformer_embed(&session, tu_t_prompts[prompt][p]) !=
                TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U, p) != TU_UAPI_OK ||
            tu_transformer_step(&session, p) != TU_UAPI_OK)
            goto done;
    while (generated < budget) {
        if (tu_transformer_head(&session) != TU_UAPI_OK ||
            check_vector(TU_T_FINALNORM,
                         tu_t_generated_hidden[prompt][generated]) ||
            check_vector(TU_T_LOGITS,
                         tu_t_generated_logits[prompt][generated]) ||
            tu_transformer_copy(&session, TU_T_TOKEN, &token, 4U,
                                TU_BO_COPY_D2H) != TU_UAPI_OK ||
            token != tu_t_generated[prompt][generated])
            goto done;
        ++generated;
        if (token == EOS)
            break;
        if (generated == budget || session.position == TU_TRANSFORMER_MAX_SEQ)
            break;
        if (tu_transformer_embed(&session, token) != TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U,
                                 session.position) != TU_UAPI_OK ||
            tu_transformer_step(&session, session.position) != TU_UAPI_OK)
            goto done;
    }
    if (generated != budget ||
        token != (budget == 2U ? EOS : tu_t_generated[prompt][0]) ||
        session.position != (budget == 2U ? 3U : 2U))
        goto done;
    /* EOS is selected from GPU logits; it is not embedded or appended. */
    if (budget == 2U &&
        tu_transformer_copy(&session, TU_T_KCACHE + 3U * 16U,
                            output, 16U, TU_BO_COPY_D2H) != TU_UAPI_OK)
        goto done;
    if (budget == 2U)
        for (TuU32 i = 0; i < 4U; ++i)
            if (output[i] != POISON)
                goto done;
    result = 0;
done:
    if (session.context && tu_transformer_close(&session) != TU_UAPI_OK)
        result = -1;
    return result;
}

static int invalid_and_capacity(TuU32 card)
{
    static TuU32 tied[8] = {0x3f800000U, 0x3f800000U,
                            0x3f800000U, 0x3f800000U,
                            0x3f800000U, 0x3f800000U,
                            0x3f800000U, 0x3f800000U};
    TuU32 argmax[3] = {TU_T_VA(TU_T_LOGITS), TU_T_VA(TU_T_TOKEN), 8U};
    TuU32 tied_token = POISON;
    int result = -1;
    if (seed(card))
        goto done;
    if (tu_transformer_copy(&session, TU_T_LOGITS, tied, sizeof(tied),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_launch(&session, TU_TRANSFORMER_ARGMAX,
                              argmax, 3U, 1U, 32U, 0U) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_TOKEN, &tied_token, 4U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK || tied_token)
        goto done;
    if (tu_transformer_embed(&session, 8U) != TU_UAPI_INVALID ||
        tu_transformer_embed(&session, 0U) != TU_UAPI_INVALID)
        goto done;
    if (tu_transformer_close(&session) != TU_UAPI_OK || seed(card))
        goto done;
    for (TuU32 p = 0; p < 8U; ++p)
        if (tu_transformer_embed(&session, 6U) != TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U, p) != TU_UAPI_OK ||
            tu_transformer_step(&session, p) != TU_UAPI_OK)
            goto done;
    if (session.position != 8U ||
        tu_transformer_embed(&session, 6U) != TU_UAPI_INVALID ||
        tu_transformer_head(&session) != TU_UAPI_INVALID)
        goto done;
    result = 0;
done:
    if (session.context && tu_transformer_close(&session) != TU_UAPI_OK)
        result = -1;
    return result;
}

int main(int slot)
{
    TuDeviceQuery query = {0};
    (void)slot;
    query.header.version = TU_UAPI_VERSION;
    query.header.size = sizeof(query);
    if (tu_gpu_request(TU_UAPI_DEVICE_QUERY, &query,
                       sizeof(query)) != TU_UAPI_OK ||
        !query.count || query.count > 6U ||
        tu_user_yield() != TU_UAPI_OK)
        return 1;
    for (TuU32 card = 0; card < query.count; ++card)
        if (run_prompt(card, 0U, 2U) ||
            run_prompt(card, 1U, 2U) ||
            (card == 0U &&
             (run_prompt(card, 0U, 1U) || invalid_and_capacity(card))))
            return 2;
    return 0;
}

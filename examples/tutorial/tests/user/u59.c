#include "transformer.h"
#include "transformer_layout.h"
#include "transformer_oracle_generated.h"

#define U59_POISON 0xdeadbeefU

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static TuTransformer session;
static TuU32 arena[TU_TRANSFORMER_ARENA / 4U];
static TuU32 logits[8];

static int close_session(void)
{
    return !session.context || tu_transformer_close(&session) == TU_UAPI_OK;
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
        arena[i] = U59_POISON;
    if (tu_transformer_copy(&session, 0U, arena, TU_TRANSFORMER_ARENA,
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(&session, TU_T_LAYER_BASE,
                            (void *)tu_t_weights[0],
                            sizeof(tu_t_weights[0]), TU_BO_COPY_H2D) !=
                            TU_UAPI_OK ||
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

static int near_fp(TuU32 actual, TuU32 expected)
{
    TuU32 a, b;
    if ((actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    a = actual & 0x80000000U ? ~actual : actual ^ 0x80000000U;
    b = expected & 0x80000000U ? ~expected : expected ^ 0x80000000U;
    return a >= b ? a - b <= 8192U : b - a <= 8192U;
}

static int run_input(TuU32 card, TuU32 input)
{
    TuU32 token = U59_POISON;
    int result = -1;

    if (seed(card))
        goto done;
    for (TuU32 position = 0; position < 2U; ++position)
        if (tu_transformer_embed(&session,
                                  tu_t_prompts[input][position]) !=
                                  TU_UAPI_OK ||
            tu_transformer_layer(&session, 0U, position) != TU_UAPI_OK ||
            tu_transformer_step(&session, position) != TU_UAPI_OK)
            goto done;
    for (TuU32 generated = 0; generated < 2U; ++generated) {
        if (tu_transformer_head(&session) != TU_UAPI_OK ||
            tu_transformer_copy(&session, TU_T_LOGITS, logits, 32U,
                                TU_BO_COPY_D2H) != TU_UAPI_OK ||
            tu_transformer_copy(&session, TU_T_TOKEN, &token, 4U,
                                TU_BO_COPY_D2H) != TU_UAPI_OK ||
            token != tu_t_generated[input][generated])
            goto done;
        for (TuU32 index = 0; index < 8U; ++index)
            if (!near_fp(logits[index],
                         tu_t_generated_logits[input][generated][index]))
                goto done;
        if (generated == 0U &&
            (tu_transformer_embed(&session, token) != TU_UAPI_OK ||
             tu_transformer_layer(&session, 0U, session.position) !=
                 TU_UAPI_OK ||
             tu_transformer_step(&session, session.position) != TU_UAPI_OK))
            goto done;
    }
    if (token != 7U || session.position != 3U)
        goto done;
    result = 0;
done:
    if (!close_session())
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
        (query.count != 1U && query.count != 6U) ||
        tu_user_yield() != TU_UAPI_OK)
        return 1;
    for (TuU32 card = 0; card < query.count; ++card)
        if (run_input(card, 0U) || run_input(card, 1U) ||
            run_input(card, 0U))
            return 2;
    return 0;
}

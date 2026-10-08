#include "transformer.h"
#include "transformer_layout.h"
#include "transformer_oracle_generated.h"
#include "transport.h"

#define POISON 0xdeadbeefU

extern const unsigned char tu_user_gpu_transformer_bundle_start[];
extern const unsigned char tu_user_gpu_transformer_bundle_end[];

static TuTransformer sessions[6];
static TuTransport transport;
_Alignas(4096) static unsigned char stage_page[TU_TRANSPORT_PAGE];
static TuU32 arena_seed[TU_TRANSFORMER_ARENA / 4U];
static TuU32 hidden[8], logits[8], token;
static TuU32 reference_hidden[2][8], reference_logits[2][8];
static TuU32 reference_token[2];

static int near_fp(TuU32 actual, TuU32 expected)
{
    TuU32 a, b;
    if ((actual & 0x7f800000U) == 0x7f800000U)
        return 0;
    a = actual & 0x80000000U ? ~actual : actual ^ 0x80000000U;
    b = expected & 0x80000000U ? ~expected : expected ^ 0x80000000U;
    return a >= b ? a - b <= 8192U : b - a <= 8192U;
}

static int equal8(const TuU32 *actual, const unsigned int *expected)
{
    for (TuU32 i = 0; i < 8U; ++i)
        if (!near_fp(actual[i], expected[i]))
            return -1;
    return 0;
}

static int seed(TuTransformer *session, TuU32 card, int distributed)
{
    TuU32 bytes = (TuU32)(tu_user_gpu_transformer_bundle_end -
                           tu_user_gpu_transformer_bundle_start);
    if (tu_transformer_open(session, card,
                            tu_user_gpu_transformer_bundle_start,
                            bytes) != TU_UAPI_OK)
        return -1;
    for (TuU32 i = 0; i < TU_TRANSFORMER_ARENA / 4U; ++i)
        arena_seed[i] = POISON;
    if (tu_transformer_copy(session, 0U, arena_seed,
                            TU_TRANSFORMER_ARENA,
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_GAMMA1,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_GAMMA2,
                            (void *)tu_t_gamma, sizeof(tu_t_gamma),
                            TU_BO_COPY_H2D) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_ROPE,
                            (void *)tu_t_rope, sizeof(tu_t_rope),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    if (!distributed) {
        for (TuU32 layer = 0; layer < 6U; ++layer)
            if (tu_transformer_copy(session, TU_T_LAYER(layer, 0U),
                                    (void *)tu_t_weights[layer],
                                    sizeof(tu_t_weights[layer]),
                                    TU_BO_COPY_H2D) != TU_UAPI_OK)
                return -1;
    } else if (tu_transformer_copy(session, TU_T_LAYER(card, 0U),
                                   (void *)tu_t_weights[card],
                                   sizeof(tu_t_weights[card]),
                                   TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    if ((!distributed || card == 0U) &&
        tu_transformer_copy(session, TU_T_EMBED,
                            (void *)tu_t_embedding, sizeof(tu_t_embedding),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    if ((!distributed || card == 5U) &&
        tu_transformer_copy(session, TU_T_HEAD,
                            (void *)tu_t_six_head, sizeof(tu_t_six_head),
                            TU_BO_COPY_H2D) != TU_UAPI_OK)
        return -1;
    return 0;
}

static int read_hidden(TuTransformer *session, TuU32 position,
                       TuU32 layer)
{
    if (tu_transformer_copy(session, TU_T_FINAL, hidden, 32U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK ||
        equal8(hidden, tu_t_six_layers[position][layer]))
        return -1;
    return 0;
}

static int read_head(TuTransformer *session, TuU32 index, int six)
{
    if (tu_transformer_head(session) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_LOGITS, logits, 32U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK ||
        tu_transformer_copy(session, TU_T_TOKEN, &token, 4U,
                            TU_BO_COPY_D2H) != TU_UAPI_OK ||
        equal8(logits, tu_t_six_logits[index]) ||
        token != tu_t_six_tokens[index])
        return -1;
    if (six) {
        if (token != reference_token[index] ||
            equal8(logits, reference_logits[index]) ||
            equal8(hidden, reference_hidden[index]))
            return -1;
    } else {
        reference_token[index] = token;
        for (TuU32 i = 0; i < 8U; ++i) {
            reference_hidden[index][i] = hidden[i];
            reference_logits[index][i] = logits[i];
        }
    }
    return 0;
}

static int single_card_reference(void)
{
    TuTransformer *session = &sessions[0];
    int result = -1;
    if (seed(session, 0U, 0))
        goto done;
    for (TuU32 position = 0; position < 3U; ++position) {
        TuU32 input_token = position < 2U ? tu_t_prompts[0][position] :
                             reference_token[0];
        if (tu_transformer_embed(session, input_token) != TU_UAPI_OK)
            goto done;
        for (TuU32 layer = 0; layer < 6U; ++layer) {
            if (tu_transformer_layer(session, layer, position) != TU_UAPI_OK ||
                read_hidden(session, position, layer))
                goto done;
            if (layer != 5U &&
                tu_transformer_copy(session, TU_T_X, hidden, 32U,
                                    TU_BO_COPY_H2D) != TU_UAPI_OK)
                goto done;
        }
        if (tu_transformer_step(session, position) != TU_UAPI_OK ||
            (position >= 1U && read_head(session, position - 1U, 0)))
            goto done;
    }
    result = 0;
done:
    if (session->context && tu_transformer_close(session) != TU_UAPI_OK)
        result = -1;
    return result;
}

static int six_card_partition(void)
{
    TuU32 transferred = 0;
    int result = -1, window_ready = 0;
    for (TuU32 card = 0; card < 6U; ++card) {
        TuRuntimeBuffer buffer;
        if (seed(&sessions[card], card, 1))
            goto done;
        buffer.context = sessions[card].context;
        buffer.bo = sessions[card].bo;
        buffer.resource_epoch = sessions[card].resource_epoch;
        buffer.bytes = TU_TRANSFORMER_ARENA;
        if (tu_transport_endpoint_span(&transport, card, card, &buffer,
                                       TU_T_FINAL, TU_T_X) != TU_UAPI_OK)
            goto done;
    }
    if (tu_transport_window(&transport, 0U, stage_page) != TU_UAPI_OK)
        goto done;
    window_ready = 1;
    for (TuU32 position = 0; position < 3U; ++position) {
        TuU32 input_token = position < 2U ? tu_t_prompts[0][position] :
                             reference_token[0];
        if (tu_transformer_embed(&sessions[0], input_token) != TU_UAPI_OK)
            goto done;
        for (TuU32 layer = 0; layer < 6U; ++layer) {
            if (tu_transformer_layer(&sessions[layer], layer, position) !=
                    TU_UAPI_OK ||
                read_hidden(&sessions[layer], position, layer) ||
                tu_transformer_step(&sessions[layer], position) != TU_UAPI_OK)
                goto done;
            if (layer == 5U)
                continue;
            if (tu_transport_post(&transport, 0U, layer, layer + 1U,
                                  32U) != TU_UAPI_OK ||
                tu_transport_progress(&transport, 0U) != TU_UAPI_OK ||
                tu_transport_complete(&transport, 0U) != TU_UAPI_OK)
                goto done;
            ++transferred;
            if (equal8((const TuU32 *)stage_page,
                       tu_t_six_layers[position][layer]) ||
                tu_transformer_copy(&sessions[layer + 1U], TU_T_X,
                                    hidden, 32U,
                                    TU_BO_COPY_D2H) != TU_UAPI_OK ||
                equal8(hidden, tu_t_six_layers[position][layer]))
                goto done;
        }
        if (position >= 1U &&
            read_head(&sessions[5], position - 1U, 1))
            goto done;
    }
    if (transferred != 15U)
        goto done;
    result = 0;
done:
    if (window_ready) {
        if (transport.windows[0].state != 1U &&
            tu_transport_abort(&transport, 0U) != TU_UAPI_OK)
            result = -1;
        if (tu_transport_unregister(&transport, 0U) != TU_UAPI_OK)
            result = -1;
    }
    for (TuU32 card = 0; card < 6U; ++card)
        if (sessions[card].context &&
            tu_transformer_close(&sessions[card]) != TU_UAPI_OK)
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
    if (single_card_reference())
        return 2;
    if (query.count == 6U && six_card_partition())
        return 3;
    return 0;
}

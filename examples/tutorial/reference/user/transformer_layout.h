#ifndef RVOS_TUTORIAL_TRANSFORMER_LAYOUT_H
#define RVOS_TUTORIAL_TRANSFORMER_LAYOUT_H

/* Offsets in the single 64 KiB BO owned by a TuTransformer session. */
#define TU_T_EMBED 0x0000U
#define TU_T_X 0x0200U
#define TU_T_N1 0x0240U
#define TU_T_Q 0x0280U
#define TU_T_K 0x02c0U
#define TU_T_V 0x0300U
#define TU_T_QR 0x0340U
#define TU_T_KR 0x0380U
#define TU_T_KCACHE 0x8000U
#define TU_T_VCACHE 0x8080U
#define TU_T_SCORES 0x04c0U
#define TU_T_PROBS 0x0500U
#define TU_T_MIDDLE 0x0540U
#define TU_T_ATTENTION 0x0580U
#define TU_T_O 0x05c0U
#define TU_T_RESID1 0x0600U
#define TU_T_N2 0x0640U
#define TU_T_GATE 0x0680U
#define TU_T_UP 0x06c0U
#define TU_T_SWIGLU 0x0700U
#define TU_T_DOWN 0x0740U
#define TU_T_FINAL 0x0780U
#define TU_T_GAMMA1 0x07c0U
#define TU_T_GAMMA2 0x0800U
#define TU_T_ROPE 0x0840U
#define TU_T_FINALNORM 0x09c0U
#define TU_T_LOGITS 0x0a00U
#define TU_T_TOKEN 0x0a40U
#define TU_T_LAYER_BASE 0x1000U
#define TU_T_HEAD 0x7000U
#define TU_T_LAYER_STRIDE 0x1000U
#define TU_T_CACHE_STRIDE 0x0400U
#define TU_T_WQ 0x000U
#define TU_T_WK 0x100U
#define TU_T_WV 0x180U
#define TU_T_WO 0x200U
#define TU_T_WG 0x300U
#define TU_T_WU 0x480U
#define TU_T_WD 0x600U
#define TU_T_BQ 0x780U
#define TU_T_BK 0x7a0U
#define TU_T_BV 0x7b0U
#define TU_T_BG 0x7c0U
#define TU_T_BU 0x7f0U
#define TU_T_VA(offset) (TU_TRANSFORMER_VA + (offset))
#define TU_T_LAYER(layer, member) \
    (TU_T_LAYER_BASE + (layer) * TU_T_LAYER_STRIDE + (member))
#define TU_T_KV(layer, member) \
    ((member) + (layer) * TU_T_CACHE_STRIDE)

#endif

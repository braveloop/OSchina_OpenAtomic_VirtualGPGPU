#include "transformer.h"
/* U51–U54 exercise: implement a single-card bounded arena and one
 * opcode-dispatched Module, then add session and lifetime handling. */
TuS64 tu_transformer_open(TuTransformer *s, TuU32 c,
                          const unsigned char *i, TuU32 n)
{ (void)s; (void)c; (void)i; (void)n; return TU_UAPI_NOT_SUPPORTED; }
TuS64 tu_transformer_copy(TuTransformer *s, TuU32 o, void *h,
                          TuU32 n, TuU32 d)
{ (void)s; (void)o; (void)h; (void)n; (void)d;
  return TU_UAPI_NOT_SUPPORTED; }
TuS64 tu_transformer_launch(TuTransformer *s, TuU32 o, const TuU32 *a,
                            TuU32 n, TuU32 g, TuU32 b, TuU32 shared)
{ (void)s; (void)o; (void)a; (void)n; (void)g; (void)b; (void)shared;
  return TU_UAPI_NOT_SUPPORTED; }
TuS64 tu_transformer_step(TuTransformer *s, TuU32 p)
{ (void)s; (void)p; return TU_UAPI_NOT_SUPPORTED; }
TuS64 tu_transformer_layer(TuTransformer *s, TuU32 l, TuU32 p)
{ (void)s; (void)l; (void)p; return TU_UAPI_NOT_SUPPORTED; }
TuS64 tu_transformer_embed(TuTransformer *s, TuU32 t)
{ (void)s; (void)t; return TU_UAPI_NOT_SUPPORTED; }
TuS64 tu_transformer_head(TuTransformer *s)
{ (void)s; return TU_UAPI_NOT_SUPPORTED; }
TuS64 tu_transformer_close(TuTransformer *s)
{ (void)s; return TU_UAPI_NOT_SUPPORTED; }

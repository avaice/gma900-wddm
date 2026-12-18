/*
 * shader_internal.h - token decoder shared by the PS translator and the
 * VS interpreter. Not part of the UMD-facing API.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#ifndef GMA9_SHADER_INTERNAL_H
#define GMA9_SHADER_INTERNAL_H

#include <stddef.h>
#include "gma9_stdint.h"
#include "d3d9_tokens.h"

/* One decoded instruction (still in token form for its operands). */
typedef struct {
    uint32_t Opcode;        /* GMA9_SIO_* */
    uint32_t Control;       /* bits 23:16 of the instruction token */
    uint32_t Coissue;
    uint32_t Predicated;
    int      HasDst;
    uint32_t Dst;           /* destination parameter token */
    int      NumSrc;
    uint32_t Src[4];        /* source parameter tokens */
    uint32_t SrcRel[4];     /* relative-address token (version >= 2) */
    int      SrcHasRel[4];
    uint32_t Dcl;           /* DCL: info token */
    uint32_t Imm[4];        /* DEF/DEFI/DEFB raw values */
    uint32_t NumTokens;     /* tokens consumed, including the opcode token */
} GMA9_DEC_INSN;

/* Decode the instruction at t[0]. version is the shader version token.
 * Returns 1 on success, 0 at D3DSIO_END, -1 on error (message in err). */
int gma9_decode_insn(const uint32_t *t, size_t avail, uint32_t version,
                     GMA9_DEC_INSN *out, char *err, size_t errlen);

/* register type / number of a parameter token */
#define GMA9_REGTYPE(tok) ((((tok) & GMA9_SP_REGTYPE_MASK) >> GMA9_SP_REGTYPE_SHIFT) | \
                           (((tok) & GMA9_SP_REGTYPE_MASK2) >> GMA9_SP_REGTYPE_SHIFT2))
#define GMA9_REGNUM(tok)  ((tok) & GMA9_SP_REGNUM_MASK)
#define GMA9_WMASK(tok)   (((tok) & GMA9_SP_WRITEMASK_MASK) >> GMA9_SP_WRITEMASK_SHIFT)
#define GMA9_DSTMOD(tok)  (((tok) & GMA9_SP_DSTMOD_MASK) >> GMA9_SP_DSTMOD_SHIFT)
#define GMA9_DSTSHIFT(tok) (((tok) & GMA9_SP_DSTSHIFT_MASK) >> GMA9_SP_DSTSHIFT_SHIFT)
#define GMA9_SWZ(tok)     (((tok) & GMA9_SP_SWIZZLE_MASK) >> GMA9_SP_SWIZZLE_SHIFT)
#define GMA9_SRCMOD(tok)  (((tok) & GMA9_SP_SRCMOD_MASK) >> GMA9_SP_SRCMOD_SHIFT)
#define GMA9_SWZ_SEL(swz, c) (((swz) >> (2 * (c))) & 3)

void gma9_set_err(char *err, size_t errlen, const char *fmt, ...);

#endif /* GMA9_SHADER_INTERNAL_H */

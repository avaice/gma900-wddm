/*
 * vs_interp.c - CPU interpreter for D3D9 vertex shaders (vs_1_1, vs_2_0,
 * vs_2_x). The GMA 900 has no vertex shader hardware, so the UMD runs
 * vertex shaders on the CPU (like Intel's own XP/Vista drivers did) and
 * hands transformed vertices to the 3D pipe.
 *
 * gma9_parse_vs() decodes the token stream once into GMA9_VS_INSN records
 * (operands resolved to register files, jump targets precomputed);
 * gma9_run_vs() executes them for one vertex.
 *
 * Semantics follow the D3D9 assembly reference:
 *   rcp/rsq     1/x and 1/sqrt(|x|); exactly 1 for 1; x==0 gives FLT_MAX
 *               (the reference says +infinity; FLT_MAX avoids inf*0=NaN
 *               reaching the rasteriser - a deliberate deviation).
 *   log/logp    log2(|x|); x==0 gives -FLT_MAX.
 *   exp/expp    2^x. vs_1_1 expp/logp use the 4-component "partial" forms
 *               (exponent, fraction/mantissa, approximate result, 1).
 *   lit         power clamped to [-128, 128].
 *   mov a0      vs_1_1: floor;  mova (vs_2_x): round to nearest.
 *   sincos      dest.x = cos, dest.y = sin.
 *   reads of constants outside 0..255 return 0.
 *
 * Unwritten outputs (chosen defaults; the D3D9 docs do not define them and
 * this was NOT checked against the reference rasteriser):
 *   oPos (0,0,0,0)  oD0 (1,1,1,1)  oD1 (0,0,0,0)  oT# (0,0,0,1)
 *   oFog 1.0 (no fog)  oPts 0 (meaning: use D3DRS_POINTSIZE)
 *
 * Not supported (gma9_parse_vs fails): vs_3_0, predication (setp, breakp,
 * if/callnz with a predicate), texldl.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include "gma9_shader.h"
#include "shader_internal.h"

/* register files after decoding */
enum {
    VF_NONE = 0,
    VF_TEMP,        /* r#            */
    VF_INPUT,       /* v#            */
    VF_CONST,       /* c# (runtime)  */
    VF_IMM,         /* def'd c#: index into Defs */
    VF_ADDR,        /* a0            */
    VF_INT,         /* i# (runtime)  */
    VF_IMMI,        /* defi'd i#     */
    VF_BOOL,        /* b# (runtime)  */
    VF_IMMB,        /* defb'd b#     */
    VF_LOOP,        /* aL            */
    VF_OUT          /* output slot GMA9_VSOUT_*, idx = slot */
};

enum { REL_NONE = 0, REL_A0, REL_AL };

#define DEF_FLOAT 0
#define DEF_INT   1
#define DEF_BOOL  2

#define VS_MAX_TEMPS     32
#define VS_CALL_DEPTH    8
#define VS_LOOP_DEPTH    8
#define VS_MAX_EXECUTED  65536      /* runaway-loop guard per vertex */

typedef struct {
    uint8_t  File;
    uint8_t  Mod;       /* GMA9_SPSM_* */
    uint8_t  Rel;       /* REL_* */
    uint8_t  RelComp;   /* component of a0 used for addressing */
    uint16_t Idx;
    uint8_t  Swz[4];
} VS_SRC;

struct GMA9_VS_INSN {
    uint16_t Op;
    uint8_t  Cmp;       /* comparison for ifc/breakc */
    uint8_t  NumSrc;
    uint8_t  DFile;
    uint8_t  DMask;     /* 4-bit write mask */
    uint8_t  DSat;
    uint8_t  DIsA0;
    uint16_t DIdx;
    VS_SRC   S[4];
    int32_t  Target;    /* if: else/endif; else: endif; loop/rep: endloop;
                           endloop: loop; call: label; break: enclosing end */
};

/* ------------------------------------------------------------------ */
/* parsing                                                             */
/* ------------------------------------------------------------------ */

static int find_def(const GMA9_VS *vs, uint32_t type, uint32_t reg)
{
    int i, found = -1;
    for (i = 0; i < (int)vs->NumDefs; i++)
        if (vs->Defs[i].Type == type && vs->Defs[i].Reg == reg)
            found = i;      /* last definition wins */
    return found;
}

static int conv_src(GMA9_VS *vs, uint32_t tok, uint32_t reltok, int hasrel,
                    VS_SRC *s, char *err, size_t errlen)
{
    uint32_t type = GMA9_REGTYPE(tok), n = GMA9_REGNUM(tok), c;
    int d;

    memset(s, 0, sizeof(*s));
    for (c = 0; c < 4; c++)
        s->Swz[c] = (uint8_t)GMA9_SWZ_SEL(GMA9_SWZ(tok), c);
    s->Mod = (uint8_t)GMA9_SRCMOD(tok);
    s->Idx = (uint16_t)n;
    if (s->Mod != GMA9_SPSM_NONE && s->Mod != GMA9_SPSM_NEG &&
        s->Mod != GMA9_SPSM_ABS && s->Mod != GMA9_SPSM_ABSNEG) {
        gma9_set_err(err, errlen, "source modifier %u not valid in a vertex shader", (unsigned)s->Mod);
        return -1;
    }
    if (tok & GMA9_SP_RELATIVE) {
        if (hasrel) {
            uint32_t rt = GMA9_REGTYPE(reltok);
            s->Rel = (rt == GMA9_SPR_LOOP) ? REL_AL : REL_A0;
            s->RelComp = (uint8_t)GMA9_SWZ_SEL(GMA9_SWZ(reltok), 0);
        } else {
            s->Rel = REL_A0;      /* vs_1_1: always a0.x */
            s->RelComp = 0;
        }
    }

    switch (type) {
    case GMA9_SPR_TEMP:
        if (n >= VS_MAX_TEMPS) goto range;
        s->File = VF_TEMP;
        break;
    case GMA9_SPR_INPUT:
        if (n >= GMA9_VS_MAX_INPUTS) goto range;
        s->File = VF_INPUT;
        break;
    case GMA9_SPR_CONST:
        if (n >= 256 && !s->Rel) goto range;
        s->File = VF_CONST;
        if (!s->Rel && (d = find_def(vs, DEF_FLOAT, n)) >= 0) {
            s->File = VF_IMM;
            s->Idx = (uint16_t)d;
        }
        break;
    case GMA9_SPR_ADDR:
        s->File = VF_ADDR;
        break;
    case GMA9_SPR_CONSTINT:
        if (n >= 16) goto range;
        s->File = VF_INT;
        if ((d = find_def(vs, DEF_INT, n)) >= 0) { s->File = VF_IMMI; s->Idx = (uint16_t)d; }
        break;
    case GMA9_SPR_CONSTBOOL:
        if (n >= 16) goto range;
        s->File = VF_BOOL;
        if ((d = find_def(vs, DEF_BOOL, n)) >= 0) { s->File = VF_IMMB; s->Idx = (uint16_t)d; }
        break;
    case GMA9_SPR_LOOP:
        s->File = VF_LOOP;
        break;
    case GMA9_SPR_LABEL:
        s->File = VF_NONE;      /* Idx = label number */
        break;
    case GMA9_SPR_PREDICATE:
        gma9_set_err(err, errlen, "predicate registers are not supported");
        return -1;
    default:
        gma9_set_err(err, errlen, "source register type %u not valid in a vertex shader", (unsigned)type);
        return -1;
    }
    return 0;
range:
    gma9_set_err(err, errlen, "source register index %u out of range", (unsigned)n);
    return -1;
}

static int conv_dst(GMA9_VS *vs, uint32_t tok, GMA9_VS_INSN *in, char *err, size_t errlen)
{
    uint32_t type = GMA9_REGTYPE(tok), n = GMA9_REGNUM(tok), m = GMA9_WMASK(tok);
    uint32_t slot;

    in->DMask = (uint8_t)m;
    in->DSat = (GMA9_DSTMOD(tok) & GMA9_SPDM_SATURATE) ? 1 : 0;
    in->DIdx = (uint16_t)n;
    if (tok & GMA9_SP_RELATIVE) {
        gma9_set_err(err, errlen, "relative destination addressing is not supported");
        return -1;
    }
    switch (type) {
    case GMA9_SPR_TEMP:
        if (n >= VS_MAX_TEMPS) goto range;
        in->DFile = VF_TEMP;
        return 0;
    case GMA9_SPR_ADDR:
        in->DFile = VF_ADDR;
        in->DIsA0 = 1;
        return 0;
    case GMA9_SPR_RASTOUT:
        if (n == GMA9_SRO_POSITION) slot = GMA9_VSOUT_POS;
        else if (n == GMA9_SRO_FOG) slot = GMA9_VSOUT_FOG;
        else if (n == GMA9_SRO_POINT_SIZE) slot = GMA9_VSOUT_PSIZE;
        else goto range;
        break;
    case GMA9_SPR_ATTROUT:
        if (n > 1) goto range;
        slot = GMA9_VSOUT_D0 + n;
        break;
    case GMA9_SPR_TEXCRDOUT:
        if (n > 7) goto range;
        slot = GMA9_VSOUT_T0 + n;
        {
            uint8_t sz = (uint8_t)((m & 8) ? 4 : (m & 4) ? 3 : (m & 2) ? 2 : (m & 1) ? 1 : 0);
            if (vs->OutputTexSize[n] < sz)
                vs->OutputTexSize[n] = sz;
        }
        break;
    default:
        gma9_set_err(err, errlen, "destination register type %u not valid in a vertex shader", (unsigned)type);
        return -1;
    }
    in->DFile = VF_OUT;
    in->DIdx = (uint16_t)slot;
    vs->OutputMask |= 1u << slot;
    return 0;
range:
    gma9_set_err(err, errlen, "destination register index %u out of range", (unsigned)n);
    return -1;
}

static void note_input(GMA9_VS *vs, uint32_t reg, uint32_t usage, uint32_t index)
{
    uint32_t i;
    for (i = 0; i < vs->NumInputs; i++)
        if (vs->Inputs[i].Reg == reg)
            return;
    if (vs->NumInputs < GMA9_VS_MAX_INPUTS) {
        vs->Inputs[vs->NumInputs].Usage = (uint8_t)usage;
        vs->Inputs[vs->NumInputs].UsageIndex = (uint8_t)index;
        vs->Inputs[vs->NumInputs].Reg = (uint8_t)reg;
        vs->NumInputs++;
    }
}

static int is_supported_op(uint32_t op)
{
    switch (op) {
    case GMA9_SIO_NOP: case GMA9_SIO_MOV: case GMA9_SIO_ADD: case GMA9_SIO_SUB:
    case GMA9_SIO_MAD: case GMA9_SIO_MUL: case GMA9_SIO_RCP: case GMA9_SIO_RSQ:
    case GMA9_SIO_DP3: case GMA9_SIO_DP4: case GMA9_SIO_MIN: case GMA9_SIO_MAX:
    case GMA9_SIO_SLT: case GMA9_SIO_SGE: case GMA9_SIO_EXP: case GMA9_SIO_LOG:
    case GMA9_SIO_LIT: case GMA9_SIO_DST: case GMA9_SIO_LRP: case GMA9_SIO_FRC:
    case GMA9_SIO_M4x4: case GMA9_SIO_M4x3: case GMA9_SIO_M3x4: case GMA9_SIO_M3x3:
    case GMA9_SIO_M3x2: case GMA9_SIO_CALL: case GMA9_SIO_CALLNZ: case GMA9_SIO_LOOP:
    case GMA9_SIO_RET: case GMA9_SIO_ENDLOOP: case GMA9_SIO_LABEL: case GMA9_SIO_POW:
    case GMA9_SIO_CRS: case GMA9_SIO_SGN: case GMA9_SIO_ABS: case GMA9_SIO_NRM:
    case GMA9_SIO_SINCOS: case GMA9_SIO_REP: case GMA9_SIO_ENDREP: case GMA9_SIO_IF:
    case GMA9_SIO_IFC: case GMA9_SIO_ELSE: case GMA9_SIO_ENDIF: case GMA9_SIO_BREAK:
    case GMA9_SIO_BREAKC: case GMA9_SIO_MOVA: case GMA9_SIO_EXPP: case GMA9_SIO_LOGP:
        return 1;
    default:
        return 0;
    }
}

/* match if/else/endif, loop/endloop, rep/endrep, break -> loop end,
 * call -> label */
static int link_flow(GMA9_VS *vs, char *err, size_t errlen)
{
    int32_t stack[64];
    int sp = 0;
    uint32_t i, j;
    GMA9_VS_INSN *in = vs->Insns;

    for (i = 0; i < vs->NumInsns; i++) {
        switch (in[i].Op) {
        case GMA9_SIO_IF: case GMA9_SIO_IFC: case GMA9_SIO_LOOP: case GMA9_SIO_REP:
            if (sp >= 64) { gma9_set_err(err, errlen, "control flow nested too deep"); return -1; }
            stack[sp++] = (int32_t)i;
            break;
        case GMA9_SIO_ELSE:
            if (!sp || (in[stack[sp - 1]].Op != GMA9_SIO_IF && in[stack[sp - 1]].Op != GMA9_SIO_IFC))
                goto bad;
            in[stack[sp - 1]].Target = (int32_t)i;
            stack[sp - 1] = (int32_t)i;
            break;
        case GMA9_SIO_ENDIF:
            if (!sp) goto bad;
            j = (uint32_t)stack[--sp];
            if (in[j].Op != GMA9_SIO_IF && in[j].Op != GMA9_SIO_IFC && in[j].Op != GMA9_SIO_ELSE)
                goto bad;
            in[j].Target = (int32_t)i;
            break;
        case GMA9_SIO_ENDLOOP: case GMA9_SIO_ENDREP:
            if (!sp) goto bad;
            j = (uint32_t)stack[--sp];
            if (in[j].Op != (in[i].Op == GMA9_SIO_ENDLOOP ? GMA9_SIO_LOOP : GMA9_SIO_REP))
                goto bad;
            in[j].Target = (int32_t)i;
            in[i].Target = (int32_t)j;
            break;
        case GMA9_SIO_BREAK: case GMA9_SIO_BREAKC: {
            int k;
            in[i].Target = -1;
            for (k = sp - 1; k >= 0; k--)
                if (in[stack[k]].Op == GMA9_SIO_LOOP || in[stack[k]].Op == GMA9_SIO_REP)
                    break;
            if (k < 0) goto bad;
            in[i].Target = stack[k];    /* resolved to the end below */
            break;
        }
        default:
            break;
        }
    }
    if (sp) goto bad;
    for (i = 0; i < vs->NumInsns; i++) {
        if (in[i].Op == GMA9_SIO_BREAK || in[i].Op == GMA9_SIO_BREAKC)
            in[i].Target = in[in[i].Target].Target;     /* -> endloop/endrep */
        if (in[i].Op == GMA9_SIO_CALL || in[i].Op == GMA9_SIO_CALLNZ) {
            in[i].Target = -1;
            for (j = 0; j < vs->NumInsns; j++)
                if (in[j].Op == GMA9_SIO_LABEL && in[j].S[0].Idx == in[i].S[0].Idx)
                    in[i].Target = (int32_t)j;
            if (in[i].Target < 0) {
                gma9_set_err(err, errlen, "call to undefined label l%u", (unsigned)in[i].S[0].Idx);
                return -1;
            }
        }
    }
    return 0;
bad:
    gma9_set_err(err, errlen, "unbalanced control flow");
    return -1;
}

int gma9_parse_vs(const uint32_t *tokens, size_t max_tokens, GMA9_VS *out,
                  char *err, size_t errlen)
{
    GMA9_DEC_INSN d;
    size_t pos;
    int r, k, major, have_dcl = 0;
    uint32_t used_inputs = 0, i;
    GMA9_VS_INSN *insns = NULL;

    memset(out, 0, sizeof(*out));
    if (err && errlen) err[0] = 0;
    if (!tokens || max_tokens < 2) {
        gma9_set_err(err, errlen, "no shader code");
        return -1;
    }
    if (GMA9_VERSION_TYPE(tokens[0]) != 0xFFFE0000u) {
        gma9_set_err(err, errlen, "not a vertex shader");
        return -1;
    }
    major = (int)GMA9_VERSION_MAJOR(tokens[0]);
    if (!(major == 1 && GMA9_VERSION_MINOR(tokens[0]) == 1) &&
        !(major == 2 && (GMA9_VERSION_MINOR(tokens[0]) == 0 || GMA9_VERSION_MINOR(tokens[0]) == 1))) {
        gma9_set_err(err, errlen, "vertex shader version %u.%u not supported (1.1, 2.0, 2.x)",
                     (unsigned)major, (unsigned)GMA9_VERSION_MINOR(tokens[0]));
        return -1;
    }
    out->Version = tokens[0];

    insns = (GMA9_VS_INSN *)calloc(GMA9_VS_MAX_INSNS, sizeof(GMA9_VS_INSN));
    if (!insns) {
        gma9_set_err(err, errlen, "out of memory");
        return -1;
    }

    /* pass 1: def/defi/defb (so operands can be resolved in pass 2) */
    pos = 1;
    for (;;) {
        r = gma9_decode_insn(tokens + pos, max_tokens - pos, tokens[0], &d, err, errlen);
        if (r < 0) goto fail;
        if (r == 0) break;
        pos += d.NumTokens;
        if (d.Opcode == GMA9_SIO_DEF || d.Opcode == GMA9_SIO_DEFI || d.Opcode == GMA9_SIO_DEFB) {
            if (out->NumDefs >= GMA9_VS_MAX_DEFS) {
                gma9_set_err(err, errlen, "too many def instructions");
                goto fail;
            }
            out->Defs[out->NumDefs].Reg = (uint16_t)GMA9_REGNUM(d.Dst);
            if (d.Opcode == GMA9_SIO_DEF) {
                out->Defs[out->NumDefs].Type = DEF_FLOAT;
                memcpy(out->Defs[out->NumDefs].F, d.Imm, sizeof(float) * 4);
            } else if (d.Opcode == GMA9_SIO_DEFI) {
                out->Defs[out->NumDefs].Type = DEF_INT;
                for (k = 0; k < 4; k++)
                    out->Defs[out->NumDefs].I[k] = (int32_t)d.Imm[k];
            } else {
                out->Defs[out->NumDefs].Type = DEF_BOOL;
                out->Defs[out->NumDefs].I[0] = d.Imm[0] ? 1 : 0;
            }
            out->NumDefs++;
        }
    }

    /* pass 2: instructions */
    pos = 1;
    for (;;) {
        GMA9_VS_INSN *in;
        r = gma9_decode_insn(tokens + pos, max_tokens - pos, tokens[0], &d, err, errlen);
        if (r < 0) goto fail;
        if (r == 0) break;
        pos += d.NumTokens;

        if (d.Opcode == GMA9_SIO_COMMENT || d.Opcode == GMA9_SIO_NOP ||
            d.Opcode == GMA9_SIO_DEF || d.Opcode == GMA9_SIO_DEFI || d.Opcode == GMA9_SIO_DEFB)
            continue;
        if (d.Opcode == GMA9_SIO_DCL) {
            if (GMA9_REGTYPE(d.Dst) == GMA9_SPR_INPUT) {
                have_dcl = 1;
                note_input(out, GMA9_REGNUM(d.Dst), d.Dcl & GMA9_SP_DCL_USAGE_MASK,
                           (d.Dcl & GMA9_SP_DCL_USAGEINDEX_MASK) >> GMA9_SP_DCL_USAGEINDEX_SHIFT);
            }
            continue;
        }
        if (d.Predicated) {
            gma9_set_err(err, errlen, "predicated instructions are not supported");
            goto fail;
        }
        if (!is_supported_op(d.Opcode)) {
            gma9_set_err(err, errlen, "unsupported vertex shader opcode %u", (unsigned)d.Opcode);
            goto fail;
        }
        if (out->NumInsns >= GMA9_VS_MAX_INSNS) {
            gma9_set_err(err, errlen, "too many instructions");
            goto fail;
        }
        in = &insns[out->NumInsns];
        in->Op = (uint16_t)d.Opcode;
        in->Cmp = (uint8_t)((d.Control >> 0) & 7u);   /* Control = bits 23:16 >> 16 */
        in->NumSrc = (uint8_t)d.NumSrc;
        if (d.HasDst && conv_dst(out, d.Dst, in, err, errlen) < 0)
            goto fail;
        for (k = 0; k < d.NumSrc; k++) {
            if (conv_src(out, d.Src[k], d.SrcRel[k], d.SrcHasRel[k], &in->S[k], err, errlen) < 0)
                goto fail;
            if (in->S[k].File == VF_INPUT) {
                if (in->S[k].Rel) used_inputs |= 0xFFFFu;   /* conservatively all */
                else used_inputs |= 1u << in->S[k].Idx;
            }
        }
        /* matrix ops read src1 .. src1+rows-1 */
        if ((in->Op >= GMA9_SIO_M4x4 && in->Op <= GMA9_SIO_M3x2) && in->S[1].File == VF_IMM) {
            /* rows may not all be def'd: fall back to runtime constant lookup */
            in->S[1].File = VF_CONST;
            in->S[1].Idx = (uint16_t)GMA9_REGNUM(d.Src[1]);
        }
        if ((in->Op == GMA9_SIO_IF || in->Op == GMA9_SIO_CALLNZ) && in->NumSrc &&
            in->S[in->NumSrc - 1].File != VF_BOOL && in->S[in->NumSrc - 1].File != VF_IMMB) {
            gma9_set_err(err, errlen, "if/callnz on a non-bool operand is not supported");
            goto fail;
        }
        out->NumInsns++;
    }

    out->Insns = insns;
    if (link_flow(out, err, errlen) < 0)
        goto fail2;

    /* vs_1_1 without dcl: inputs by register number (Usage 0xFF) */
    if (!have_dcl) {
        for (i = 0; i < GMA9_VS_MAX_INPUTS; i++)
            if (used_inputs & (1u << i))
                note_input(out, i, 0xFF, i);
    }
    return 0;

fail:
    free(insns);
    out->Insns = NULL;
    out->NumInsns = 0;
    return -1;
fail2:
    gma9_free_vs(out);
    return -1;
}

void gma9_free_vs(GMA9_VS *vs)
{
    if (!vs)
        return;
    free(vs->Insns);
    vs->Insns = NULL;
    vs->NumInsns = 0;
}

/* ------------------------------------------------------------------ */
/* execution                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    const GMA9_VS        *vs;
    const GMA9_VS_CONSTS *c;
    const float         (*in)[4];
    float               (*out)[4];
    float                 r[VS_MAX_TEMPS][4];
    int32_t               a0[4];
    int32_t               aL;
} VM;

static const float g_zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

static const float *const_ptr(const VM *m, int32_t idx)
{
    const GMA9_VS *vs = m->vs;
    int i;
    if (idx < 0 || idx >= 256)
        return g_zero4;
    for (i = (int)vs->NumDefs - 1; i >= 0; i--)
        if (vs->Defs[i].Type == DEF_FLOAT && vs->Defs[i].Reg == (uint16_t)idx)
            return vs->Defs[i].F;
    if (!m->c || !m->c->F)
        return g_zero4;
    return m->c->F[idx];
}

static void fetch(const VM *m, const VS_SRC *s, int32_t delta, float v[4])
{
    float t[4];
    const float *p = g_zero4;
    int32_t idx = (int32_t)s->Idx + delta;
    int c;

    if (s->Rel == REL_A0) idx += m->a0[s->RelComp];
    else if (s->Rel == REL_AL) idx += m->aL;

    switch (s->File) {
    case VF_TEMP:   p = (idx >= 0 && idx < VS_MAX_TEMPS) ? m->r[idx] : g_zero4; break;
    case VF_INPUT:  p = (idx >= 0 && idx < GMA9_VS_MAX_INPUTS) ? m->in[idx] : g_zero4; break;
    case VF_CONST:  p = const_ptr(m, idx); break;
    case VF_IMM:    p = m->vs->Defs[s->Idx].F; break;
    case VF_ADDR:
        for (c = 0; c < 4; c++) t[c] = (float)m->a0[c];
        p = t;
        break;
    case VF_LOOP:
        for (c = 0; c < 4; c++) t[c] = (float)m->aL;
        p = t;
        break;
    default:
        break;
    }
    for (c = 0; c < 4; c++) {
        float x = p[s->Swz[c]];
        switch (s->Mod) {
        case GMA9_SPSM_NEG:    x = -x; break;
        case GMA9_SPSM_ABS:    x = (float)fabs(x); break;
        case GMA9_SPSM_ABSNEG: x = -(float)fabs(x); break;
        default: break;
        }
        v[c] = x;
    }
}

static void fetch_int(const VM *m, const VS_SRC *s, int32_t v[4])
{
    int c;
    if (s->File == VF_IMMI) {
        for (c = 0; c < 4; c++) v[c] = m->vs->Defs[s->Idx].I[c];
    } else if (m->c && m->c->I && s->Idx < 16) {
        for (c = 0; c < 4; c++) v[c] = m->c->I[s->Idx][c];
    } else {
        v[0] = v[1] = v[2] = v[3] = 0;
    }
}

static int fetch_bool(const VM *m, const VS_SRC *s)
{
    if (s->File == VF_IMMB)
        return m->vs->Defs[s->Idx].I[0] != 0;
    if (m->c && m->c->B && s->Idx < 16)
        return m->c->B[s->Idx] != 0;
    return 0;
}

static void store(VM *m, const GMA9_VS_INSN *in, const float v[4])
{
    float *d;
    int c;

    if (in->DFile == VF_ADDR) {
        for (c = 0; c < 4; c++) {
            if (!(in->DMask & (1 << c)))
                continue;
            if (in->Op == GMA9_SIO_MOVA)
                m->a0[c] = (int32_t)floor(v[c] + 0.5);   /* round to nearest */
            else
                m->a0[c] = (int32_t)floor(v[c]);         /* vs_1_1 mov a0 */
        }
        return;
    }
    if (in->DFile == VF_TEMP)
        d = m->r[in->DIdx];
    else if (in->DFile == VF_OUT)
        d = m->out[in->DIdx];
    else
        return;
    for (c = 0; c < 4; c++) {
        if (in->DMask & (1 << c)) {
            float x = v[c];
            if (in->DSat)
                x = x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
            d[c] = x;
        }
    }
}

static float f_rcp(float x)
{
    if (x == 1.0f) return 1.0f;
    if (x == 0.0f) return FLT_MAX;
    return 1.0f / x;
}

static float f_rsq(float x)
{
    x = (float)fabs(x);
    if (x == 1.0f) return 1.0f;
    if (x == 0.0f) return FLT_MAX;
    return (float)(1.0 / sqrt(x));
}

static float f_log2(float x)
{
    x = (float)fabs(x);
    if (x == 0.0f) return -FLT_MAX;
    return (float)(log(x) / 0.69314718055994530942);
}

static float f_exp2(float x)
{
    return (float)pow(2.0, x);
}

static float f_dp(const float *a, const float *b, int n)
{
    float s = 0.0f;
    int i;
    for (i = 0; i < n; i++)
        s += a[i] * b[i];
    return s;
}

static int compare(uint32_t cmp, float a, float b)
{
    switch (cmp) {
    case GMA9_SPC_GT: return a > b;
    case GMA9_SPC_EQ: return a == b;
    case GMA9_SPC_GE: return a >= b;
    case GMA9_SPC_LT: return a < b;
    case GMA9_SPC_NE: return a != b;
    case GMA9_SPC_LE: return a <= b;
    default:          return 0;
    }
}

static void set_defaults(float out[GMA9_VSOUT_COUNT][4])
{
    int i;
    memset(out, 0, sizeof(float) * 4 * GMA9_VSOUT_COUNT);
    for (i = 0; i < 4; i++)
        out[GMA9_VSOUT_D0][i] = 1.0f;
    out[GMA9_VSOUT_FOG][0] = 1.0f;
    for (i = 0; i < 8; i++)
        out[GMA9_VSOUT_T0 + i][3] = 1.0f;
}

typedef struct {
    int32_t end;        /* index of endloop/endrep */
    int32_t remaining;
    int32_t step;
    int32_t saved_aL;
    int     is_loop;
} LOOPFRAME;

void gma9_run_vs(const GMA9_VS *vs, const GMA9_VS_CONSTS *c,
                 const float in[GMA9_VS_MAX_INPUTS][4],
                 float out[GMA9_VSOUT_COUNT][4])
{
    VM m;
    LOOPFRAME loops[VS_LOOP_DEPTH];
    int32_t calls[VS_CALL_DEPTH];
    int nloops = 0, ncalls = 0;
    int32_t pc = 0;
    uint32_t executed = 0;
    int vs1 = GMA9_VERSION_MAJOR(vs->Version) == 1;

    set_defaults(out);
    memset(&m, 0, sizeof(m));
    m.vs = vs;
    m.c = c;
    m.in = in;
    m.out = out;

    while (pc >= 0 && (uint32_t)pc < vs->NumInsns && executed++ < VS_MAX_EXECUTED) {
        const GMA9_VS_INSN *ins = &vs->Insns[pc];
        float a[4], b[4], s2[4], r[4];
        int k;

        pc++;
        switch (ins->Op) {
        case GMA9_SIO_NOP:
            break;
        case GMA9_SIO_MOV: case GMA9_SIO_MOVA:
            fetch(&m, &ins->S[0], 0, a); store(&m, ins, a); break;
        case GMA9_SIO_ADD:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            for (k = 0; k < 4; k++) r[k] = a[k] + b[k];
            store(&m, ins, r); break;
        case GMA9_SIO_SUB:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            for (k = 0; k < 4; k++) r[k] = a[k] - b[k];
            store(&m, ins, r); break;
        case GMA9_SIO_MUL:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            for (k = 0; k < 4; k++) r[k] = a[k] * b[k];
            store(&m, ins, r); break;
        case GMA9_SIO_MAD:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b); fetch(&m, &ins->S[2], 0, s2);
            for (k = 0; k < 4; k++) r[k] = a[k] * b[k] + s2[k];
            store(&m, ins, r); break;
        case GMA9_SIO_LRP:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b); fetch(&m, &ins->S[2], 0, s2);
            for (k = 0; k < 4; k++) r[k] = a[k] * (b[k] - s2[k]) + s2[k];
            store(&m, ins, r); break;
        case GMA9_SIO_DP3: case GMA9_SIO_DP4:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            r[0] = f_dp(a, b, ins->Op == GMA9_SIO_DP3 ? 3 : 4);
            r[1] = r[2] = r[3] = r[0];
            store(&m, ins, r); break;
        case GMA9_SIO_MIN: case GMA9_SIO_MAX: case GMA9_SIO_SLT: case GMA9_SIO_SGE:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            for (k = 0; k < 4; k++) {
                switch (ins->Op) {
                case GMA9_SIO_MIN: r[k] = a[k] < b[k] ? a[k] : b[k]; break;
                case GMA9_SIO_MAX: r[k] = a[k] > b[k] ? a[k] : b[k]; break;
                case GMA9_SIO_SLT: r[k] = a[k] < b[k] ? 1.0f : 0.0f; break;
                default:           r[k] = a[k] >= b[k] ? 1.0f : 0.0f; break;
                }
            }
            store(&m, ins, r); break;
        case GMA9_SIO_RCP:
            fetch(&m, &ins->S[0], 0, a);
            r[0] = r[1] = r[2] = r[3] = f_rcp(a[3]);
            store(&m, ins, r); break;
        case GMA9_SIO_RSQ:
            fetch(&m, &ins->S[0], 0, a);
            r[0] = r[1] = r[2] = r[3] = f_rsq(a[3]);
            store(&m, ins, r); break;
        case GMA9_SIO_EXP:
            fetch(&m, &ins->S[0], 0, a);
            r[0] = r[1] = r[2] = r[3] = f_exp2(a[3]);
            store(&m, ins, r); break;
        case GMA9_SIO_LOG:
            fetch(&m, &ins->S[0], 0, a);
            r[0] = r[1] = r[2] = r[3] = f_log2(a[3]);
            store(&m, ins, r); break;
        case GMA9_SIO_EXPP:
            fetch(&m, &ins->S[0], 0, a);
            if (vs1) {
                float fl = (float)floor(a[3]);
                r[0] = f_exp2(fl);
                r[1] = a[3] - fl;
                r[2] = f_exp2(a[3]);
                r[3] = 1.0f;
            } else {
                r[0] = r[1] = r[2] = r[3] = f_exp2(a[3]);
            }
            store(&m, ins, r); break;
        case GMA9_SIO_LOGP:
            fetch(&m, &ins->S[0], 0, a);
            if (vs1) {
                float x = (float)fabs(a[3]);
                if (x == 0.0f) {
                    r[0] = -FLT_MAX; r[1] = 1.0f; r[2] = -FLT_MAX;
                } else {
                    int e;
                    double mant = frexp(x, &e);     /* x = mant * 2^e, mant in [0.5,1) */
                    r[0] = (float)(e - 1);
                    r[1] = (float)(mant * 2.0);
                    r[2] = f_log2(x);
                }
                r[3] = 1.0f;
            } else {
                r[0] = r[1] = r[2] = r[3] = f_log2(a[3]);
            }
            store(&m, ins, r); break;
        case GMA9_SIO_POW:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            r[0] = r[1] = r[2] = r[3] = (float)pow(fabs(a[3]), b[3]);
            store(&m, ins, r); break;
        case GMA9_SIO_FRC:
            fetch(&m, &ins->S[0], 0, a);
            for (k = 0; k < 4; k++) r[k] = a[k] - (float)floor(a[k]);
            store(&m, ins, r); break;
        case GMA9_SIO_ABS:
            fetch(&m, &ins->S[0], 0, a);
            for (k = 0; k < 4; k++) r[k] = (float)fabs(a[k]);
            store(&m, ins, r); break;
        case GMA9_SIO_SGN:
            fetch(&m, &ins->S[0], 0, a);
            for (k = 0; k < 4; k++) r[k] = a[k] > 0.0f ? 1.0f : (a[k] < 0.0f ? -1.0f : 0.0f);
            store(&m, ins, r); break;
        case GMA9_SIO_LIT: {
            float pw;
            fetch(&m, &ins->S[0], 0, a);
            pw = a[3];
            if (pw < -128.0f) pw = -128.0f;
            if (pw > 128.0f) pw = 128.0f;
            r[0] = 1.0f;
            r[1] = a[0] > 0.0f ? a[0] : 0.0f;
            r[2] = (a[0] > 0.0f && a[1] > 0.0f) ? (float)pow(a[1], pw) : 0.0f;
            r[3] = 1.0f;
            store(&m, ins, r); break;
        }
        case GMA9_SIO_DST:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            r[0] = 1.0f; r[1] = a[1] * b[1]; r[2] = a[2]; r[3] = b[3];
            store(&m, ins, r); break;
        case GMA9_SIO_CRS:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            r[0] = a[1] * b[2] - a[2] * b[1];
            r[1] = a[2] * b[0] - a[0] * b[2];
            r[2] = a[0] * b[1] - a[1] * b[0];
            r[3] = 0.0f;
            store(&m, ins, r); break;
        case GMA9_SIO_NRM: {
            float l;
            fetch(&m, &ins->S[0], 0, a);
            l = f_rsq(f_dp(a, a, 3));
            for (k = 0; k < 4; k++) r[k] = a[k] * l;
            store(&m, ins, r); break;
        }
        case GMA9_SIO_SINCOS:
            fetch(&m, &ins->S[0], 0, a);
            r[0] = (float)cos(a[3]);
            r[1] = (float)sin(a[3]);
            r[2] = r[3] = 0.0f;
            store(&m, ins, r); break;
        case GMA9_SIO_M4x4: case GMA9_SIO_M4x3: case GMA9_SIO_M3x4:
        case GMA9_SIO_M3x3: case GMA9_SIO_M3x2: {
            int n = (ins->Op == GMA9_SIO_M4x4 || ins->Op == GMA9_SIO_M4x3) ? 4 : 3;
            int rows = (ins->Op == GMA9_SIO_M4x4 || ins->Op == GMA9_SIO_M3x4) ? 4 :
                       (ins->Op == GMA9_SIO_M3x2) ? 2 : 3;
            fetch(&m, &ins->S[0], 0, a);
            r[0] = r[1] = r[2] = r[3] = 0.0f;
            for (k = 0; k < rows; k++) {
                fetch(&m, &ins->S[1], k, b);
                r[k] = f_dp(a, b, n);
            }
            store(&m, ins, r); break;
        }

        /* ---- flow control ---- */
        case GMA9_SIO_IF:
            if (!fetch_bool(&m, &ins->S[0]))
                pc = ins->Target + 1;   /* past else (into else body) or endif */
            break;
        case GMA9_SIO_IFC:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            if (!compare(ins->Cmp, a[0], b[0]))
                pc = ins->Target + 1;
            break;
        case GMA9_SIO_ELSE:             /* reached at the end of the if body */
            pc = ins->Target + 1;
            break;
        case GMA9_SIO_ENDIF:
            break;
        case GMA9_SIO_LOOP: case GMA9_SIO_REP: {
            int32_t iv[4];
            int is_loop = ins->Op == GMA9_SIO_LOOP;
            fetch_int(&m, &ins->S[is_loop ? 1 : 0], iv);
            if (iv[0] <= 0 || nloops >= VS_LOOP_DEPTH) {
                pc = ins->Target + 1;
                break;
            }
            loops[nloops].end = ins->Target;
            loops[nloops].remaining = iv[0];
            loops[nloops].step = iv[2];
            loops[nloops].saved_aL = m.aL;
            loops[nloops].is_loop = is_loop;
            if (is_loop)
                m.aL = iv[1];
            nloops++;
            break;
        }
        case GMA9_SIO_ENDLOOP: case GMA9_SIO_ENDREP:
            if (!nloops) break;
            if (--loops[nloops - 1].remaining > 0) {
                if (loops[nloops - 1].is_loop)
                    m.aL += loops[nloops - 1].step;
                pc = ins->Target + 1;   /* first instruction of the body */
            } else {
                m.aL = loops[nloops - 1].saved_aL;
                nloops--;
            }
            break;
        case GMA9_SIO_BREAKC:
            fetch(&m, &ins->S[0], 0, a); fetch(&m, &ins->S[1], 0, b);
            if (!compare(ins->Cmp, a[0], b[0]))
                break;
            /* fall through */
        case GMA9_SIO_BREAK:
            if (nloops) {
                m.aL = loops[nloops - 1].saved_aL;
                nloops--;
            }
            pc = ins->Target + 1;
            break;
        case GMA9_SIO_CALL: case GMA9_SIO_CALLNZ:
            if (ins->Op == GMA9_SIO_CALLNZ && !fetch_bool(&m, &ins->S[1]))
                break;
            if (ncalls >= VS_CALL_DEPTH)
                break;
            calls[ncalls++] = pc;
            pc = ins->Target + 1;
            break;
        case GMA9_SIO_RET:
            if (!ncalls) { pc = -1; break; }   /* ret in main = end */
            pc = calls[--ncalls];
            break;
        case GMA9_SIO_LABEL:
            if (!ncalls) pc = -1;              /* fell into a subroutine: end */
            break;
        default:
            break;
        }
    }
}

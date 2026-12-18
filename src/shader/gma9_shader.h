/*
 * gma9_shader.h - shader back ends used by the user-mode driver.
 *
 *  - Pixel shaders: D3D9 ps_1_1..ps_1_4 / ps_2_0 token streams (and the
 *    fixed-function texture stage pipeline) are translated into a Gen3
 *    (i915) fragment program: one complete 3DSTATE_PIXEL_SHADER_PROGRAM
 *    packet plus a constant map.
 *  - Vertex shaders: Gen3 has no vertex shader hardware (Intel's own driver
 *    ran them on the CPU too), so vs_1_1 / vs_2_0 / vs_2_x token streams
 *    are decoded once and interpreted per vertex.
 *
 * Pure C99, no Windows headers, so it can be unit tested on any host.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#ifndef GMA9_SHADER_H
#define GMA9_SHADER_H

#include <stddef.h>
#include "gma9_stdint.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ================================================================== */
/* Pixel shaders -> i915 fragment program                             */
/* ================================================================== */

#define GMA9_FP_MAX_DWORDS      (3 + 3 * (27 + 64 + 32) + 8) /* header + decls + insns */
#define GMA9_FP_MAX_CONSTANTS   32
#define GMA9_FP_MAX_SAMPLERS    8

typedef enum {
    GMA9_FPCONST_UNUSED = 0,
    GMA9_FPCONST_PSCONST,       /* D3D pixel shader constant c[index] */
    GMA9_FPCONST_IMMEDIATE,     /* value[] holds the data (def / compiler) */
    GMA9_FPCONST_TFACTOR,       /* D3DRS_TEXTUREFACTOR (fixed function) */
    GMA9_FPCONST_TSS_CONSTANT,  /* D3DTSS_CONSTANT of stage index (FF) */
    GMA9_FPCONST_TEXBEM,        /* bump-env matrix of stage index (ps_1_x) */
} GMA9_FPCONST_SOURCE;

typedef struct {
    uint8_t  Source;            /* GMA9_FPCONST_SOURCE */
    uint8_t  Index;
    float    Value[4];
} GMA9_FP_CONST;

typedef enum {
    GMA9_SAMPLER_NONE = 0,
    GMA9_SAMPLER_2D,
    GMA9_SAMPLER_CUBE,
    GMA9_SAMPLER_VOLUME,
} GMA9_SAMPLER_TYPE;

/* Varyings the fragment program reads; the draw code must emit exactly
 * these in the vertex (S2/S4 vertex format). */
#define GMA9_FP_IN_DIFFUSE      (1u << 0)
#define GMA9_FP_IN_SPECULAR     (1u << 1)
#define GMA9_FP_IN_FOG          (1u << 2)
#define GMA9_FP_IN_TEX(n)       (1u << (8 + (n)))   /* T0..T7 */
#define GMA9_FP_IN_POSITION     (1u << 16)          /* vPos-like, via a texcoord set */

typedef struct {
    uint32_t      Program[GMA9_FP_MAX_DWORDS]; /* full packet incl. header dword */
    uint32_t      NumDwords;
    GMA9_FP_CONST Consts[GMA9_FP_MAX_CONSTANTS];
    uint32_t      NumConsts;    /* highest used slot + 1 */
    uint32_t      Inputs;       /* GMA9_FP_IN_* */
    /* number of components the program needs per texcoord set (0..4);
       the vertex emitter sends at least this many (2 if 0 but used) */
    uint8_t       TexCoordSize[8];
    uint8_t       SamplerType[GMA9_FP_MAX_SAMPLERS]; /* GMA9_SAMPLER_TYPE */
    uint32_t      SamplerMask;
    uint32_t      WritesDepth;  /* oDepth used */
    uint32_t      UsesKill;     /* texkill */
    uint32_t      ProjectedTexMask; /* FF/ps_1_x projected reads, by stage */
} GMA9_FP;

/* Translate a D3D9 pixel shader (version token first, terminated by
 * D3DSIO_END). Returns 0 on success; on failure returns -1 and writes a
 * human readable reason into err. A failure is not fatal for the driver:
 * the UMD reports it from CreatePixelShader as E_FAIL. */
int gma9_compile_ps(const uint32_t *tokens, size_t max_tokens,
                    GMA9_FP *out, char *err, size_t errlen);

/* ------------------------------------------------------------------ */
/* Fixed-function pixel pipeline (texture stage states)               */
/* ------------------------------------------------------------------ */
#define GMA9_FF_MAX_STAGES 8

typedef struct {
    uint32_t ColorOp, ColorArg0, ColorArg1, ColorArg2;  /* D3DTOP_ / D3DTA_ */
    uint32_t AlphaOp, AlphaArg0, AlphaArg1, AlphaArg2;
    uint32_t ResultArg;         /* D3DTA_CURRENT or D3DTA_TEMP */
    uint32_t TexCoordIndex;     /* low bits: set; high bits: D3DTSS_TCI_* (only PASSTHRU supported) */
    uint32_t TextureTransformFlags; /* only D3DTTFF_PROJECTED honoured */
    uint32_t TextureBound;      /* nonzero if a texture is set on this stage */
    uint32_t SamplerType;       /* GMA9_SAMPLER_TYPE of the bound texture */
} GMA9_FF_STAGE;

typedef struct {
    GMA9_FF_STAGE Stage[GMA9_FF_MAX_STAGES];
    uint32_t SpecularEnable;    /* D3DRS_SPECULARENABLE */
    uint32_t FogEnable;         /* D3DRS_FOGENABLE: currently ignored (fog not implemented) */
} GMA9_FF_STATE;

/* Build a program for the fixed-function state. Never fails for supported
 * ops; unsupported ops degrade to MODULATE / SELECTARG1 and return 1. */
int gma9_build_ff_ps(const GMA9_FF_STATE *ff, GMA9_FP *out);

/* ================================================================== */
/* Vertex shaders: CPU interpreter                                    */
/* ================================================================== */

#define GMA9_VS_MAX_INPUTS      16
#define GMA9_VS_MAX_INSNS       512   /* vs_2_x allows 256 static, loops unrolled at run time */
#define GMA9_VS_MAX_DEFS        256

/* Output slots produced by gma9_run_vs() */
enum {
    GMA9_VSOUT_POS = 0,         /* clip-space position */
    GMA9_VSOUT_D0,
    GMA9_VSOUT_D1,
    GMA9_VSOUT_FOG,             /* .x */
    GMA9_VSOUT_PSIZE,           /* .x */
    GMA9_VSOUT_T0,              /* T0..T7 = GMA9_VSOUT_T0 + n */
    GMA9_VSOUT_COUNT = GMA9_VSOUT_T0 + 8
};

typedef struct {
    uint8_t  Usage;             /* D3DDECLUSAGE_* */
    uint8_t  UsageIndex;
    uint8_t  Reg;               /* v# */
} GMA9_VS_INPUT_DECL;

typedef struct GMA9_VS_INSN GMA9_VS_INSN;   /* opaque decoded instruction */

typedef struct {
    uint32_t           Version;          /* D3DVS_VERSION(major, minor) */
    GMA9_VS_INPUT_DECL Inputs[GMA9_VS_MAX_INPUTS];
    uint32_t           NumInputs;        /* vs_1_1 decl tokens or vs_2 dcl */
    uint32_t           OutputMask;       /* 1 << GMA9_VSOUT_* written */
    uint8_t            OutputTexSize[8]; /* components written per oTn (by mask) */
    /* def / defi / defb */
    struct { uint16_t Reg; uint8_t Type; float F[4]; int32_t I[4]; } Defs[GMA9_VS_MAX_DEFS];
    uint32_t           NumDefs;
    GMA9_VS_INSN      *Insns;            /* allocated by gma9_parse_vs */
    uint32_t           NumInsns;
} GMA9_VS;

typedef struct {
    const float   (*F)[4];      /* 256 float constants (from SetVertexShaderConst) */
    const int32_t (*I)[4];      /* 16 integer constants */
    const uint32_t *B;          /* 16 bool constants */
} GMA9_VS_CONSTS;

/* Decode. Returns 0 on success. On success out->Insns must be freed with
 * gma9_free_vs(). Memory comes from malloc/free. */
int  gma9_parse_vs(const uint32_t *tokens, size_t max_tokens, GMA9_VS *out,
                   char *err, size_t errlen);
void gma9_free_vs(GMA9_VS *vs);

/* Run one vertex. in[r] holds input register v<r> (already expanded to 4
 * floats by the vertex fetcher, with D3D defaults 0,0,0,1 for missing
 * components). out[] receives GMA9_VSOUT_COUNT vec4s; slots the shader
 * does not write are set to D3D defaults (0,0,0,0 / D0=D1=(1,1,1,1)?
 * see implementation note in vs_interp.c). */
void gma9_run_vs(const GMA9_VS *vs, const GMA9_VS_CONSTS *c,
                 const float in[GMA9_VS_MAX_INPUTS][4],
                 float out[GMA9_VSOUT_COUNT][4]);

#ifdef __cplusplus
}
#endif

#endif /* GMA9_SHADER_H */

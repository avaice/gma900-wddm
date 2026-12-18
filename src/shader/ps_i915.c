/*
 * ps_i915.c - D3D9 pixel shaders (ps_1_1 .. ps_2_0) and the fixed-function
 * texture stage pipeline -> Intel Gen3 (i915) fragment programs.
 *
 * Output: one complete 3DSTATE_PIXEL_SHADER_PROGRAM packet
 *   dword 0          header, length = total dwords - 2
 *   then 3 dwords    per D0_DCL declaration (T and S registers)
 *   then 3 dwords    per ALU / texture instruction
 * plus a map of which i915 constant slot holds which D3D value.
 *
 * Encodings come from Mesa's i915_reg.h (third_party/mesa, MIT). The
 * operand packing follows the hardware field layout (see the "ureg"
 * comment below); the approach mirrors Mesa's i915 compiler, but this is
 * an independent implementation working from D3D9 tokens.
 *
 * Hardware rules we respect (from i915_reg.h comments and Mesa):
 *   - at most one distinct constant register per instruction (it may be
 *     read several times); extra constants are copied to temporaries.
 *   - 64 ALU, 32 texture, 27 declaration instructions, 32 constants,
 *     16 preserved temporaries (R0-R15) + 3 unpreserved (U0-U2).
 *   - at most 4 texture indirection phases. A texture read whose address
 *     register was written by an ALU op in the current phase starts a new
 *     phase. U registers do not survive a phase change.
 *   - the texture address operand has no swizzle/negate field, and may only
 *     be an R or T register, so anything else is first copied to an R temp.
 *   - T declarations may only use the channel masks x, xy, xyz, w, xyzw;
 *     diffuse/specular must not use xz, xw, xzw (errata).
 *   - output depth is taken from oD.w.
 *
 * NOT verified on hardware: everything. The encodings match Mesa's i915g,
 * which is known to work on 915-class parts, but this translator has only
 * been unit tested on a PC (see test/test_shader.c).
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include <string.h>
#include "gma9_shader.h"
#include "shader_internal.h"
#include "i915_reg.h"

/* ------------------------------------------------------------------ */
/* "ureg": an operand in a form that maps cheaply onto the hardware     */
/* fields.                                                              */
/*   31:29 register type (REG_TYPE_*)   28:24 register number           */
/*   23:20 X, 19:16 Y, 15:12 Z, 11:8 W  - each: bit3 negate, 2:0 select */
/*   7:4   constant field "ZERO" (=4),  3:0 constant field "ONE" (=5)   */
/* Selecting component 4/5 picks the ZERO/ONE fields, so swizzles can   */
/* produce literal 0 and 1 for free.                                    */
/* ------------------------------------------------------------------ */
#define SEL_X 0u
#define SEL_Y 1u
#define SEL_Z 2u
#define SEL_W 3u
#define SEL_0 4u
#define SEL_1 5u

#define U_IDENT     0x00012345u
#define U_CHANMASK  0x00FFFF00u
#define U_TYPENR    0xFF000000u
#define UREG(t, n)  ((((uint32_t)(t)) << 29) | (((uint32_t)(n)) << 24) | U_IDENT)
#define U_TYPE(r)   (((r) >> 29) & 7u)
#define U_NR(r)     (((r) >> 24) & 0x1Fu)   /* 5 bits: constants go to C31 */

#define ALLMASK     ((uint32_t)A0_DEST_CHANNEL_ALL)
#define CHANBIT(c)  ((uint32_t)(1u << (10 + (c))))

static uint32_t chan_field(uint32_t r, uint32_t sel)
{
    return (r >> (20 - 4 * sel)) & 0xFu;
}

static uint32_t swz(uint32_t r, uint32_t x, uint32_t y, uint32_t z, uint32_t w)
{
    return (r & ~U_CHANMASK) |
           (chan_field(r, x) << 20) | (chan_field(r, y) << 16) |
           (chan_field(r, z) << 12) | (chan_field(r, w) << 8);
}

static uint32_t rep(uint32_t r, uint32_t c)
{
    return swz(r, c, c, c, c);
}

static uint32_t neg4(uint32_t r)
{
    return r ^ ((1u << 23) | (1u << 19) | (1u << 15) | (1u << 11));
}

/* constant operands that need no constant register */
#define U_ZERO      swz(UREG(REG_TYPE_R, 0), SEL_0, SEL_0, SEL_0, SEL_0)
#define U_ONE       swz(UREG(REG_TYPE_R, 0), SEL_1, SEL_1, SEL_1, SEL_1)

/* hardware field packing */
static uint32_t f_dest(uint32_t r)  { return (r & U_TYPENR) >> 10; }   /* A0/T0/D0 dest */
static uint32_t f_a0src0(uint32_t r){ return (r & U_TYPENR) >> 22; }
static uint32_t f_a1src0(uint32_t r){ return (r & U_CHANMASK) << 8; }
static uint32_t f_a1src1(uint32_t r){ return (r & 0xFFFFFF00u) >> 16; }
static uint32_t f_a2src1(uint32_t r){ return (r & 0x0000FF00u) << 16; }
static uint32_t f_a2src2(uint32_t r){ return (r & 0xFFFFFF00u) >> 8; }

/* ------------------------------------------------------------------ */
/* compiler state                                                      */
/* ------------------------------------------------------------------ */
#define PROG_CAP    (3 * (I915_MAX_ALU_INSN + I915_MAX_TEX_INSN + 8))
#define DECL_CAP    (3 * (I915_MAX_DECL_INSN + 2))

enum { CS_FREE = 0, CS_USER = 1, CS_IMM = 2 };

typedef struct {
    GMA9_FP *fp;
    char    *err;
    size_t   errlen;
    int      failed;

    uint32_t version;
    int      major, minor;

    uint32_t decl[DECL_CAP];
    uint32_t ndecl;         /* dwords */
    uint32_t prog[PROG_CAP];
    uint32_t nprog;         /* dwords */
    uint32_t nr_alu, nr_tex, nr_decl;
    uint32_t phase;
    uint32_t reg_phase[16];
    uint32_t decl_t, decl_s;

    uint32_t r_free;        /* R registers the compiler may use */
    uint32_t u_free;        /* U0..U2 */
    uint32_t scratch_r, scratch_u;

    uint8_t  cs_kind[GMA9_FP_MAX_CONSTANTS];
    uint8_t  cs_mask[GMA9_FP_MAX_CONSTANTS];

    float    def[32][4];
    uint32_t def_mask;
    uint32_t samp_dcl[16];  /* D0_SAMPLE_TYPE_* or ~0 if not declared */
    uint8_t  t_dcl_size[8];

    /* oC0 / oDepth handling */
    int      color_direct;  /* write oC0 straight to OC */
    uint32_t color_reg;
    int      color_written;
    uint32_t depth_reg;
    int      depth_used;
    uint32_t depth_chan;
} P;

static void fail(P *p, const char *msg)
{
    if (!p->failed)
        gma9_set_err(p->err, p->errlen, "%s", msg);
    p->failed = 1;
}

/* ---------------- temporaries ---------------- */

static int lowest_bit(uint32_t m)
{
    int i;
    for (i = 0; i < 32; i++)
        if (m & (1u << i))
            return i;
    return -1;
}

/* scratch: lives until the end of the current D3D instruction.
 * preserved = must survive a texture phase change (R only). */
static uint32_t get_scratch(P *p, int preserved)
{
    int i;
    if (!preserved && p->u_free) {
        i = lowest_bit(p->u_free);
        p->u_free &= ~(1u << i);
        p->scratch_u |= 1u << i;
        return UREG(REG_TYPE_U, i);
    }
    if (p->r_free) {
        /* take from the top so D3D-visible low registers stay readable in dumps */
        for (i = 15; i >= 0; i--)
            if (p->r_free & (1u << i))
                break;
        p->r_free &= ~(1u << i);
        p->scratch_r |= 1u << i;
        return UREG(REG_TYPE_R, i);
    }
    fail(p, "out of temporary registers");
    return UREG(REG_TYPE_R, 0);
}

static uint32_t get_persistent(P *p)
{
    int i;
    for (i = 15; i >= 0; i--)
        if (p->r_free & (1u << i))
            break;
    if (i < 0) {
        fail(p, "out of temporary registers");
        return UREG(REG_TYPE_R, 0);
    }
    p->r_free &= ~(1u << i);
    return UREG(REG_TYPE_R, i);
}

static void release_scratch(P *p)
{
    p->r_free |= p->scratch_r;
    p->u_free |= p->scratch_u;
    p->scratch_r = p->scratch_u = 0;
}

/* ---------------- constants ---------------- */

static void note_const(P *p, int s)
{
    if ((uint32_t)s + 1 > p->fp->NumConsts)
        p->fp->NumConsts = (uint32_t)s + 1;
}

static uint32_t const_user(P *p, uint8_t source, uint8_t index)
{
    int s;
    GMA9_FP_CONST *c = p->fp->Consts;
    for (s = 0; s < GMA9_FP_MAX_CONSTANTS; s++)
        if (p->cs_kind[s] == CS_USER && c[s].Source == source && c[s].Index == index)
            return UREG(REG_TYPE_CONST, s);
    for (s = 0; s < GMA9_FP_MAX_CONSTANTS; s++) {
        if (p->cs_kind[s] == CS_FREE) {
            p->cs_kind[s] = CS_USER;
            p->cs_mask[s] = 0xF;
            c[s].Source = source;
            c[s].Index = index;
            note_const(p, s);
            return UREG(REG_TYPE_CONST, s);
        }
    }
    fail(p, "out of constant registers (32)");
    return U_ZERO;
}

/* a scalar immediate, replicated */
static uint32_t imm1(P *p, float v)
{
    int s, c;
    GMA9_FP_CONST *k = p->fp->Consts;
    if (v == 0.0f) return U_ZERO;
    if (v == 1.0f) return U_ONE;
    if (v == -1.0f) return neg4(U_ONE);
    for (s = 0; s < GMA9_FP_MAX_CONSTANTS; s++)
        if (p->cs_kind[s] == CS_IMM)
            for (c = 0; c < 4; c++)
                if ((p->cs_mask[s] & (1 << c)) && k[s].Value[c] == v)
                    return rep(UREG(REG_TYPE_CONST, s), (uint32_t)c);
    for (s = 0; s < GMA9_FP_MAX_CONSTANTS; s++) {
        if (p->cs_kind[s] == CS_IMM && p->cs_mask[s] != 0xF) {
            c = lowest_bit(~(uint32_t)p->cs_mask[s] & 0xF);
            k[s].Value[c] = v;
            p->cs_mask[s] |= (uint8_t)(1 << c);
            return rep(UREG(REG_TYPE_CONST, s), (uint32_t)c);
        }
    }
    for (s = 0; s < GMA9_FP_MAX_CONSTANTS; s++) {
        if (p->cs_kind[s] == CS_FREE) {
            p->cs_kind[s] = CS_IMM;
            p->cs_mask[s] = 1;
            k[s].Source = GMA9_FPCONST_IMMEDIATE;
            k[s].Index = 0;
            k[s].Value[0] = v;
            note_const(p, s);
            return rep(UREG(REG_TYPE_CONST, s), SEL_X);
        }
    }
    fail(p, "out of constant registers (32)");
    return U_ZERO;
}

static uint32_t imm4(P *p, const float v[4])
{
    int s;
    GMA9_FP_CONST *k = p->fp->Consts;
    for (s = 0; s < GMA9_FP_MAX_CONSTANTS; s++)
        if (p->cs_kind[s] == CS_IMM && p->cs_mask[s] == 0xF &&
            k[s].Value[0] == v[0] && k[s].Value[1] == v[1] &&
            k[s].Value[2] == v[2] && k[s].Value[3] == v[3])
            return UREG(REG_TYPE_CONST, s);
    for (s = 0; s < GMA9_FP_MAX_CONSTANTS; s++) {
        if (p->cs_kind[s] == CS_FREE) {
            p->cs_kind[s] = CS_IMM;
            p->cs_mask[s] = 0xF;
            k[s].Source = GMA9_FPCONST_IMMEDIATE;
            k[s].Index = 0;
            memcpy(k[s].Value, v, sizeof(float) * 4);
            note_const(p, s);
            return UREG(REG_TYPE_CONST, s);
        }
    }
    fail(p, "out of constant registers (32)");
    return U_ZERO;
}

/* ---------------- declarations ---------------- */

static uint32_t decl_t(P *p, uint32_t n, uint32_t chans)
{
    if (!(p->decl_t & (1u << n))) {
        p->decl_t |= 1u << n;
        if (p->ndecl + 3 > DECL_CAP) {
            fail(p, "too many declarations");
        } else {
            p->decl[p->ndecl++] = (uint32_t)D0_DCL | f_dest(UREG(REG_TYPE_T, n)) | chans;
            p->decl[p->ndecl++] = D1_MBZ;
            p->decl[p->ndecl++] = D2_MBZ;
        }
        p->nr_decl++;
    }
    return UREG(REG_TYPE_T, n);
}

static void decl_s(P *p, uint32_t n, uint32_t sample_type)
{
    if (p->decl_s & (1u << n))
        return;
    p->decl_s |= 1u << n;
    if (p->ndecl + 3 > DECL_CAP) {
        fail(p, "too many declarations");
    } else {
        p->decl[p->ndecl++] = (uint32_t)D0_DCL | f_dest(UREG(REG_TYPE_S, n)) | sample_type;
        p->decl[p->ndecl++] = D1_MBZ;
        p->decl[p->ndecl++] = D2_MBZ;
    }
    p->nr_decl++;
}

static void note_texcoord(P *p, uint32_t n, uint32_t size)
{
    if (n >= 8)
        return;
    p->fp->Inputs |= GMA9_FP_IN_TEX(n);
    if (p->fp->TexCoordSize[n] < size)
        p->fp->TexCoordSize[n] = (uint8_t)size;
}

static uint32_t in_texcoord(P *p, uint32_t n, uint32_t size)
{
    note_texcoord(p, n, size);
    return decl_t(p, T_TEX0 + n, D0_CHANNEL_ALL);
}

static uint32_t in_diffuse(P *p)
{
    p->fp->Inputs |= GMA9_FP_IN_DIFFUSE;
    return decl_t(p, T_DIFFUSE, D0_CHANNEL_ALL);
}

/* Specular alpha carries the fog factor in the i915 vertex format, so (like
 * Mesa) we declare xyz only and read alpha as 1.0. */
static uint32_t in_specular(P *p)
{
    p->fp->Inputs |= GMA9_FP_IN_SPECULAR;
    return swz(decl_t(p, T_SPECULAR, D0_CHANNEL_XYZ), SEL_X, SEL_Y, SEL_Z, SEL_1);
}

static uint32_t sampler_type_bits(uint32_t gma9_type)
{
    switch (gma9_type) {
    case GMA9_SAMPLER_CUBE:   return D0_SAMPLE_TYPE_CUBE;
    case GMA9_SAMPLER_VOLUME: return D0_SAMPLE_TYPE_VOLUME;
    default:                  return D0_SAMPLE_TYPE_2D;
    }
}

static void use_sampler(P *p, uint32_t n, uint32_t gma9_type)
{
    if (n >= GMA9_FP_MAX_SAMPLERS) {
        fail(p, "sampler index out of range");
        return;
    }
    p->fp->SamplerMask |= 1u << n;
    p->fp->SamplerType[n] = (uint8_t)gma9_type;
    decl_s(p, n, sampler_type_bits(gma9_type));
}

/* ---------------- instruction emission ---------------- */

static uint32_t emit_arith(P *p, uint32_t op, uint32_t dest, uint32_t mask,
                           int sat, uint32_t s0, uint32_t s1, uint32_t s2,
                           int nsrc)
{
    uint32_t s[3];
    int i, have = 0;
    uint32_t cnr = 0;

    s[0] = s0; s[1] = s1; s[2] = s2;
    /* one distinct constant register per instruction */
    for (i = 0; i < nsrc; i++) {
        if (U_TYPE(s[i]) != REG_TYPE_CONST)
            continue;
        if (!have) {
            have = 1;
            cnr = U_NR(s[i]);
        } else if (U_NR(s[i]) != cnr) {
            uint32_t t = get_scratch(p, 0);
            emit_arith(p, A0_MOV, t, ALLMASK, 0, s[i], 0, 0, 1);
            s[i] = t;
        }
    }
    if (U_TYPE(dest) != REG_TYPE_R && U_TYPE(dest) != REG_TYPE_U &&
        U_TYPE(dest) != REG_TYPE_OC && U_TYPE(dest) != REG_TYPE_OD) {
        fail(p, "internal: bad ALU destination");
        return dest;
    }
    if (!mask)
        return dest;
    if (p->nprog + 3 > PROG_CAP) {
        fail(p, "program too long");
        return dest;
    }
    p->prog[p->nprog++] = op | f_dest(dest) | mask | (sat ? (uint32_t)A0_DEST_SATURATE : 0u) |
                          f_a0src0(s[0]);
    p->prog[p->nprog++] = f_a1src0(s[0]) | f_a1src1(s[1]);
    p->prog[p->nprog++] = f_a2src1(s[1]) | f_a2src2(s[2]);
    p->nr_alu++;
    if (U_TYPE(dest) == REG_TYPE_R)
        p->reg_phase[U_NR(dest)] = p->phase;
    return dest;
}

/* Texture instruction. coord_size = how many coordinate channels matter. */
static void emit_tex(P *p, uint32_t op, uint32_t dest, uint32_t mask,
                     uint32_t sampler, uint32_t coord, uint32_t coord_size)
{
    uint32_t used = 0, c;

    for (c = 0; c < coord_size && c < 4; c++)
        used |= 0xFu << (20 - 4 * c);
    if ((U_TYPE(coord) != REG_TYPE_R && U_TYPE(coord) != REG_TYPE_T) ||
        (coord & used) != (U_IDENT & used)) {
        uint32_t t = get_scratch(p, 1);
        emit_arith(p, A0_MOV, t, ALLMASK, 0, coord, 0, 0, 1);
        coord = t;
    }
    if (mask != ALLMASK) {
        uint32_t t = get_scratch(p, 0);
        emit_tex(p, op, t, ALLMASK, sampler, coord, coord_size);
        emit_arith(p, A0_MOV, dest, mask, 0, t, 0, 0, 1);
        return;
    }
    if (U_TYPE(dest) == REG_TYPE_OC || U_TYPE(dest) == REG_TYPE_OD)
        p->phase++;
    if (U_TYPE(coord) == REG_TYPE_R && p->reg_phase[U_NR(coord)] == p->phase)
        p->phase++;
    if (p->nprog + 3 > PROG_CAP) {
        fail(p, "program too long");
        return;
    }
    p->prog[p->nprog++] = op | f_dest(dest) | ((sampler & 0xFu) << T0_SAMPLER_NR_SHIFT);
    p->prog[p->nprog++] = (U_NR(coord) << T1_ADDRESS_REG_NR_SHIFT) |
                          (U_TYPE(coord) << T1_ADDRESS_REG_TYPE_SHIFT);
    p->prog[p->nprog++] = T2_MBZ;
    p->nr_tex++;
    if (U_TYPE(dest) == REG_TYPE_R)
        p->reg_phase[U_NR(dest)] = p->phase;
}

/* kill the pixel if any of coord.xyz < 0 (D3D texkill semantics; the
 * hardware tests all four channels, so w is forced to 1). */
static void emit_kill(P *p, uint32_t coord)
{
    uint32_t c = swz(coord, SEL_X, SEL_Y, SEL_Z, SEL_1);
    emit_tex(p, T0_TEXKILL, get_scratch(p, 0), ALLMASK, 0, c, 4);
    p->fp->UsesKill = 1;
}

/* ------------------------------------------------------------------ */
/* D3D operand translation                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t reg;
    uint32_t mask;      /* A0 channel bits */
    int      sat;
    int      shift;     /* -3..3 */
} DST;

static int is_ps1(P *p)  { return p->major == 1; }
static int is_ps13(P *p) { return p->major == 1 && p->minor <= 3; }

static uint32_t map_temp(P *p, uint32_t n)
{
    uint32_t max = is_ps1(p) ? (is_ps13(p) ? 2u : 6u) : 12u;
    if (n >= max) {
        fail(p, "temporary register index out of range");
        return UREG(REG_TYPE_R, 0);
    }
    return UREG(REG_TYPE_R, n);
}

/* ps_1_1..1_3: t# as written by tex/texcoord lives in R4..R7 */
static uint32_t map_ps13_tex(P *p, uint32_t n)
{
    if (n >= 4) {
        fail(p, "texture register index out of range");
        return UREG(REG_TYPE_R, 0);
    }
    return UREG(REG_TYPE_R, 4 + n);
}

static uint32_t apply_d3d_swizzle(uint32_t r, uint32_t d3dswz)
{
    return swz(r, GMA9_SWZ_SEL(d3dswz, 0), GMA9_SWZ_SEL(d3dswz, 1),
               GMA9_SWZ_SEL(d3dswz, 2), GMA9_SWZ_SEL(d3dswz, 3));
}

/* def'd constant: use literal 0/+-1 swizzles when possible */
static uint32_t def_const(P *p, uint32_t n, uint32_t d3dswz)
{
    float v[4];
    uint32_t sel[4], negm = 0, c;
    int ok = 1;
    for (c = 0; c < 4; c++) {
        float x = p->def[n][GMA9_SWZ_SEL(d3dswz, c)];
        v[c] = x;
        if (x == 0.0f) sel[c] = SEL_0;
        else if (x == 1.0f) sel[c] = SEL_1;
        else if (x == -1.0f) { sel[c] = SEL_1; negm |= 1u << c; }
        else ok = 0;
    }
    if (ok) {
        uint32_t r = swz(UREG(REG_TYPE_R, 0), sel[0], sel[1], sel[2], sel[3]);
        for (c = 0; c < 4; c++)
            if (negm & (1u << c))
                r ^= 1u << (23 - 4 * c);
        return r;
    }
    (void)v;
    return apply_d3d_swizzle(imm4(p, p->def[n]), d3dswz);
}

/* coordinate-size hint for t# reads outside texld (texcrd/texcoord) */
static uint32_t ps_src(P *p, uint32_t tok, uint32_t tsize)
{
    uint32_t type = GMA9_REGTYPE(tok), n = GMA9_REGNUM(tok);
    uint32_t sw = GMA9_SWZ(tok), mod = GMA9_SRCMOD(tok);
    uint32_t r, t;

    if (tok & GMA9_SP_RELATIVE) {
        fail(p, "relative addressing is not available in ps_2_0");
        return U_ZERO;
    }
    switch (type) {
    case GMA9_SPR_TEMP:
        r = apply_d3d_swizzle(map_temp(p, n), sw);
        break;
    case GMA9_SPR_INPUT:
        if (n == 0) r = in_diffuse(p);
        else if (n == 1) r = in_specular(p);
        else { fail(p, "bad color input register"); return U_ZERO; }
        r = apply_d3d_swizzle(r, sw);
        break;
    case GMA9_SPR_CONST:
        if (n >= 32) { fail(p, "constant index out of range"); return U_ZERO; }
        if (p->def_mask & (1u << n))
            r = def_const(p, n, sw);
        else
            r = apply_d3d_swizzle(const_user(p, GMA9_FPCONST_PSCONST, (uint8_t)n), sw);
        break;
    case GMA9_SPR_TEXTURE:
        if (is_ps13(p))
            r = map_ps13_tex(p, n);
        else if (n < 8)
            r = in_texcoord(p, n, tsize);
        else { fail(p, "texture coordinate index out of range"); return U_ZERO; }
        r = apply_d3d_swizzle(r, sw);
        break;
    default:
        fail(p, "unsupported source register type in pixel shader");
        return U_ZERO;
    }

    switch (mod) {
    case GMA9_SPSM_NONE:
        return r;
    case GMA9_SPSM_NEG:
        return neg4(r);
    case GMA9_SPSM_BIAS:        /* x - 0.5 */
        t = get_scratch(p, 0);
        return emit_arith(p, A0_ADD, t, ALLMASK, 0, r, imm1(p, -0.5f), 0, 2);
    case GMA9_SPSM_BIASNEG:     /* -(x - 0.5) */
        t = get_scratch(p, 0);
        return emit_arith(p, A0_ADD, t, ALLMASK, 0, neg4(r), imm1(p, 0.5f), 0, 2);
    case GMA9_SPSM_SIGN:        /* 2x - 1 */
        t = get_scratch(p, 0);
        return emit_arith(p, A0_MAD, t, ALLMASK, 0, r, imm1(p, 2.0f), neg4(U_ONE), 3);
    case GMA9_SPSM_SIGNNEG:     /* -(2x - 1) */
        t = get_scratch(p, 0);
        return emit_arith(p, A0_MAD, t, ALLMASK, 0, r, imm1(p, -2.0f), U_ONE, 3);
    case GMA9_SPSM_COMP:        /* 1 - x */
        t = get_scratch(p, 0);
        return emit_arith(p, A0_ADD, t, ALLMASK, 0, U_ONE, neg4(r), 0, 2);
    case GMA9_SPSM_X2:
        t = get_scratch(p, 0);
        return emit_arith(p, A0_ADD, t, ALLMASK, 0, r, r, 0, 2);
    case GMA9_SPSM_X2NEG:
        t = get_scratch(p, 0);
        return emit_arith(p, A0_ADD, t, ALLMASK, 0, neg4(r), neg4(r), 0, 2);
    case GMA9_SPSM_ABS:
        t = get_scratch(p, 0);
        return emit_arith(p, A0_MAX, t, ALLMASK, 0, r, neg4(r), 0, 2);
    case GMA9_SPSM_ABSNEG:
        t = get_scratch(p, 0);
        return neg4(emit_arith(p, A0_MAX, t, ALLMASK, 0, r, neg4(r), 0, 2));
    case GMA9_SPSM_DZ:
    case GMA9_SPSM_DW: {
        uint32_t c = (mod == GMA9_SPSM_DZ) ? SEL_Z : SEL_W;
        uint32_t q = get_scratch(p, 1);
        emit_arith(p, A0_RCP, q, CHANBIT(0), 0, rep(r, c), 0, 0, 1);
        t = get_scratch(p, 1);
        return emit_arith(p, A0_MUL, t, ALLMASK, 0, r, rep(q, SEL_X), 0, 2);
    }
    default:
        fail(p, "unsupported source modifier");
        return r;
    }
}

static int ps_dst(P *p, uint32_t tok, DST *d)
{
    uint32_t type = GMA9_REGTYPE(tok), n = GMA9_REGNUM(tok);
    uint32_t sh = GMA9_DSTSHIFT(tok);

    d->mask = GMA9_WMASK(tok) << 10;
    d->sat = (GMA9_DSTMOD(tok) & GMA9_SPDM_SATURATE) ? 1 : 0;
    d->shift = (sh & 8) ? (int)sh - 16 : (int)sh;
    switch (type) {
    case GMA9_SPR_TEMP:
        d->reg = map_temp(p, n);
        break;
    case GMA9_SPR_TEXTURE:
        if (!is_ps13(p)) { fail(p, "cannot write a texture coordinate register"); return 0; }
        d->reg = map_ps13_tex(p, n);
        break;
    case GMA9_SPR_COLOROUT:
        if (n != 0) { fail(p, "multiple render targets are not supported"); return 0; }
        p->color_written = 1;
        d->reg = p->color_direct ? UREG(REG_TYPE_OC, 0) : p->color_reg;
        break;
    case GMA9_SPR_DEPTHOUT:
        p->depth_used = 1;
        p->fp->WritesDepth = 1;
        d->reg = p->depth_reg;
        {
            uint32_t m = GMA9_WMASK(tok);
            p->depth_chan = (m & 1) ? 0 : (m & 2) ? 1 : (m & 4) ? 2 : (m & 8) ? 3 : 0;
        }
        break;
    default:
        fail(p, "unsupported destination register type");
        return 0;
    }
    return !p->failed;
}

/* Final write of an instruction result, applying the ps_1_x shift. */
static void final_op(P *p, const DST *d, uint32_t op, uint32_t s0,
                     uint32_t s1, uint32_t s2, int nsrc)
{
    if (!d->mask)
        return;
    if (d->shift) {
        static const float scale[7] = { 0.125f, 0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 8.0f };
        uint32_t t = get_scratch(p, 0);
        emit_arith(p, op, t, ALLMASK, 0, s0, s1, s2, nsrc);
        emit_arith(p, A0_MUL, d->reg, d->mask, d->sat, t,
                   imm1(p, scale[d->shift + 3]), 0, 2);
    } else {
        emit_arith(p, op, d->reg, d->mask, d->sat, s0, s1, s2, nsrc);
    }
}

/* sincos: result.x = cos(a), result.y = sin(a) (D3D order).
 * Range reduction to [-pi, pi) then the "parabola + correction" sine
 * approximation (max abs error about 0.001). 10 ALU instructions. */
static void emit_sincos(P *p, const DST *d, uint32_t a /* scalar-replicated */)
{
    static const float k0v[4] = { 0.15915494f, 0.75f, 0.5f, 0.225f };
    static const float k1v[4] = { -3.14159265f, 1.27323954f, -0.40528473f, 6.28318531f };
    uint32_t k0 = imm4(p, k0v), k1 = imm4(p, k1v);
    uint32_t t = get_scratch(p, 0), s = get_scratch(p, 0), u = get_scratch(p, 0);
    uint32_t xy = CHANBIT(0) | CHANBIT(1);

    /* t.x = a/2pi + 0.75 (cos = sin(a + pi/2)), t.y = a/2pi + 0.5 */
    if (U_TYPE(a) == REG_TYPE_CONST) {  /* keep the MAD to a single constant */
        emit_arith(p, A0_MOV, t, xy, 0, a, 0, 0, 1);
        a = t;
    }
    emit_arith(p, A0_MAD, t, xy, 0, a, rep(k0, SEL_X), swz(k0, SEL_Y, SEL_Z, SEL_Z, SEL_Z), 3);
    emit_arith(p, A0_FRC, t, xy, 0, t, 0, 0, 1);
    emit_arith(p, A0_MAD, t, xy, 0, t, rep(k1, SEL_W), rep(k1, SEL_X), 3);  /* [-pi, pi) */
    emit_arith(p, A0_MAX, u, xy, 0, t, neg4(t), 0, 2);                      /* |y| */
    emit_arith(p, A0_MUL, u, xy, 0, u, t, 0, 2);                            /* y|y| */
    emit_arith(p, A0_MUL, s, xy, 0, t, rep(k1, SEL_Y), 0, 2);               /* B y */
    emit_arith(p, A0_MAD, s, xy, 0, u, rep(k1, SEL_Z), s, 3);               /* + C y|y| */
    emit_arith(p, A0_MAX, u, xy, 0, s, neg4(s), 0, 2);                      /* |s| */
    emit_arith(p, A0_MAD, u, xy, 0, u, s, neg4(s), 3);                      /* s|s| - s */
    {
        DST d2 = *d;
        d2.mask &= xy;
        final_op(p, &d2, A0_MAD, u, rep(k0, SEL_W), s, 3);                  /* P(..) + s */
    }
}

/* ------------------------------------------------------------------ */
/* ps_1_x / ps_2_0 instruction translation                             */
/* ------------------------------------------------------------------ */

static uint32_t samp_gma9_type(P *p, uint32_t n)
{
    uint32_t b = (n < 16) ? p->samp_dcl[n] : ~0u;
    if (b == (uint32_t)D0_SAMPLE_TYPE_CUBE) return GMA9_SAMPLER_CUBE;
    if (b == (uint32_t)D0_SAMPLE_TYPE_VOLUME) return GMA9_SAMPLER_VOLUME;
    return GMA9_SAMPLER_2D;
}

static uint32_t coord_size_for(uint32_t gtype)
{
    return (gtype == GMA9_SAMPLER_2D) ? 2u : 3u;
}

static void translate(P *p, const GMA9_DEC_INSN *in)
{
    DST d;
    uint32_t s[4] = { 0, 0, 0, 0 };
    uint32_t op = in->Opcode, i, t;

    switch (op) {
    case GMA9_SIO_NOP: case GMA9_SIO_COMMENT: case GMA9_SIO_PHASE:
    case GMA9_SIO_DEF: case GMA9_SIO_DCL:
        return;
    default:
        break;
    }
    if (in->Predicated) {
        fail(p, "predication is not supported");
        return;
    }

    switch (op) {
    case GMA9_SIO_MOV: case GMA9_SIO_ADD: case GMA9_SIO_SUB: case GMA9_SIO_MUL:
    case GMA9_SIO_MAD: case GMA9_SIO_DP3: case GMA9_SIO_DP4: case GMA9_SIO_MIN:
    case GMA9_SIO_MAX: case GMA9_SIO_SLT: case GMA9_SIO_SGE: case GMA9_SIO_FRC:
    case GMA9_SIO_CMP: case GMA9_SIO_DP2ADD: case GMA9_SIO_RCP: case GMA9_SIO_RSQ:
    case GMA9_SIO_EXP: case GMA9_SIO_LOG: case GMA9_SIO_EXPP: case GMA9_SIO_LOGP:
    case GMA9_SIO_POW: case GMA9_SIO_LRP: case GMA9_SIO_ABS: case GMA9_SIO_NRM:
    case GMA9_SIO_CRS: case GMA9_SIO_CND: case GMA9_SIO_SINCOS:
        if (!in->HasDst || !ps_dst(p, in->Dst, &d))
            return;
        /* ps_2_0 sincos carries two macro constants (D3DSINCOSCONST1/2)
         * as src1/src2; we use our own, so only src0 is read */
        for (i = 0; i < (uint32_t)in->NumSrc && i < 3 && !(op == GMA9_SIO_SINCOS && i > 0); i++)
            s[i] = ps_src(p, in->Src[i], 2);
        if (p->failed)
            return;
        break;
    default:
        break;
    }

    switch (op) {
    case GMA9_SIO_MOV:   final_op(p, &d, A0_MOV, s[0], 0, 0, 1); break;
    case GMA9_SIO_ADD:   final_op(p, &d, A0_ADD, s[0], s[1], 0, 2); break;
    case GMA9_SIO_SUB:   final_op(p, &d, A0_ADD, s[0], neg4(s[1]), 0, 2); break;
    case GMA9_SIO_MUL:   final_op(p, &d, A0_MUL, s[0], s[1], 0, 2); break;
    case GMA9_SIO_MAD:   final_op(p, &d, A0_MAD, s[0], s[1], s[2], 3); break;
    case GMA9_SIO_DP3:   final_op(p, &d, A0_DP3, s[0], s[1], 0, 2); break;
    case GMA9_SIO_DP4:   final_op(p, &d, A0_DP4, s[0], s[1], 0, 2); break;
    case GMA9_SIO_MIN:   final_op(p, &d, A0_MIN, s[0], s[1], 0, 2); break;
    case GMA9_SIO_MAX:   final_op(p, &d, A0_MAX, s[0], s[1], 0, 2); break;
    case GMA9_SIO_SLT:   final_op(p, &d, A0_SLT, s[0], s[1], 0, 2); break;
    case GMA9_SIO_SGE:   final_op(p, &d, A0_SGE, s[0], s[1], 0, 2); break;
    case GMA9_SIO_FRC:   final_op(p, &d, A0_FRC, s[0], 0, 0, 1); break;
    case GMA9_SIO_CMP:   final_op(p, &d, A0_CMP, s[0], s[1], s[2], 3); break;
    case GMA9_SIO_DP2ADD:final_op(p, &d, A0_DP2ADD, s[0], s[1], s[2], 3); break;
    /* scalar ops read the component selected for w (a replicate swizzle
     * makes that the one the shader asked for; no swizzle means .w) */
    case GMA9_SIO_RCP:   final_op(p, &d, A0_RCP, rep(s[0], SEL_W), 0, 0, 1); break;
    case GMA9_SIO_RSQ:   final_op(p, &d, A0_RSQ, rep(s[0], SEL_W), 0, 0, 1); break;
    case GMA9_SIO_EXP:
    case GMA9_SIO_EXPP:  final_op(p, &d, A0_EXP, rep(s[0], SEL_W), 0, 0, 1); break;
    case GMA9_SIO_LOG:
    case GMA9_SIO_LOGP:  final_op(p, &d, A0_LOG, rep(s[0], SEL_W), 0, 0, 1); break;
    case GMA9_SIO_POW:   /* exp2(log2|a| * b) */
        t = get_scratch(p, 0);
        emit_arith(p, A0_LOG, t, CHANBIT(0), 0, rep(s[0], SEL_W), 0, 0, 1);
        emit_arith(p, A0_MUL, t, CHANBIT(0), 0, rep(t, SEL_X), rep(s[1], SEL_W), 0, 2);
        final_op(p, &d, A0_EXP, rep(t, SEL_X), 0, 0, 1);
        break;
    case GMA9_SIO_LRP:   /* s0*(s1-s2) + s2 */
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, s[1], neg4(s[2]), 0, 2);
        final_op(p, &d, A0_MAD, s[0], t, s[2], 3);
        break;
    case GMA9_SIO_ABS:   final_op(p, &d, A0_MAX, s[0], neg4(s[0]), 0, 2); break;
    case GMA9_SIO_NRM:
        t = get_scratch(p, 0);
        emit_arith(p, A0_DP3, t, CHANBIT(0), 0, s[0], s[0], 0, 2);
        emit_arith(p, A0_RSQ, t, CHANBIT(0), 0, rep(t, SEL_X), 0, 0, 1);
        final_op(p, &d, A0_MUL, s[0], rep(t, SEL_X), 0, 2);
        break;
    case GMA9_SIO_CRS:   /* s0.yzx*s1.zxy - s0.zxy*s1.yzx */
        t = get_scratch(p, 0);
        d.mask &= CHANBIT(0) | CHANBIT(1) | CHANBIT(2);
        emit_arith(p, A0_MUL, t, ALLMASK, 0, swz(s[0], SEL_Z, SEL_X, SEL_Y, SEL_W),
                   swz(s[1], SEL_Y, SEL_Z, SEL_X, SEL_W), 0, 2);
        final_op(p, &d, A0_MAD, swz(s[0], SEL_Y, SEL_Z, SEL_X, SEL_W),
                 swz(s[1], SEL_Z, SEL_X, SEL_Y, SEL_W), neg4(t), 3);
        break;
    case GMA9_SIO_CND:   /* s0 > 0.5 ? s1 : s2  ==  (0.5 - s0) >= 0 ? s2 : s1 */
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, neg4(s[0]), imm1(p, 0.5f), 0, 2);
        final_op(p, &d, A0_CMP, t, s[2], s[1], 3);
        break;
    case GMA9_SIO_SINCOS:
        emit_sincos(p, &d, rep(s[0], SEL_W));
        break;

    case GMA9_SIO_M4x4: case GMA9_SIO_M4x3: case GMA9_SIO_M3x4:
    case GMA9_SIO_M3x3: case GMA9_SIO_M3x2: {
        uint32_t rows = (op == GMA9_SIO_M4x4 || op == GMA9_SIO_M3x4) ? 4u :
                        (op == GMA9_SIO_M3x2) ? 2u : 3u;
        uint32_t dop = (op == GMA9_SIO_M4x4 || op == GMA9_SIO_M4x3) ? A0_DP4 : A0_DP3;
        uint32_t a, row;
        if (!in->HasDst || in->NumSrc < 2 || !ps_dst(p, in->Dst, &d))
            return;
        a = ps_src(p, in->Src[0], 2);
        for (row = 0; row < rows && !p->failed; row++) {
            DST d2 = d;
            uint32_t b = ps_src(p, in->Src[1] + row, 2);   /* register number + row */
            d2.mask &= CHANBIT(row);
            final_op(p, &d2, dop, a, b, 0, 2);
        }
        break;
    }

    case GMA9_SIO_TEXKILL: {
        uint32_t type = GMA9_REGTYPE(in->Dst), n = GMA9_REGNUM(in->Dst), c;
        if (!in->HasDst) { fail(p, "texkill without operand"); return; }
        if (type == GMA9_SPR_TEXTURE)
            c = (n < 8) ? in_texcoord(p, n, 3) : U_ZERO;   /* ps_1_x: texcoord, not texel */
        else if (type == GMA9_SPR_TEMP)
            c = map_temp(p, n);
        else { fail(p, "bad texkill operand"); return; }
        emit_kill(p, c);
        break;
    }

    case GMA9_SIO_TEX:
        if (is_ps13(p)) {               /* tex tN */
            uint32_t n = GMA9_REGNUM(in->Dst), coord;
            if (!in->HasDst || GMA9_REGTYPE(in->Dst) != GMA9_SPR_TEXTURE || n >= 4) {
                fail(p, "bad tex operand");
                return;
            }
            /* sampler dimension is unknown for ps_1_x; assume 2D */
            use_sampler(p, n, GMA9_SAMPLER_2D);
            coord = in_texcoord(p, n, 2);
            emit_tex(p, T0_TEXLD, map_ps13_tex(p, n), ALLMASK, n, coord, 2);
        } else if (is_ps1(p)) {         /* ps_1_4: texld rN, src */
            uint32_t n = GMA9_REGNUM(in->Dst), coord, tex_op = T0_TEXLD, sz = 2;
            uint32_t src = in->Src[0];
            if (!in->HasDst || in->NumSrc < 1 || !ps_dst(p, in->Dst, &d))
                return;
            use_sampler(p, n, GMA9_SAMPLER_2D);
            if (GMA9_SRCMOD(src) == GMA9_SPSM_DW) {
                tex_op = T0_TEXLDP;
                sz = 4;
                src &= ~GMA9_SP_SRCMOD_MASK;
            }
            coord = ps_src(p, src, sz);
            if (d.sat || d.shift) {
                t = get_scratch(p, 0);
                emit_tex(p, tex_op, t, ALLMASK, n, coord, sz);
                final_op(p, &d, A0_MOV, t, 0, 0, 1);
            } else {
                emit_tex(p, tex_op, d.reg, d.mask, n, coord, sz);
            }
        } else {                        /* ps_2_0: texld[p|b] dst, coord, sN */
            uint32_t sn, coord, tex_op = T0_TEXLD, gt, sz;
            if (!in->HasDst || in->NumSrc < 2 || !ps_dst(p, in->Dst, &d))
                return;
            if (GMA9_REGTYPE(in->Src[1]) != GMA9_SPR_SAMPLER) {
                fail(p, "texld: second source is not a sampler");
                return;
            }
            sn = GMA9_REGNUM(in->Src[1]);
            gt = samp_gma9_type(p, sn);
            sz = coord_size_for(gt);
            if (in->Control & 0x1u) { tex_op = T0_TEXLDP; sz = 4; }
            else if (in->Control & 0x2u) { tex_op = T0_TEXLDB; sz = 4; }
            use_sampler(p, sn, gt);
            coord = ps_src(p, in->Src[0], sz);
            if (d.sat || d.shift) {
                t = get_scratch(p, 0);
                emit_tex(p, tex_op, t, ALLMASK, sn, coord, sz);
                final_op(p, &d, A0_MOV, t, 0, 0, 1);
            } else {
                emit_tex(p, tex_op, d.reg, d.mask, sn, coord, sz);
            }
        }
        break;

    case GMA9_SIO_TEXCOORD:
        if (is_ps13(p)) {               /* texcoord tN: clamp(uvw), 1 */
            uint32_t n = GMA9_REGNUM(in->Dst), c;
            if (!in->HasDst || n >= 4) { fail(p, "bad texcoord operand"); return; }
            c = swz(in_texcoord(p, n, 3), SEL_X, SEL_Y, SEL_Z, SEL_1);
            emit_arith(p, A0_MOV, map_ps13_tex(p, n), ALLMASK, 1, c, 0, 0, 1);
        } else if (is_ps1(p)) {         /* ps_1_4 texcrd rN, tM */
            uint32_t sz = 3, sw;
            if (!in->HasDst || in->NumSrc < 1 || !ps_dst(p, in->Dst, &d))
                return;
            sw = GMA9_SWZ(in->Src[0]);
            if (GMA9_SWZ_SEL(sw, 2) == 3 || GMA9_SRCMOD(in->Src[0]) == GMA9_SPSM_DW)
                sz = 4;
            s[0] = ps_src(p, in->Src[0], sz);
            final_op(p, &d, A0_MOV, s[0], 0, 0, 1);
        } else {
            fail(p, "texcoord is not valid in ps_2_0");
        }
        break;

    case GMA9_SIO_BEM: case GMA9_SIO_TEXBEM: case GMA9_SIO_TEXBEML:
    case GMA9_SIO_TEXREG2AR: case GMA9_SIO_TEXREG2GB: case GMA9_SIO_TEXREG2RGB:
    case GMA9_SIO_TEXM3x2PAD: case GMA9_SIO_TEXM3x2TEX: case GMA9_SIO_TEXM3x3PAD:
    case GMA9_SIO_TEXM3x3TEX: case GMA9_SIO_TEXM3x3SPEC: case GMA9_SIO_TEXM3x3VSPEC:
    case GMA9_SIO_TEXDP3TEX: case GMA9_SIO_TEXM3x2DEPTH: case GMA9_SIO_TEXDP3:
    case GMA9_SIO_TEXM3x3: case GMA9_SIO_TEXDEPTH:
        fail(p, "ps_1_x texture addressing instructions (bem/texbem/texm3x*/texreg2*/texdp3*/texdepth) are not supported");
        break;

    default:
        gma9_set_err(p->err, p->errlen, "unsupported pixel shader opcode %u", (unsigned)op);
        p->failed = 1;
        break;
    }
}

/* ------------------------------------------------------------------ */
/* program assembly                                                    */
/* ------------------------------------------------------------------ */

static void p_init(P *p, GMA9_FP *out, char *err, size_t errlen)
{
    uint32_t i;
    memset(p, 0, sizeof(*p));
    memset(out, 0, sizeof(*out));
    p->fp = out;
    p->err = err;
    p->errlen = errlen;
    p->phase = 1;
    p->r_free = 0xFFFFu;
    p->u_free = 0x7u;
    for (i = 0; i < 16; i++)
        p->samp_dcl[i] = ~0u;
    if (err && errlen)
        err[0] = 0;
}

static int p_finish(P *p)
{
    GMA9_FP *fp = p->fp;
    uint32_t total;

    if (p->failed)
        return -1;
    if (p->phase > I915_MAX_TEX_INDIRECT) { fail(p, "more than 4 dependent texture read levels"); return -1; }
    if (p->nr_tex > I915_MAX_TEX_INSN)    { fail(p, "more than 32 texture instructions"); return -1; }
    if (p->nr_alu > I915_MAX_ALU_INSN)    { fail(p, "more than 64 arithmetic instructions after expansion"); return -1; }
    if (p->nr_decl > I915_MAX_DECL_INSN)  { fail(p, "more than 27 declarations"); return -1; }
    if (p->nr_alu + p->nr_tex == 0)       { fail(p, "empty program"); return -1; }

    total = 1 + p->ndecl + p->nprog;
    if (total > GMA9_FP_MAX_DWORDS) { fail(p, "program too long"); return -1; }
    fp->Program[0] = (uint32_t)_3DSTATE_PIXEL_SHADER_PROGRAM | (total - 2);
    memcpy(&fp->Program[1], p->decl, p->ndecl * sizeof(uint32_t));
    memcpy(&fp->Program[1 + p->ndecl], p->prog, p->nprog * sizeof(uint32_t));
    fp->NumDwords = total;
    return 0;
}

/* oC0 may be written straight to OC when it is written exactly once, with
 * a full mask, by an op that lowers to a single final ALU instruction. */
static int direct_ok_op(uint32_t op)
{
    switch (op) {
    case GMA9_SIO_MOV: case GMA9_SIO_ADD: case GMA9_SIO_SUB: case GMA9_SIO_MUL:
    case GMA9_SIO_MAD: case GMA9_SIO_DP3: case GMA9_SIO_DP4: case GMA9_SIO_MIN:
    case GMA9_SIO_MAX: case GMA9_SIO_FRC: case GMA9_SIO_CMP: case GMA9_SIO_LRP:
    case GMA9_SIO_CND: case GMA9_SIO_DP2ADD: case GMA9_SIO_ABS: case GMA9_SIO_NRM:
    case GMA9_SIO_RCP: case GMA9_SIO_RSQ: case GMA9_SIO_EXP: case GMA9_SIO_LOG:
    case GMA9_SIO_POW:
        return 1;
    default:
        return 0;
    }
}

int gma9_compile_ps(const uint32_t *tokens, size_t max_tokens,
                    GMA9_FP *out, char *err, size_t errlen)
{
    P p;
    GMA9_DEC_INSN in;
    size_t pos;
    int r;
    uint32_t used_r = 0, color_writes = 0, color_ok = 0;

    p_init(&p, out, err, errlen);
    if (!tokens || max_tokens < 2) {
        fail(&p, "no shader code");
        return -1;
    }
    p.version = tokens[0];
    if (GMA9_VERSION_TYPE(p.version) != 0xFFFF0000u) {
        fail(&p, "not a pixel shader");
        return -1;
    }
    p.major = (int)GMA9_VERSION_MAJOR(p.version);
    p.minor = (int)GMA9_VERSION_MINOR(p.version);
    if (!((p.major == 1 && p.minor >= 1 && p.minor <= 4) || (p.major == 2 && p.minor == 0))) {
        gma9_set_err(err, errlen, "pixel shader version %d.%d not supported (1.1-1.4, 2.0)",
                     p.major, p.minor);
        return -1;
    }

    /* ---- pass 1: declarations, constants, register usage ---- */
    pos = 1;
    for (;;) {
        r = gma9_decode_insn(tokens + pos, max_tokens - pos, p.version, &in, err, errlen);
        if (r < 0) return -1;
        if (r == 0) break;
        pos += in.NumTokens;
        if (in.Opcode == GMA9_SIO_COMMENT)
            continue;
        if (in.Opcode == GMA9_SIO_DEF) {
            uint32_t n = GMA9_REGNUM(in.Dst);
            if (n < 32) {
                memcpy(p.def[n], in.Imm, sizeof(float) * 4);
                p.def_mask |= 1u << n;
            }
            continue;
        }
        if (in.Opcode == GMA9_SIO_DEFI || in.Opcode == GMA9_SIO_DEFB) {
            fail(&p, "integer/bool constants are not available in ps_2_0");
            return -1;
        }
        if (in.Opcode == GMA9_SIO_DCL) {
            uint32_t type = GMA9_REGTYPE(in.Dst), n = GMA9_REGNUM(in.Dst);
            if (type == GMA9_SPR_SAMPLER && n < 16) {
                uint32_t tt = (in.Dcl & GMA9_SP_TEXTURETYPE_MASK) >> GMA9_SP_TEXTURETYPE_SHIFT;
                p.samp_dcl[n] = (tt == GMA9_STT_CUBE) ? (uint32_t)D0_SAMPLE_TYPE_CUBE :
                                (tt == GMA9_STT_VOLUME) ? (uint32_t)D0_SAMPLE_TYPE_VOLUME :
                                (uint32_t)D0_SAMPLE_TYPE_2D;
            } else if (type == GMA9_SPR_TEXTURE && n < 8) {
                uint32_t m = GMA9_WMASK(in.Dst);
                p.t_dcl_size[n] = (uint8_t)((m & 8) ? 4 : (m & 4) ? 3 : (m & 2) ? 2 : 1);
            }
            continue;
        }
        if (in.HasDst) {
            uint32_t type = GMA9_REGTYPE(in.Dst);
            if (type == GMA9_SPR_TEMP && GMA9_REGNUM(in.Dst) < 16)
                used_r |= 1u << GMA9_REGNUM(in.Dst);
            if (type == GMA9_SPR_COLOROUT) {
                color_writes++;
                color_ok = (GMA9_WMASK(in.Dst) == 0xF && GMA9_DSTSHIFT(in.Dst) == 0 &&
                            direct_ok_op(in.Opcode));
            }
        }
        {
            int k;
            for (k = 0; k < in.NumSrc; k++)
                if (GMA9_REGTYPE(in.Src[k]) == GMA9_SPR_TEMP && GMA9_REGNUM(in.Src[k]) < 16)
                    used_r |= 1u << GMA9_REGNUM(in.Src[k]);
        }
    }

    /* registers available to the compiler */
    if (is_ps13(&p))
        p.r_free = 0xFFFFu & ~0x00F3u;          /* r0,r1 -> R0,R1; t0..t3 -> R4..R7 */
    else if (is_ps1(&p))
        p.r_free = 0xFFFFu & ~0x003Fu;          /* r0..r5 */
    else
        p.r_free = 0xFFFFu & ~used_r & ~0x0001u; /* keep R0: literal-0/1 operands name it */

    p.color_direct = (p.major == 2 && color_writes == 1 && color_ok);
    if (!p.color_direct && p.major == 2)
        p.color_reg = get_persistent(&p);
    p.depth_reg = get_persistent(&p);   /* freed below if unused */

    /* ---- pass 2: translate ---- */
    pos = 1;
    while (!p.failed) {
        r = gma9_decode_insn(tokens + pos, max_tokens - pos, p.version, &in, err, errlen);
        if (r < 0) return -1;
        if (r == 0) break;
        pos += in.NumTokens;
        translate(&p, &in);
        release_scratch(&p);
    }
    if (p.failed)
        return -1;

    /* apply ps_2_0 dcl masks to the texcoord size hints */
    {
        uint32_t n;
        for (n = 0; n < 8; n++)
            if ((out->Inputs & GMA9_FP_IN_TEX(n)) && out->TexCoordSize[n] < p.t_dcl_size[n])
                out->TexCoordSize[n] = p.t_dcl_size[n];
    }

    /* ---- epilogue ---- */
    if (is_ps1(&p)) {
        /* ps_1_x result is r0, clamped */
        emit_arith(&p, A0_MOV, UREG(REG_TYPE_OC, 0), ALLMASK, 1, UREG(REG_TYPE_R, 0), 0, 0, 1);
    } else if (!p.color_direct) {
        emit_arith(&p, A0_MOV, UREG(REG_TYPE_OC, 0), ALLMASK, 0,
                   p.color_written ? p.color_reg : U_ZERO, 0, 0, 1);
    }
    if (p.depth_used) {
        uint32_t od = UREG(REG_TYPE_OD, 0);
        emit_arith(&p, A0_MOV, od, CHANBIT(3), 0, rep(p.depth_reg, p.depth_chan), 0, 0, 1);
    }
    return p_finish(&p);
}

/* ------------------------------------------------------------------ */
/* fixed-function texture stages                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t diffuse, specular, current, temp, tex[GMA9_FF_MAX_STAGES];
    int      have_temp;
    int      degraded;
} FF;

static uint32_t ff_arg(P *p, FF *f, uint32_t stage, uint32_t a, const GMA9_FF_STAGE *st)
{
    uint32_t r, sel = a & GMA9_TA_SELECTMASK;
    switch (sel) {
    case GMA9_TA_DIFFUSE:  r = f->diffuse; break;
    case GMA9_TA_CURRENT:  r = f->current; break;
    case GMA9_TA_TEXTURE:
        /* An unbound texture reads as "current" (what drivers commonly do;
         * not verified against the D3D9 reference rasterizer). */
        r = st->TextureBound ? f->tex[stage] : f->current;
        break;
    case GMA9_TA_TFACTOR:  r = const_user(p, GMA9_FPCONST_TFACTOR, 0); break;
    case GMA9_TA_SPECULAR:
        if (!f->specular) f->specular = in_specular(p);
        r = f->specular;
        break;
    case GMA9_TA_TEMP:     r = f->have_temp ? f->temp : U_ZERO; break;
    case GMA9_TA_CONSTANT: r = const_user(p, GMA9_FPCONST_TSS_CONSTANT, (uint8_t)stage); break;
    default:               r = f->current; f->degraded = 1; break;
    }
    if (a & GMA9_TA_ALPHAREPLICATE)
        r = rep(r, SEL_W);
    if (a & GMA9_TA_COMPLEMENT) {
        uint32_t t = get_scratch(p, 0);
        r = emit_arith(p, A0_ADD, t, ALLMASK, 0, U_ONE, neg4(r), 0, 2);
    }
    return r;
}

/* one colour or alpha operation into dst (mask selects rgb or a) */
static void ff_op(P *p, FF *f, uint32_t stage, const GMA9_FF_STAGE *st, uint32_t op,
                  uint32_t a0, uint32_t a1, uint32_t a2, uint32_t dst, uint32_t mask)
{
    uint32_t x0 = 0, x1, x2, t, alpha;
    int need0 = (op == GMA9_TOP_MULTIPLYADD || op == GMA9_TOP_LERP);

    x1 = ff_arg(p, f, stage, a1, st);
    x2 = ff_arg(p, f, stage, a2, st);
    if (need0)
        x0 = ff_arg(p, f, stage, a0, st);

    switch (op) {
    case GMA9_TOP_SELECTARG1: emit_arith(p, A0_MOV, dst, mask, 1, x1, 0, 0, 1); break;
    case GMA9_TOP_SELECTARG2: emit_arith(p, A0_MOV, dst, mask, 1, x2, 0, 0, 1); break;
    case GMA9_TOP_MODULATE:   emit_arith(p, A0_MUL, dst, mask, 1, x1, x2, 0, 2); break;
    case GMA9_TOP_MODULATE2X:
    case GMA9_TOP_MODULATE4X:
        t = get_scratch(p, 0);
        emit_arith(p, A0_MUL, t, ALLMASK, 0, x1, x2, 0, 2);
        emit_arith(p, A0_MUL, dst, mask, 1, t,
                   imm1(p, op == GMA9_TOP_MODULATE2X ? 2.0f : 4.0f), 0, 2);
        break;
    case GMA9_TOP_ADD:        emit_arith(p, A0_ADD, dst, mask, 1, x1, x2, 0, 2); break;
    case GMA9_TOP_ADDSIGNED:
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, x1, x2, 0, 2);
        emit_arith(p, A0_ADD, dst, mask, 1, t, imm1(p, -0.5f), 0, 2);
        break;
    case GMA9_TOP_ADDSIGNED2X:
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, x1, x2, 0, 2);
        emit_arith(p, A0_MAD, dst, mask, 1, t, imm1(p, 2.0f), neg4(U_ONE), 3);
        break;
    case GMA9_TOP_SUBTRACT:   emit_arith(p, A0_ADD, dst, mask, 1, x1, neg4(x2), 0, 2); break;
    case GMA9_TOP_ADDSMOOTH:  /* x1 + x2*(1-x1) */
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, U_ONE, neg4(x1), 0, 2);
        emit_arith(p, A0_MAD, dst, mask, 1, x2, t, x1, 3);
        break;
    case GMA9_TOP_BLENDDIFFUSEALPHA:
    case GMA9_TOP_BLENDTEXTUREALPHA:
    case GMA9_TOP_BLENDFACTORALPHA:
    case GMA9_TOP_BLENDCURRENTALPHA:
        if (op == GMA9_TOP_BLENDDIFFUSEALPHA) alpha = f->diffuse;
        else if (op == GMA9_TOP_BLENDTEXTUREALPHA) alpha = st->TextureBound ? f->tex[stage] : f->current;
        else if (op == GMA9_TOP_BLENDFACTORALPHA) alpha = const_user(p, GMA9_FPCONST_TFACTOR, 0);
        else alpha = f->current;
        /* x1*a + x2*(1-a) = a*(x1-x2) + x2 */
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, x1, neg4(x2), 0, 2);
        emit_arith(p, A0_MAD, dst, mask, 1, rep(alpha, SEL_W), t, x2, 3);
        break;
    case GMA9_TOP_BLENDTEXTUREALPHAPM: /* x1 + x2*(1-tex.a) */
        alpha = st->TextureBound ? f->tex[stage] : f->current;
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, U_ONE, neg4(rep(alpha, SEL_W)), 0, 2);
        emit_arith(p, A0_MAD, dst, mask, 1, x2, t, x1, 3);
        break;
    case GMA9_TOP_MODULATEALPHA_ADDCOLOR:   /* x1 + x1.a*x2 */
        emit_arith(p, A0_MAD, dst, mask, 1, rep(x1, SEL_W), x2, x1, 3);
        break;
    case GMA9_TOP_MODULATECOLOR_ADDALPHA:   /* x1*x2 + x1.a */
        emit_arith(p, A0_MAD, dst, mask, 1, x1, x2, rep(x1, SEL_W), 3);
        break;
    case GMA9_TOP_MODULATEINVALPHA_ADDCOLOR:/* (1-x1.a)*x2 + x1 */
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, U_ONE, neg4(rep(x1, SEL_W)), 0, 2);
        emit_arith(p, A0_MAD, dst, mask, 1, t, x2, x1, 3);
        break;
    case GMA9_TOP_MODULATEINVCOLOR_ADDALPHA:/* (1-x1)*x2 + x1.a */
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, U_ONE, neg4(x1), 0, 2);
        emit_arith(p, A0_MAD, dst, mask, 1, t, x2, rep(x1, SEL_W), 3);
        break;
    case GMA9_TOP_DOTPRODUCT3: {            /* 4*dot3(x1-0.5, x2-0.5), all channels */
        uint32_t u = get_scratch(p, 0), v = get_scratch(p, 0);
        emit_arith(p, A0_ADD, u, ALLMASK, 0, x1, imm1(p, -0.5f), 0, 2);
        emit_arith(p, A0_ADD, v, ALLMASK, 0, x2, imm1(p, -0.5f), 0, 2);
        emit_arith(p, A0_DP3, u, ALLMASK, 0, u, v, 0, 2);
        emit_arith(p, A0_MUL, dst, mask, 1, u, imm1(p, 4.0f), 0, 2);
        break;
    }
    case GMA9_TOP_MULTIPLYADD:              /* x0 + x1*x2 */
        emit_arith(p, A0_MAD, dst, mask, 1, x1, x2, x0, 3);
        break;
    case GMA9_TOP_LERP:                     /* x0*x1 + (1-x0)*x2 */
        t = get_scratch(p, 0);
        emit_arith(p, A0_ADD, t, ALLMASK, 0, x1, neg4(x2), 0, 2);
        emit_arith(p, A0_MAD, dst, mask, 1, x0, t, x2, 3);
        break;
    default:    /* PREMODULATE, BUMPENVMAP(LUMINANCE): not supported */
        f->degraded = 1;
        emit_arith(p, A0_MUL, dst, mask, 1, x1, x2, 0, 2);
        break;
    }
}

static int ff_uses_texture(const GMA9_FF_STAGE *st)
{
    uint32_t a[6];
    int i;
    a[0] = st->ColorArg0; a[1] = st->ColorArg1; a[2] = st->ColorArg2;
    a[3] = st->AlphaArg0; a[4] = st->AlphaArg1; a[5] = st->AlphaArg2;
    if (st->ColorOp == GMA9_TOP_BLENDTEXTUREALPHA || st->ColorOp == GMA9_TOP_BLENDTEXTUREALPHAPM ||
        st->AlphaOp == GMA9_TOP_BLENDTEXTUREALPHA || st->AlphaOp == GMA9_TOP_BLENDTEXTUREALPHAPM)
        return 1;
    for (i = 0; i < 6; i++)
        if ((a[i] & GMA9_TA_SELECTMASK) == GMA9_TA_TEXTURE)
            return 1;
    return 0;
}

int gma9_build_ff_ps(const GMA9_FF_STATE *ff, GMA9_FP *out)
{
    P p;
    FF f;
    uint32_t i, nstages = 0;
    char errbuf[96];

    p_init(&p, out, errbuf, sizeof(errbuf));
    p.major = 2;
    p.r_free = 0xFFFEu;     /* everything but R0 */
    memset(&f, 0, sizeof(f));

    f.diffuse = in_diffuse(&p);
    f.current = f.diffuse;

    for (i = 0; i < GMA9_FF_MAX_STAGES; i++) {
        if (ff->Stage[i].ColorOp == GMA9_TOP_DISABLE || ff->Stage[i].ColorOp == 0)
            break;
        nstages++;
    }

    /* all texture loads first: keeps the program in one phase */
    for (i = 0; i < nstages; i++) {
        const GMA9_FF_STAGE *st = &ff->Stage[i];
        uint32_t set = st->TexCoordIndex & 7u, gt, op = T0_TEXLD, sz;
        if (!st->TextureBound || !ff_uses_texture(st))
            continue;
        if ((st->TexCoordIndex & GMA9_TSS_TCI_MASK) != 0)
            f.degraded = 1;  /* texgen is done by the vertex path, if at all */
        gt = st->SamplerType ? st->SamplerType : GMA9_SAMPLER_2D;
        sz = coord_size_for(gt);
        if (st->TextureTransformFlags & GMA9_TTFF_PROJECTED) {
            uint32_t cnt = st->TextureTransformFlags & 0xFFu;
            op = T0_TEXLDP;
            sz = (cnt >= 2 && cnt <= 4) ? cnt : 4;
            out->ProjectedTexMask |= 1u << i;
        }
        use_sampler(&p, i, gt);
        f.tex[i] = get_persistent(&p);
        emit_tex(&p, op, f.tex[i], ALLMASK, i, in_texcoord(&p, set, sz), sz);
        release_scratch(&p);
    }

    for (i = 0; i < nstages && !p.failed; i++) {
        const GMA9_FF_STAGE *st = &ff->Stage[i];
        uint32_t dst, cop = st->ColorOp, aop = st->AlphaOp;

        if (st->ResultArg == GMA9_TA_TEMP) {
            if (!f.have_temp) {
                f.temp = get_persistent(&p);
                f.have_temp = 1;
                emit_arith(&p, A0_MOV, f.temp, ALLMASK, 0, U_ZERO, 0, 0, 1);
            }
            dst = f.temp;
        } else {
            /* stage 0 reads "current" = diffuse; give it its own register */
            if (U_TYPE(f.current) != REG_TYPE_R) {
                uint32_t cur = get_persistent(&p);
                emit_arith(&p, A0_MOV, cur, ALLMASK, 0, f.current, 0, 0, 1);
                f.current = cur;
            }
            dst = f.current;
        }

        if (cop == GMA9_TOP_DOTPRODUCT3) {
            ff_op(&p, &f, i, st, cop, st->ColorArg0, st->ColorArg1, st->ColorArg2, dst, ALLMASK);
        } else {
            ff_op(&p, &f, i, st, cop, st->ColorArg0, st->ColorArg1, st->ColorArg2,
                  dst, CHANBIT(0) | CHANBIT(1) | CHANBIT(2));
            release_scratch(&p);
            if (aop == GMA9_TOP_DISABLE || aop == 0) {
                /* alpha passes through from current */
                if (dst != f.current)
                    emit_arith(&p, A0_MOV, dst, CHANBIT(3), 0, f.current, 0, 0, 1);
            } else {
                ff_op(&p, &f, i, st, aop, st->AlphaArg0, st->AlphaArg1, st->AlphaArg2,
                      dst, CHANBIT(3));
            }
        }
        release_scratch(&p);
    }

    if (ff->SpecularEnable) {
        uint32_t spec = f.specular ? f.specular : in_specular(&p);
        if (U_TYPE(f.current) != REG_TYPE_R) {
            uint32_t cur = get_persistent(&p);
            emit_arith(&p, A0_MOV, cur, ALLMASK, 0, f.current, 0, 0, 1);
            f.current = cur;
        }
        emit_arith(&p, A0_ADD, f.current, CHANBIT(0) | CHANBIT(1) | CHANBIT(2), 1,
                   f.current, spec, 0, 2);
    }
    /* Fog (ff->FogEnable) is left to the fixed fog unit / UMD. */

    emit_arith(&p, A0_MOV, UREG(REG_TYPE_OC, 0), ALLMASK, 0, f.current, 0, 0, 1);
    if (p_finish(&p) < 0) {
        /* cannot really happen with 8 stages; fall back to diffuse */
        P q;
        p_init(&q, out, errbuf, sizeof(errbuf));
        q.major = 2;
        emit_arith(&q, A0_MOV, UREG(REG_TYPE_OC, 0), ALLMASK, 0, in_diffuse(&q), 0, 0, 1);
        p_finish(&q);
        return 1;
    }
    return f.degraded ? 1 : 0;
}

/*
 * umd_draw.c - draw calls.
 *
 * The 915 has no vertex engine, so all vertex work runs here on the CPU
 * and the hardware gets screen-space vertices inline (PRIM3D_INLINE), as
 * Mesa's i915 driver does with its draw module:
 *
 *   fetch -> vertex shader (gma9_run_vs) or fixed-function T&L
 *         -> clip against a guard band -> cull -> fill mode / depth bias
 *         -> viewport -> hardware vertex (layout from umd_emit.c)
 *
 * Everything reaches the hardware as TRILIST / LINELIST / POINTLIST.
 * The rasteriser does no culling (S4_CULLMODE_NONE); flat shading is done
 * by copying the provoking vertex's colours, and two-sided stencil by
 * sending clockwise and counter-clockwise triangles as two passes.
 *
 * References (read, not copied): Mesa src/gallium/auxiliary/draw/
 * (draw_pipe_clip.c, draw_pipe_cull.c, draw_pipe_offset.c) for the
 * clipping and offset maths; the D3D9 fixed-function lighting equations
 * from the public DirectX 9 documentation ("Mathematics of Lighting").
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include "gma9umd.h"
#include <stdio.h>
#include "i915_reg.h"
#include <math.h>

#define NSLOT           GMA9_VSOUT_COUNT
#define MAX_RANGE       (1u << 22)      /* vertices transformed per draw */
#define MAX_POLY        (3 + 6)         /* triangle clipped by 6 planes */

typedef float VOUT[NSLOT][4];

/* ------------------------------------------------------------------ */
/* Output buckets: [back-facing][tri, line, point]                     */
/* ------------------------------------------------------------------ */
enum { KIND_TRI = 0, KIND_LINE, KIND_POINT, KIND_COUNT };

typedef struct {
    UINT *d;
    UINT  n, cap;   /* dwords */
} BUCKET;

typedef struct {
    BUCKET b[2][KIND_COUNT];
} DRAWCTX;

static BOOL bucket_reserve(BUCKET *b, UINT dwords)
{
    UINT *p, nc;
    if (b->n + dwords <= b->cap)
        return TRUE;
    nc = b->cap ? b->cap * 2 : 4096;
    while (nc < b->n + dwords)
        nc *= 2;
    p = (UINT *)realloc(b->d, nc * sizeof(UINT));
    if (!p)
        return FALSE;
    b->d = p;
    b->cap = nc;
    return TRUE;
}

void gma9_draw_free(GMA9_DEVICE *dev)
{
    DRAWCTX *c = (DRAWCTX *)dev->DrawCtx;
    UINT i, k;
    if (c) {
        for (i = 0; i < 2; i++)
            for (k = 0; k < KIND_COUNT; k++)
                free(c->b[i][k].d);
        free(c);
        dev->DrawCtx = NULL;
    }
    free(dev->VtxScratch);
    dev->VtxScratch = NULL;
    free(dev->Clip);
    dev->Clip = NULL;
    dev->VtxScratchCount = 0;
}

static BOOL scratch_reserve(GMA9_DEVICE *dev, UINT count)
{
    float *v;
    BYTE *c;
    if (count <= dev->VtxScratchCount)
        return TRUE;
    v = (float *)realloc(dev->VtxScratch, (size_t)count * sizeof(VOUT));
    if (!v)
        return FALSE;
    dev->VtxScratch = v;
    c = (BYTE *)realloc(dev->Clip, count);
    if (!c)
        return FALSE;
    dev->Clip = c;
    dev->VtxScratchCount = count;
    return TRUE;
}

#define VO(dev, i) ((float (*)[4])((dev)->VtxScratch + (size_t)(i) * NSLOT * 4))

/* ------------------------------------------------------------------ */
/* Vertex fetch                                                        */
/* ------------------------------------------------------------------ */
static float half_to_float(USHORT h)
{
    UINT s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    float f;
    if (e == 0)
        f = (float)m / 16777216.0f;                 /* 2^-24 */
    else if (e == 31)
        f = 65504.0f;                               /* no inf/nan in D3D9 decls */
    else
        f = (float)ldexp(1.0 + m / 1024.0, (int)e - 15);
    return s ? -f : f;
}

static float snorm(int v, float max)
{
    float f = v / max;
    return f < -1.0f ? -1.0f : f;
}

static int sext10(UINT v)
{
    return (v & 0x200) ? (int)v - 0x400 : (int)v;
}

/* Bytes read by each D3DDECLTYPE (0 = unsupported). */
static UINT decl_size(UINT t)
{
    static const BYTE sz[] = { 4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8 };
    return t < sizeof(sz) ? sz[t] : 0;
}

static UINT decl_components(UINT t)
{
    static const BYTE nc[] = { 1, 2, 3, 4, 4, 4, 2, 4, 4, 2, 4, 2, 4, 3, 3, 2, 4 };
    return t < sizeof(nc) ? nc[t] : 4;
}

static void decode(UINT type, const BYTE *p, float o[4])
{
    const float *pf = (const float *)p;
    const SHORT *ps = (const SHORT *)p;
    const USHORT *pu = (const USHORT *)p;
    UINT d;
    o[0] = 0.0f; o[1] = 0.0f; o[2] = 0.0f; o[3] = 1.0f;
    switch (type) {
    case D3DDECLTYPE_FLOAT4: o[3] = pf[3]; /* fall through */
    case D3DDECLTYPE_FLOAT3: o[2] = pf[2]; /* fall through */
    case D3DDECLTYPE_FLOAT2: o[1] = pf[1]; /* fall through */
    case D3DDECLTYPE_FLOAT1: o[0] = pf[0]; break;
    case D3DDECLTYPE_D3DCOLOR:
        memcpy(&d, p, 4);
        o[0] = ((d >> 16) & 255) / 255.0f;
        o[1] = ((d >> 8) & 255) / 255.0f;
        o[2] = (d & 255) / 255.0f;
        o[3] = (d >> 24) / 255.0f;
        break;
    case D3DDECLTYPE_UBYTE4:
        o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = p[3];
        break;
    case D3DDECLTYPE_UBYTE4N:
        o[0] = p[0] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[2] / 255.0f; o[3] = p[3] / 255.0f;
        break;
    case D3DDECLTYPE_SHORT4: o[2] = ps[2]; o[3] = ps[3]; /* fall through */
    case D3DDECLTYPE_SHORT2: o[0] = ps[0]; o[1] = ps[1]; break;
    case D3DDECLTYPE_SHORT4N:
        o[2] = snorm(ps[2], 32767.0f); o[3] = snorm(ps[3], 32767.0f);
        /* fall through */
    case D3DDECLTYPE_SHORT2N:
        o[0] = snorm(ps[0], 32767.0f); o[1] = snorm(ps[1], 32767.0f);
        break;
    case D3DDECLTYPE_USHORT4N:
        o[2] = pu[2] / 65535.0f; o[3] = pu[3] / 65535.0f;
        /* fall through */
    case D3DDECLTYPE_USHORT2N:
        o[0] = pu[0] / 65535.0f; o[1] = pu[1] / 65535.0f;
        break;
    case D3DDECLTYPE_UDEC3:
        memcpy(&d, p, 4);
        o[0] = (float)(d & 0x3FF); o[1] = (float)((d >> 10) & 0x3FF); o[2] = (float)((d >> 20) & 0x3FF);
        break;
    case D3DDECLTYPE_DEC3N:
        memcpy(&d, p, 4);
        o[0] = snorm(sext10(d & 0x3FF), 511.0f);
        o[1] = snorm(sext10((d >> 10) & 0x3FF), 511.0f);
        o[2] = snorm(sext10((d >> 20) & 0x3FF), 511.0f);
        break;
    case D3DDECLTYPE_FLOAT16_4:
        o[2] = half_to_float(pu[2]); o[3] = half_to_float(pu[3]);
        /* fall through */
    case D3DDECLTYPE_FLOAT16_2:
        o[0] = half_to_float(pu[0]); o[1] = half_to_float(pu[1]);
        break;
    default:
        break;
    }
}

/* Fixed-function input registers */
enum { FF_POS = 0, FF_NORMAL, FF_D0, FF_D1, FF_PSIZE, FF_T0, FF_COUNT = FF_T0 + 8 };
#define NREG ((FF_COUNT > GMA9_VS_MAX_INPUTS) ? FF_COUNT : GMA9_VS_MAX_INPUTS)

typedef struct {
    const BYTE *base;   /* stream start incl. stream offset and element offset */
    UINT  limit;        /* bytes readable from base at index 0, ~0 = unknown */
    UINT  stride;
    BOOL  instanced;
    UINT  type;
    UINT  reg;
} FETCH;

typedef struct {
    UINT    n;
    FETCH   f[GMA9_MAX_DECL_ELEMS];
    UINT    present;        /* FF: 1 << FF_* */
    UINT    texComps[8];    /* FF: components in TEXCOORDn */
    BOOL    pretransformed;
    BOOL    useVs;
} FETCHSET;

static int ff_reg(UINT usage, UINT idx)
{
    switch (usage) {
    case D3DDECLUSAGE_POSITION:  return idx == 0 ? FF_POS : -1;
    case D3DDECLUSAGE_POSITIONT: return idx == 0 ? FF_POS : -1;
    case D3DDECLUSAGE_NORMAL:    return idx == 0 ? FF_NORMAL : -1;
    case D3DDECLUSAGE_COLOR:     return idx == 0 ? FF_D0 : (idx == 1 ? FF_D1 : -1);
    case D3DDECLUSAGE_PSIZE:     return idx == 0 ? FF_PSIZE : -1;
    case D3DDECLUSAGE_TEXCOORD:  return idx < 8 ? (int)(FF_T0 + idx) : -1;
    default:                     return -1;
    }
}

static int vs_reg(const GMA9_VS *vs, UINT usage, UINT idx)
{
    UINT i;
    for (i = 0; i < vs->NumInputs && i < GMA9_VS_MAX_INPUTS; i++)
        if (vs->Inputs[i].Usage == usage && vs->Inputs[i].UsageIndex == idx)
            return vs->Inputs[i].Reg < GMA9_VS_MAX_INPUTS ? (int)vs->Inputs[i].Reg : -1;
    /* POSITIONT feeding a shader's position input */
    if (usage == D3DDECLUSAGE_POSITIONT)
        return vs_reg(vs, D3DDECLUSAGE_POSITION, idx);
    return -1;
}

static BOOL build_fetch(GMA9_DEVICE *dev, UINT stream0Extra, FETCHSET *fs)
{
    const GMA9_DECL *d = dev->Decl;
    UINT i;

    memset(fs, 0, sizeof(*fs));
    if (!d)
        return FALSE;
    fs->pretransformed = d->PreTransformed;
    fs->useVs = dev->Vs != NULL && !d->PreTransformed;
    for (i = 0; i < d->NumElems; i++) {
        const D3DDDIVERTEXELEMENT *e = &d->Elems[i];
        const GMA9_STREAM *s;
        const BYTE *base;
        UINT limit = ~0u, off;
        int reg;
        FETCH *f;

        if (e->Stream >= GMA9_MAX_STREAMS || e->Type == D3DDECLTYPE_UNUSED || !decl_size(e->Type))
            continue;
        if (e->Method != D3DDECLMETHOD_DEFAULT)
            GMA9_LOG_ONCE(("vertex declaration method %u ignored", e->Method));
        reg = fs->useVs ? vs_reg(&dev->Vs->Vs, e->Usage, e->UsageIndex)
                        : ff_reg(e->Usage, e->UsageIndex);
        if (reg < 0)
            continue;
        s = &dev->Streams[e->Stream];
        off = s->Offset + e->Offset + (e->Stream == 0 ? stream0Extra : 0);
        if (s->pUm) {
            base = s->pUm;
        } else if (s->Res && s->Res->Sub && s->Res->Sub[0].pSysMem) {
            base = s->Res->Sub[0].pSysMem;
            limit = s->Res->Width;
        } else {
            continue;   /* nothing bound: the input keeps its default */
        }
        f = &fs->f[fs->n++];
        f->base = base + off;
        f->limit = (limit == ~0u) ? ~0u : (limit > off ? limit - off : 0);
        f->stride = s->Stride;
        f->instanced = (s->Divider & 0x40000000u) != 0;   /* D3DSTREAMSOURCE_INSTANCEDATA */
        f->type = e->Type;
        f->reg = (UINT)reg;
        if (!fs->useVs) {
            fs->present |= 1u << reg;
            if (reg >= FF_T0)
                fs->texComps[reg - FF_T0] = decl_components(e->Type);
        }
    }
    return TRUE;
}

static void fetch_vertex(const FETCHSET *fs, UINT index, float in[NREG][4])
{
    UINT i, k;
    for (k = 0; k < NREG; k++) {
        in[k][0] = in[k][1] = in[k][2] = 0.0f;
        in[k][3] = 1.0f;
    }
    for (i = 0; i < fs->n; i++) {
        const FETCH *f = &fs->f[i];
        UINT at = (f->instanced ? 0 : index) * f->stride;
        if (f->limit != ~0u && (at > f->limit || f->limit - at < decl_size(f->type)))
            continue;   /* out of the buffer: leave the default */
        decode(f->type, f->base + at, in[f->reg]);
    }
}

/* ------------------------------------------------------------------ */
/* Fixed-function transform and lighting                               */
/* ------------------------------------------------------------------ */
typedef struct {
    float wv[16], wvp[16];
    BOOL  lighting, normal;
    float ambient[4];
    UINT  srcDiff, srcAmb, srcSpec, srcEmis;  /* D3DMCS_* */
    BOOL  specular, localViewer, normalize;
    UINT  nLights;
    struct {
        UINT  type;
        float diff[4], spec[4], amb[4];
        float pos[3], dir[3];   /* view space; dir points away from the light */
        float range, att0, att1, att2, cosTheta, cosPhi, falloff;
    } L[GMA9_MAX_LIGHTS];
    BOOL  texXf[8];         /* set n uses a transform */
    float tex[8][16];
} FFSETUP;

static void mat_mul(const float *a, const float *b, float *r)
{
    UINT i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] +
                           a[i * 4 + 2] * b[2 * 4 + j] + a[i * 4 + 3] * b[3 * 4 + j];
}

/* row vector * matrix */
static void xform4(const float *v, const float *m, float *o)
{
    UINT j;
    for (j = 0; j < 4; j++)
        o[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
}

static void xform_dir(const float *v, const float *m, float *o)
{
    UINT j;
    for (j = 0; j < 3; j++)
        o[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j];
}

static float dot3(const float *a, const float *b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void norm3(float *v)
{
    float l = dot3(v, v);
    if (l > 0.0f) {
        l = 1.0f / (float)sqrt(l);
        v[0] *= l; v[1] *= l; v[2] *= l;
    }
}

static void unpack_color(DWORD c, float *v)
{
    v[0] = ((c >> 16) & 255) / 255.0f;
    v[1] = ((c >> 8) & 255) / 255.0f;
    v[2] = (c & 255) / 255.0f;
    v[3] = (c >> 24) / 255.0f;
}

static void cv(const D3DCOLORVALUE *c, float *v)
{
    v[0] = c->r; v[1] = c->g; v[2] = c->b; v[3] = c->a;
}

static void ff_setup(GMA9_DEVICE *dev, const FETCHSET *fs, FFSETUP *ff)
{
    const DWORD *rs = dev->Rs;
    float view[16], tmp[16];
    UINT i, n;

    memset(ff, 0, sizeof(*ff));
    memcpy(view, &dev->View, 64);
    mat_mul((const float *)&dev->World, view, ff->wv);
    mat_mul(ff->wv, (const float *)&dev->Proj, ff->wvp);

    /* without a normal D3D still lights: ambient and emissive only */
    ff->lighting = rs[D3DDDIRS_LIGHTING] != 0;
    ff->normal = (fs->present & (1u << FF_NORMAL)) != 0;
    unpack_color(rs[D3DDDIRS_AMBIENT], ff->ambient);
    if (rs[D3DDDIRS_COLORVERTEX]) {
        ff->srcDiff = rs[D3DDDIRS_DIFFUSEMATERIALSOURCE];
        ff->srcAmb = rs[D3DDDIRS_AMBIENTMATERIALSOURCE];
        ff->srcSpec = rs[D3DDDIRS_SPECULARMATERIALSOURCE];
        ff->srcEmis = rs[D3DDDIRS_EMISSIVEMATERIALSOURCE];
    }
    ff->specular = rs[D3DDDIRS_SPECULARENABLE] != 0;
    ff->localViewer = rs[D3DDDIRS_LOCALVIEWER] != 0;
    ff->normalize = TRUE;   /* always normalised: cheap and safer than D3D's default */

    n = 0;
    for (i = 0; i < GMA9_MAX_LIGHTS && ff->lighting; i++) {
        const D3DDDI_LIGHT *l = &dev->Light[i];
        float p[4], half;
        if (!dev->LightEnabled[i])
            continue;
        ff->L[n].type = l->Type;
        cv(&l->Diffuse, ff->L[n].diff);
        cv(&l->Specular, ff->L[n].spec);
        cv(&l->Ambient, ff->L[n].amb);
        p[0] = l->Position.x; p[1] = l->Position.y; p[2] = l->Position.z; p[3] = 1.0f;
        xform4(p, view, tmp);
        ff->L[n].pos[0] = tmp[0]; ff->L[n].pos[1] = tmp[1]; ff->L[n].pos[2] = tmp[2];
        p[0] = l->Direction.x; p[1] = l->Direction.y; p[2] = l->Direction.z;
        xform_dir(p, view, ff->L[n].dir);
        norm3(ff->L[n].dir);
        ff->L[n].range = l->Range;
        ff->L[n].att0 = l->Attenuation0;
        ff->L[n].att1 = l->Attenuation1;
        ff->L[n].att2 = l->Attenuation2;
        half = l->Theta * 0.5f;
        ff->L[n].cosTheta = (float)cos(half);
        half = l->Phi * 0.5f;
        ff->L[n].cosPhi = (float)cos(half);
        ff->L[n].falloff = l->Falloff;
        n++;
    }
    ff->nLights = n;

    /* Texture transforms apply to the set a stage reads (first stage wins). */
    for (i = 0; i < 8; i++) {
        DWORD flags = dev->Tss[i][D3DDDITSS_TEXTURETRANSFORMFLAGS] & 0xFF;
        UINT set = dev->Tss[i][D3DDDITSS_TEXCOORDINDEX] & 7;
        if (dev->Tss[i][D3DDDITSS_COLOROP] == D3DTOP_DISABLE)
            break;
        if (flags == D3DTTFF_DISABLE || ff->texXf[set])
            continue;
        if ((dev->Tss[i][D3DDDITSS_TEXCOORDINDEX] & 0xFFFF0000u) != 0)
            GMA9_LOG_ONCE(("texture coordinate generation is not supported"));
        ff->texXf[set] = TRUE;
        memcpy(ff->tex[set], &dev->TexXf[i], 64);
    }
}

static void mat_color(UINT src, const float *mat, const float in[NREG][4], UINT present, float *o)
{
    if (src == D3DMCS_COLOR1 && (present & (1u << FF_D0)))
        memcpy(o, in[FF_D0], 16);
    else if (src == D3DMCS_COLOR2 && (present & (1u << FF_D1)))
        memcpy(o, in[FF_D1], 16);
    else
        memcpy(o, mat, 16);
}

static void ff_vertex(GMA9_DEVICE *dev, const FFSETUP *ff, const FETCHSET *fs,
                      float in[NREG][4], VOUT out)
{
    UINT i, k;

    for (i = 0; i < NSLOT; i++) {
        out[i][0] = out[i][1] = out[i][2] = 0.0f;
        out[i][3] = 1.0f;
    }
    out[GMA9_VSOUT_FOG][0] = (fs->present & (1u << FF_D1)) ? in[FF_D1][3] : 1.0f;

    if (fs->pretransformed) {
        /* x, y, z, rhw in screen space; the draw code skips clipping */
        memcpy(out[GMA9_VSOUT_POS], in[FF_POS], 16);
    } else {
        in[FF_POS][3] = 1.0f;
        xform4(in[FF_POS], ff->wvp, out[GMA9_VSOUT_POS]);
    }

    if (!fs->pretransformed && ff->lighting) {
        const D3DDDIARG_SETMATERIAL *m = &dev->Material;
        float md[4], ma[4], ms[4], me[4], N[3], P[4], V[3];
        float acc[3], dif[3], spc[3];
        mat_color(ff->srcDiff, &m->Diffuse.r, in, fs->present, md);
        mat_color(ff->srcAmb, &m->Ambient.r, in, fs->present, ma);
        mat_color(ff->srcSpec, &m->Specular.r, in, fs->present, ms);
        mat_color(ff->srcEmis, &m->Emissive.r, in, fs->present, me);
        xform4(in[FF_POS], ff->wv, P);
        N[0] = N[1] = N[2] = 0.0f;
        if (ff->normal) {
            /* TODO: inverse-transpose for non-uniform scaling */
            xform_dir(in[FF_NORMAL], ff->wv, N);
            if (ff->normalize)
                norm3(N);
        }
        /* V: unit vector from the vertex towards the eye. UNTESTED: the
         * non-local viewer uses the -z axis of D3D's left-handed view space. */
        if (ff->localViewer) {
            V[0] = -P[0]; V[1] = -P[1]; V[2] = -P[2];
            norm3(V);
        } else {
            V[0] = 0.0f; V[1] = 0.0f; V[2] = -1.0f;
        }
        for (k = 0; k < 3; k++) {
            acc[k] = ff->ambient[k] * ma[k];
            dif[k] = 0.0f;
            spc[k] = 0.0f;
        }
        for (i = 0; i < ff->nLights; i++) {
            float Ld[3], att = 1.0f, ndl, d2, d;
            if (ff->L[i].type == D3DLIGHT_DIRECTIONAL) {
                Ld[0] = -ff->L[i].dir[0]; Ld[1] = -ff->L[i].dir[1]; Ld[2] = -ff->L[i].dir[2];
            } else {
                Ld[0] = ff->L[i].pos[0] - P[0];
                Ld[1] = ff->L[i].pos[1] - P[1];
                Ld[2] = ff->L[i].pos[2] - P[2];
                d2 = dot3(Ld, Ld);
                d = (float)sqrt(d2);
                if (d > ff->L[i].range)
                    continue;
                if (d > 0.0f) {
                    Ld[0] /= d; Ld[1] /= d; Ld[2] /= d;
                }
                att = ff->L[i].att0 + ff->L[i].att1 * d + ff->L[i].att2 * d2;
                att = att > 0.0f ? 1.0f / att : 1.0f;
                if (ff->L[i].type == D3DLIGHT_SPOT) {
                    float rho = -dot3(Ld, ff->L[i].dir);
                    if (rho <= ff->L[i].cosPhi)
                        continue;
                    if (rho < ff->L[i].cosTheta) {
                        float t = (rho - ff->L[i].cosPhi) / (ff->L[i].cosTheta - ff->L[i].cosPhi);
                        att *= (ff->L[i].falloff == 1.0f) ? t : (float)pow(t, ff->L[i].falloff);
                    }
                }
            }
            for (k = 0; k < 3; k++)
                acc[k] += ff->L[i].amb[k] * ma[k] * att;
            ndl = dot3(N, Ld);
            if (ndl <= 0.0f)
                continue;
            for (k = 0; k < 3; k++)
                dif[k] += ff->L[i].diff[k] * ndl * att;
            if (ff->specular) {
                float H[3], ndh;
                H[0] = Ld[0] + V[0];
                H[1] = Ld[1] + V[1];
                H[2] = Ld[2] + V[2];
                norm3(H);
                ndh = dot3(N, H);
                if (ndh > 0.0f && m->Power > 0.0f) {
                    float sp = (float)pow(ndh, m->Power) * att;
                    for (k = 0; k < 3; k++)
                        spc[k] += ff->L[i].spec[k] * sp;
                }
            }
        }
        for (k = 0; k < 3; k++) {
            out[GMA9_VSOUT_D0][k] = me[k] + acc[k] + dif[k] * md[k];
            out[GMA9_VSOUT_D1][k] = spc[k] * ms[k];
        }
        out[GMA9_VSOUT_D0][3] = md[3];
        out[GMA9_VSOUT_D1][3] = ms[3];
    } else {
        if (fs->present & (1u << FF_D0))
            memcpy(out[GMA9_VSOUT_D0], in[FF_D0], 16);
        else
            out[GMA9_VSOUT_D0][0] = out[GMA9_VSOUT_D0][1] = out[GMA9_VSOUT_D0][2] = out[GMA9_VSOUT_D0][3] = 1.0f;
        if (fs->present & (1u << FF_D1))
            memcpy(out[GMA9_VSOUT_D1], in[FF_D1], 16);
        else
            out[GMA9_VSOUT_D1][0] = out[GMA9_VSOUT_D1][1] = out[GMA9_VSOUT_D1][2] = out[GMA9_VSOUT_D1][3] = 0.0f;
    }
    if (fs->present & (1u << FF_PSIZE))
        out[GMA9_VSOUT_PSIZE][0] = in[FF_PSIZE][0];

    for (i = 0; i < 8; i++) {
        float *t = in[FF_T0 + i];
        if (!(fs->present & (1u << (FF_T0 + i))))
            continue;
        if (!fs->pretransformed && ff->texXf[i]) {
            float v[4];
            /* D3D pads the input as (u,1,0,0), (u,v,1,0) or (u,v,w,1)
             * before the texture matrix. */
            v[0] = t[0]; v[1] = 0.0f; v[2] = 0.0f; v[3] = 0.0f;
            switch (fs->texComps[i]) {
            case 1: v[1] = 1.0f; break;
            case 2: v[1] = t[1]; v[2] = 1.0f; break;
            default: v[1] = t[1]; v[2] = t[2]; v[3] = 1.0f; break;
            }
            xform4(v, ff->tex[i], out[GMA9_VSOUT_T0 + i]);
        } else {
            memcpy(out[GMA9_VSOUT_T0 + i], t, 16);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Clipping                                                            */
/* ------------------------------------------------------------------ */
static float plane_dist(const float *p, UINT plane)
{
    switch (plane) {
    case 0: return p[0] + GMA9_GUARDBAND * p[3];
    case 1: return GMA9_GUARDBAND * p[3] - p[0];
    case 2: return p[1] + GMA9_GUARDBAND * p[3];
    case 3: return GMA9_GUARDBAND * p[3] - p[1];
    case 4: return p[2];
    default: return p[3] - p[2];
    }
}

static BYTE clip_code(const float *p)
{
    BYTE c = 0;
    UINT i;
    for (i = 0; i < 6; i++)
        if (plane_dist(p, i) < 0.0f)
            c |= (BYTE)(1u << i);
    return c;
}

static void lerp_vout(const float (*a)[4], const float (*b)[4], float t, VOUT o)
{
    UINT i, k;
    for (i = 0; i < NSLOT; i++)
        for (k = 0; k < 4; k++)
            o[i][k] = a[i][k] + (b[i][k] - a[i][k]) * t;
}

/* Sutherland-Hodgman. in/out hold pointers to vertices; new vertices
 * come from pool. Returns the number of vertices left. */
static UINT clip_poly(const float (**poly)[4], UINT n, BYTE mask, VOUT *pool, UINT *poolUsed)
{
    const float (*tmp[2][MAX_POLY + 1])[4];
    UINT plane, cur = 0, i;

    for (i = 0; i < n; i++)
        tmp[0][i] = poly[i];
    for (plane = 0; plane < 6 && n >= 3; plane++) {
        UINT m = 0;
        if (!(mask & (1u << plane)))
            continue;
        for (i = 0; i < n; i++) {
            const float (*a)[4] = tmp[cur][i];
            const float (*b)[4] = tmp[cur][(i + 1) % n];
            float da = plane_dist(a[0], plane), db = plane_dist(b[0], plane);
            if (da >= 0.0f && m <= MAX_POLY)
                tmp[cur ^ 1][m++] = a;
            if ((da >= 0.0f) != (db >= 0.0f) && m <= MAX_POLY && *poolUsed < 2 * MAX_POLY) {
                float t = da / (da - db);
                lerp_vout(a, b, t, pool[*poolUsed]);
                tmp[cur ^ 1][m++] = (const float (*)[4])pool[(*poolUsed)++];
            }
        }
        cur ^= 1;
        n = m;
    }
    for (i = 0; i < n; i++)
        poly[i] = tmp[cur][i];
    return n;
}

/* ------------------------------------------------------------------ */
/* Screen space and hardware vertices                                  */
/* ------------------------------------------------------------------ */
typedef struct {
    float sx, ox, sy, oy, sz, oz;
    BOOL  pretransformed;
    BOOL  flat;
    const GMA9_VLAYOUT *vl;
} VPXFORM;

static void to_screen(const VPXFORM *x, const float *p, float *s)
{
    if (x->pretransformed) {
        /* TODO(hw): same +0.5 shift as transformed vertices (see umd_emit.c) */
        s[0] = p[0] + 0.5f;
        s[1] = p[1] + 0.5f;
        s[2] = p[2];
        s[3] = p[3];
    } else {
        float rhw = p[3] != 0.0f ? 1.0f / p[3] : 1.0f;
        s[0] = x->ox + p[0] * rhw * x->sx;
        s[1] = x->oy + p[1] * rhw * x->sy;
        s[2] = x->oz + p[2] * rhw * x->sz;
        s[3] = rhw;
    }
}

static UINT pack_color(const float *c)
{
    UINT r, g, b, a;
    float v;
    v = c[0] < 0.0f ? 0.0f : (c[0] > 1.0f ? 1.0f : c[0]); r = (UINT)(v * 255.0f + 0.5f);
    v = c[1] < 0.0f ? 0.0f : (c[1] > 1.0f ? 1.0f : c[1]); g = (UINT)(v * 255.0f + 0.5f);
    v = c[2] < 0.0f ? 0.0f : (c[2] > 1.0f ? 1.0f : c[2]); b = (UINT)(v * 255.0f + 0.5f);
    v = c[3] < 0.0f ? 0.0f : (c[3] > 1.0f ? 1.0f : c[3]); a = (UINT)(v * 255.0f + 0.5f);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

/* flat: vertex whose colours all vertices of the primitive take (or NULL) */
static void put_vertex(BUCKET *b, const VPXFORM *x, const float *scr, const float (*o)[4],
                       const float (*flat)[4], float zbias)
{
    const GMA9_VLAYOUT *vl = x->vl;
    UINT *d = b->d + b->n, i;
    float z = scr[2] + zbias;

    if (zbias != 0.0f)
        z = z < 0.0f ? 0.0f : (z > 1.0f ? 1.0f : z);
    d[0] = gma9_f2dw(scr[0]);
    d[1] = gma9_f2dw(scr[1]);
    d[2] = gma9_f2dw(z);
    d[3] = gma9_f2dw(scr[3]);
    d += 4;
    if (!flat)
        flat = o;
    if (vl->Diffuse)
        *d++ = pack_color(flat[GMA9_VSOUT_D0]);
    if (vl->Specular) {
        UINT spec = pack_color(flat[GMA9_VSOUT_D1]);
        if (vl->VertexFog) {
            /* Keep the fog factor per vertex even for flat RGB. */
            float fog = o[GMA9_VSOUT_FOG][0];
            UINT alpha = !(fog > 0.0f) ? 0u : (fog >= 1.0f ? 255u : (UINT)(fog * 255.0f + 0.5f));
            spec = (spec & 0x00ffffffu) | (alpha << 24);
        }
        *d++ = spec;
    }
    if (vl->Fog)
        *d++ = gma9_f2dw(o[GMA9_VSOUT_FOG][0]);
    for (i = 0; i < 8; i++) {
        if (!vl->TexSize[i])
            continue;
        d[0] = gma9_f2dw(o[GMA9_VSOUT_T0 + i][0]);
        d[1] = gma9_f2dw(o[GMA9_VSOUT_T0 + i][1]);
        d[2] = gma9_f2dw(o[GMA9_VSOUT_T0 + i][2]);
        d[3] = gma9_f2dw(o[GMA9_VSOUT_T0 + i][3]);
        d += 4;
    }
    b->n += vl->Dwords;
}

/* ------------------------------------------------------------------ */
/* Primitive assembly                                                  */
/* ------------------------------------------------------------------ */
typedef struct {
    GMA9_DEVICE *dev;
    DRAWCTX     *ctx;
    VPXFORM        x;
    BOOL         twoSided;
    UINT         cull;          /* D3DCULL_* */
    UINT         fill;          /* D3DFILL_* */
    float        bias, slope;
    BOOL         oom;
} ASM;

static BOOL reserve(ASM *a, BUCKET *b, UINT verts)
{
    if (!bucket_reserve(b, verts * a->x.vl->Dwords)) {
        a->oom = TRUE;
        return FALSE;
    }
    return TRUE;
}

static void emit_point(ASM *a, UINT v)
{
    GMA9_DEVICE *dev = a->dev;
    BUCKET *b = &a->ctx->b[0][KIND_POINT];
    float scr[4];
    if (!a->x.pretransformed && dev->Clip[v])
        return;     /* D3D drops points whose centre is clipped */
    if (!reserve(a, b, 1))
        return;
    to_screen(&a->x, VO(dev, v)[0], scr);
    put_vertex(b, &a->x, scr, (const float (*)[4])VO(dev, v), NULL, 0.0f);
}

static void line_out(ASM *a, BUCKET *b, const float (*p0)[4], const float (*p1)[4], const float (*flat)[4])
{
    float s0[4], s1[4];
    if (!reserve(a, b, 2))
        return;
    to_screen(&a->x, p0[0], s0);
    to_screen(&a->x, p1[0], s1);
    put_vertex(b, &a->x, s0, p0, flat, 0.0f);
    put_vertex(b, &a->x, s1, p1, flat, 0.0f);
}

static void emit_line(ASM *a, UINT v0, UINT v1)
{
    GMA9_DEVICE *dev = a->dev;
    const float (*p0)[4] = (const float (*)[4])VO(dev, v0);
    const float (*p1)[4] = (const float (*)[4])VO(dev, v1);
    const float (*flat)[4] = a->x.flat ? p0 : NULL;
    BYTE c0 = a->x.pretransformed ? 0 : dev->Clip[v0];
    BYTE c1 = a->x.pretransformed ? 0 : dev->Clip[v1];
    VOUT n0, n1;
    UINT plane;
    float t0 = 0.0f, t1 = 1.0f;

    if (c0 & c1)
        return;
    if (c0 | c1) {
        for (plane = 0; plane < 6; plane++) {
            float d0 = plane_dist(p0[0], plane), d1 = plane_dist(p1[0], plane);
            if (d0 < 0.0f && d1 < 0.0f)
                return;
            if (d0 < 0.0f) {
                float t = d0 / (d0 - d1);
                if (t > t0) t0 = t;
            } else if (d1 < 0.0f) {
                float t = d0 / (d0 - d1);
                if (t < t1) t1 = t;
            }
        }
        if (t0 >= t1)
            return;
        lerp_vout(p0, p1, t0, n0);
        lerp_vout(p0, p1, t1, n1);
        line_out(a, &a->ctx->b[0][KIND_LINE], (const float (*)[4])n0, (const float (*)[4])n1, flat);
        return;
    }
    line_out(a, &a->ctx->b[0][KIND_LINE], p0, p1, flat);
}

/* provoking: vertex index whose colours a flat-shaded triangle uses */
static void emit_tri(ASM *a, UINT v0, UINT v1, UINT v2, UINT provoking)
{
    GMA9_DEVICE *dev = a->dev;
    const float (*poly[MAX_POLY + 1])[4];
    const float (*flat)[4];
    VOUT pool[2 * MAX_POLY];
    float scr[MAX_POLY + 1][4], zbias = 0.0f;
    UINT n = 3, used = 0, i, back;
    BOOL cw;
    BYTE c0, c1, c2;
    BUCKET *b;

    poly[0] = (const float (*)[4])VO(dev, v0);
    poly[1] = (const float (*)[4])VO(dev, v1);
    poly[2] = (const float (*)[4])VO(dev, v2);
    flat = a->x.flat ? (const float (*)[4])VO(dev, provoking) : NULL;

    /* orientation */
    if (a->x.pretransformed) {
        const float *p = poly[0][0], *q = poly[1][0], *r = poly[2][0];
        float area = (q[0] - p[0]) * (r[1] - p[1]) - (r[0] - p[0]) * (q[1] - p[1]);
        if (area == 0.0f)
            return;
        cw = area > 0.0f;           /* screen y points down */
    } else {
        /* Homogeneous determinant: its sign gives the orientation of the
         * visible (w > 0) part even when the triangle crosses w = 0. */
        const float *p = poly[0][0], *q = poly[1][0], *r = poly[2][0];
        float det = p[0] * (q[1] * r[3] - r[1] * q[3]) -
                    q[0] * (p[1] * r[3] - r[1] * p[3]) +
                    r[0] * (p[1] * q[3] - q[1] * p[3]);
        if (det == 0.0f)
            return;
        cw = det < 0.0f;            /* clip-space y points up */
    }
    if ((a->cull == D3DCULL_CW && cw) || (a->cull == D3DCULL_CCW && !cw))
        return;
    back = (a->twoSided && !cw) ? 1 : 0;

    if (!a->x.pretransformed) {
        c0 = dev->Clip[v0]; c1 = dev->Clip[v1]; c2 = dev->Clip[v2];
        if (c0 & c1 & c2)
            return;
        if (c0 | c1 | c2)
            n = clip_poly(poly, 3, (BYTE)(c0 | c1 | c2), pool, &used);
        if (n < 3)
            return;
    }
    for (i = 0; i < n; i++)
        to_screen(&a->x, poly[i][0], scr[i]);

    if (a->fill == D3DFILL_POINT) {
        b = &a->ctx->b[back][KIND_POINT];
        if (!reserve(a, b, n))
            return;
        for (i = 0; i < n; i++)
            put_vertex(b, &a->x, scr[i], poly[i], flat, 0.0f);
        return;
    }
    if (a->fill == D3DFILL_WIREFRAME) {
        /* TODO: edges created by clipping are drawn too */
        b = &a->ctx->b[back][KIND_LINE];
        if (!reserve(a, b, 2 * n))
            return;
        for (i = 0; i < n; i++) {
            UINT j = (i + 1) % n;
            put_vertex(b, &a->x, scr[i], poly[i], flat, 0.0f);
            put_vertex(b, &a->x, scr[j], poly[j], flat, 0.0f);
        }
        return;
    }

    if (a->bias != 0.0f || a->slope != 0.0f) {
        /* offset = bias + slope * max(|dz/dx|, |dz/dy|), from the first
         * three screen vertices (Mesa draw_pipe_offset.c does the same) */
        float ex = scr[1][0] - scr[0][0], ey = scr[1][1] - scr[0][1];
        float fx = scr[2][0] - scr[0][0], fy = scr[2][1] - scr[0][1];
        float ez = scr[1][2] - scr[0][2], fz = scr[2][2] - scr[0][2];
        float det = ex * fy - fx * ey, m = 0.0f;
        if (det != 0.0f) {
            float dzdx = (ez * fy - fz * ey) / det;
            float dzdy = (ex * fz - fx * ez) / det;
            dzdx = dzdx < 0.0f ? -dzdx : dzdx;
            dzdy = dzdy < 0.0f ? -dzdy : dzdy;
            m = dzdx > dzdy ? dzdx : dzdy;
        }
        zbias = a->bias + a->slope * m;
    }

    b = &a->ctx->b[back][KIND_TRI];
    if (!reserve(a, b, 3 * (n - 2)))
        return;
    for (i = 1; i + 1 < n; i++) {
        put_vertex(b, &a->x, scr[0], poly[0], flat, zbias);
        put_vertex(b, &a->x, scr[i], poly[i], flat, zbias);
        put_vertex(b, &a->x, scr[i + 1], poly[i + 1], flat, zbias);
    }
}

/* ------------------------------------------------------------------ */
/* Sending buckets to the hardware                                     */
/* ------------------------------------------------------------------ */
static HRESULT send_bucket(GMA9_DEVICE *dev, GMA9_VLAYOUT *vl, BOOL back, UINT prim,
                           UINT vertsPerPrim, const BUCKET *b)
{
    UINT total = vl->Dwords ? b->n / vl->Dwords : 0, done = 0;
    UINT room, maxv;

    if (!total)
        return S_OK;
    room = dev->CmdSizeDw > GMA9_EMIT_MAX_DWORDS + 64 ? dev->CmdSizeDw - GMA9_EMIT_MAX_DWORDS - 64 : 0;
    if (room > 0x10000)
        room = 0x10000;                 /* PRIM3D length field */
    maxv = room / vl->Dwords;
    maxv -= maxv % vertsPerPrim;
    if (!maxv)
        return E_FAIL;
    while (done < total) {
        UINT n = GMA9_MIN(total - done, maxv), dw = n * vl->Dwords;
        GMA9_VLAYOUT check;
        if (!gma9_emit_state(dev, &check, back, dw + 1))
            return E_FAIL;
        gma9_cmd_dword(dev, PRIM3D_INLINE | prim | (dw - 1));
        memcpy(gma9_cmd_ptr(dev), b->d + done * vl->Dwords, dw * 4);
        gma9_cmd_advance(dev, dw);
        done += n;
    }
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Common draw path                                                    */
/* ------------------------------------------------------------------ */
static UINT index_count(D3DPRIMITIVETYPE pt, UINT prims)
{
    switch (pt) {
    case D3DPT_POINTLIST:     return prims;
    case D3DPT_LINELIST:      return prims * 2;
    case D3DPT_LINESTRIP:     return prims + 1;
    case D3DPT_TRIANGLELIST:  return prims * 3;
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN:   return prims + 2;
    default:                  return 0;
    }
}

typedef struct {
    const BYTE *ib;     /* NULL: non-indexed */
    UINT  ibStride;     /* 2 or 4 */
    UINT  first;        /* first vertex (non-indexed) */
    INT   base;         /* added to each index */
} SRC;

static __inline INT src_index(const SRC *s, UINT k)
{
    if (!s->ib)
        return (INT)(s->first + k);
    if (s->ibStride == 4)
        return (INT)((const UINT *)s->ib)[k] + s->base;
    return (INT)((const USHORT *)s->ib)[k] + s->base;
}

static HRESULT draw_common(GMA9_DEVICE *dev, D3DPRIMITIVETYPE pt, UINT prims,
                           const SRC *src, UINT stream0Extra)
{
    const DWORD *rs = dev->Rs;
    FETCHSET fs;
    FFSETUP *ff = NULL;
    GMA9_VS_CONSTS vc;
    const GMA9_FP *fp;
    GMA9_VLAYOUT vl;
    DRAWCTX *ctx;
    ASM a;
    INT lo, hi, idx;
    UINT n, count, k, i, back;
    HRESULT hr = S_OK;
    float in[NREG][4];

    n = index_count(pt, prims);
    if (!n)
        return S_OK;
    /* With Enable3D off the KMD refuses every 3D command, and one refused
     * command loses the whole batch, so draws are dropped here instead. */
    if (!dev->Adapter || !dev->Adapter->Enable3D) {
        GMA9_LOG_ONCE(("draw ignored: 3D is disabled (registry Enable3D=0)"));
        return S_OK;
    }
    if (!dev->Rt || !dev->Decl) {
        GMA9_LOG_ONCE(("draw without render target or declaration skipped"));
        return S_OK;
    }
    if (!build_fetch(dev, stream0Extra, &fs))
        return S_OK;

    /* vertex range actually referenced */
    lo = hi = src_index(src, 0);
    for (k = 1; k < n && src->ib; k++) {
        idx = src_index(src, k);
        if (idx < lo) lo = idx;
        if (idx > hi) hi = idx;
    }
    if (!src->ib)
        hi = lo + (INT)n - 1;
    if (lo < 0 || (UINT)(hi - lo) >= MAX_RANGE) {
        GMA9_LOG_ONCE(("draw with an index range that cannot be processed"));
        return E_INVALIDARG;
    }
    count = (UINT)(hi - lo) + 1;
    if (!scratch_reserve(dev, count))
        return E_OUTOFMEMORY;
    if (!dev->DrawCtx) {
        dev->DrawCtx = calloc(1, sizeof(DRAWCTX));
        if (!dev->DrawCtx)
            return E_OUTOFMEMORY;
    }
    ctx = (DRAWCTX *)dev->DrawCtx;
    for (back = 0; back < 2; back++)
        for (k = 0; k < KIND_COUNT; k++)
            ctx->b[back][k].n = 0;

    /* --- vertex processing --- */
    if (fs.useVs) {
        vc.F = (const float (*)[4])dev->VsConstF;
        vc.I = (const int32_t (*)[4])dev->VsConstI;
        vc.B = (const uint32_t *)dev->VsConstB;
    } else {
        ff = (FFSETUP *)malloc(sizeof(FFSETUP));
        if (!ff)
            return E_OUTOFMEMORY;
        ff_setup(dev, &fs, ff);
    }
    for (i = 0; i < count; i++) {
        float (*o)[4] = VO(dev, i);
        fetch_vertex(&fs, (UINT)lo + i, in);
        if (fs.useVs)
            gma9_run_vs(&dev->Vs->Vs, &vc, (const float (*)[4])in, o);
        else
            ff_vertex(dev, ff, &fs, in, o);
        dev->Clip[i] = fs.pretransformed ? 0 : clip_code(o[GMA9_VSOUT_POS]);
    }
    free(ff);

    /* --- primitive assembly --- */
    fp = gma9_current_fp(dev);
    gma9_vertex_layout(fp, &vl, GMA9_VERTEX_FOG(dev));
    memset(&a, 0, sizeof(a));
    a.dev = dev;
    a.ctx = ctx;
    a.x.vl = &vl;
    a.x.pretransformed = fs.pretransformed;
    a.x.flat = rs[D3DDDIRS_SHADEMODE] == D3DSHADE_FLAT;
    /* TODO(hw): +0.5 maps D3D's integer pixel centres onto the .5
     * centres the OpenGL-style DST_BUF_VARS setup uses (umd_emit.c). */
    a.x.sx = dev->Vp.Width * 0.5f;
    a.x.ox = dev->Vp.X + dev->Vp.Width * 0.5f + 0.5f;
    a.x.sy = -(dev->Vp.Height * 0.5f);
    a.x.oy = dev->Vp.Y + dev->Vp.Height * 0.5f + 0.5f;
    a.x.sz = dev->MaxZ - dev->MinZ;
    a.x.oz = dev->MinZ;
    a.cull = rs[D3DDDIRS_CULLMODE];
    a.fill = rs[D3DDDIRS_FILLMODE];
    a.twoSided = rs[D3DDDIRS_STENCILENABLE] && rs[D3DDDIRS_TWOSIDEDSTENCILMODE] &&
                 dev->Ds && dev->Ds->Format == D3DDDIFMT_D24S8;
    if (dev->Ds) {
        a.bias = gma9_dw2f(rs[D3DDDIRS_DEPTHBIAS]);
        a.slope = gma9_dw2f(rs[D3DDDIRS_SLOPESCALEDEPTHBIAS]);
    }

#define L(k) ((UINT)(src_index(src, (k)) - lo))
    switch (pt) {
    case D3DPT_POINTLIST:
        for (k = 0; k < prims && !a.oom; k++)
            emit_point(&a, L(k));
        break;
    case D3DPT_LINELIST:
        for (k = 0; k < prims && !a.oom; k++)
            emit_line(&a, L(2 * k), L(2 * k + 1));
        break;
    case D3DPT_LINESTRIP:
        for (k = 0; k < prims && !a.oom; k++)
            emit_line(&a, L(k), L(k + 1));
        break;
    case D3DPT_TRIANGLELIST:
        for (k = 0; k < prims && !a.oom; k++)
            emit_tri(&a, L(3 * k), L(3 * k + 1), L(3 * k + 2), L(3 * k));
        break;
    case D3DPT_TRIANGLESTRIP:
        for (k = 0; k < prims && !a.oom; k++) {
            if (k & 1)
                emit_tri(&a, L(k + 1), L(k), L(k + 2), L(k));
            else
                emit_tri(&a, L(k), L(k + 1), L(k + 2), L(k));
        }
        break;
    case D3DPT_TRIANGLEFAN:
        /* D3D9 flat-shades fan triangles with their second vertex */
        for (k = 0; k < prims && !a.oom; k++)
            emit_tri(&a, L(0), L(k + 1), L(k + 2), L(k + 1));
        break;
    default:
        break;
    }
#undef L
    if (a.oom)
        return E_OUTOFMEMORY;

    /* 0.3.10: describe the first draws of each device: shader inputs and
     * the first triangle as sent to the hardware (screen xyzw, texcoords). */
    if (GMA9_UMD_LOG && dev->DrawLogged < 24 && ctx->b[0][KIND_TRI].n >= 3 * vl.Dwords) {
        const UINT *d = ctx->b[0][KIND_TRI].d;
        UINT v, j;
        dev->DrawLogged++;
        gma9_log("draw #%u pt %u prims %u vs %u ps %u fpIn 0x%x dw %u S2 %08x S4 %08x maps 0x%x consts %u",
                 dev->DrawLogged, (UINT)pt, prims, (UINT)fs.useVs, dev->Ps ? 1u : 0u, fp->Inputs,
                 vl.Dwords, vl.S2, vl.S4, fp->SamplerMask, fp->NumConsts);
        for (v = 0; v < 3; v++) {
            char line[300];
            int len = 0;
            line[0] = 0;
            for (j = 0; j < vl.Dwords && j < 16 && len < 260; j++) {
                int w = _snprintf(line + len, sizeof(line) - 1 - len, "%s%.4g", j ? " " : "",
                                  (double)gma9_dw2f(d[v * vl.Dwords + j]));
                if (w < 0)
                    break;
                len += w;
            }
            line[sizeof(line) - 1] = 0;
            gma9_log("  v%u: %s", v, line);
        }
        if (dev->Rt)
            gma9_log("  rt fmt %u %ux%u type %u; tex0 %s fmt %u %ux%u type %u pitch %u",
                     (UINT)dev->Rt->Format, dev->Rt->Width, dev->Rt->Height, dev->Rt->Type,
                     dev->Tex[0] ? "yes" : "none", dev->Tex[0] ? (UINT)dev->Tex[0]->Format : 0,
                     dev->Tex[0] ? dev->Tex[0]->Width : 0, dev->Tex[0] ? dev->Tex[0]->Height : 0,
                     dev->Tex[0] ? dev->Tex[0]->Type : 0, dev->Tex[0] ? dev->Tex[0]->TexPitch : 0);
    }

    /* 0.3.15: the first draws that sample each window-sized texture, with
     * the blend state and the start of the pixel program, to see how DWM
     * composes window contents (they come out washed out). */
    {
        static const void *seen[64];
        static UINT seenN, seenCnt[64], total;
        GMA9_RESOURCE *t0 = dev->Tex[0];
        UINT si;
        if (GMA9_UMD_LOG && t0 && t0->Width >= 128 && t0->Height >= 128 && t0->Width != 1024 && total < 200 &&
            ctx->b[0][KIND_TRI].n >= 3 * vl.Dwords) {
            for (si = 0; si < seenN && seen[si] != t0; si++)
                ;
            if (si == seenN && seenN < 64) {
                seen[seenN] = t0;
                seenCnt[seenN++] = 0;
            }
            if (si < seenN && seenCnt[si] < 10) {
                const UINT *d = ctx->b[0][KIND_TRI].d;
                UINT nv = ctx->b[0][KIND_TRI].n / vl.Dwords, v, j;
                seenCnt[si]++;
                total++;
                gma9_log("wdraw tex %p %ux%u pt %u prims %u fpIn 0x%x dw %u blend %u src %u dst %u op %u sep %u sa %u da %u cwe %x atest %u z %u stencil %u vtx %u",
                         (void *)t0, t0->Width, t0->Height, (UINT)pt, prims, fp->Inputs, vl.Dwords,
                         (UINT)rs[D3DDDIRS_ALPHABLENDENABLE], (UINT)rs[D3DDDIRS_SRCBLEND],
                         (UINT)rs[D3DDDIRS_DESTBLEND], (UINT)rs[D3DDDIRS_BLENDOP],
                         (UINT)rs[D3DDDIRS_SEPARATEALPHABLENDENABLE], (UINT)rs[D3DDDIRS_SRCBLENDALPHA],
                         (UINT)rs[D3DDDIRS_DESTBLENDALPHA], (UINT)rs[D3DDDIRS_COLORWRITEENABLE],
                         (UINT)rs[D3DDDIRS_ALPHATESTENABLE], (UINT)rs[D3DDDIRS_ZENABLE],
                         (UINT)rs[D3DDDIRS_STENCILENABLE], nv);
                {
                    char line[300];
                    int len = 0;
                    line[0] = 0;
                    for (j = 0; j < fp->NumDwords && j < 24 && len < 270; j++) {
                        int w = _snprintf(line + len, sizeof(line) - 1 - len, "%08x ", fp->Program[j]);
                        if (w < 0)
                            break;
                        len += w;
                    }
                    line[sizeof(line) - 1] = 0;
                    gma9_log("  fp %u dw: %s", fp->NumDwords, line);
                }
                if (dev->Decl) {
                    char line[300];
                    int len = 0;
                    line[0] = 0;
                    for (j = 0; j < dev->Decl->NumElems && j < 12 && len < 260; j++) {
                        const D3DDDIVERTEXELEMENT *e = &dev->Decl->Elems[j];
                        int w = _snprintf(line + len, sizeof(line) - 1 - len, "s%u+%u t%u u%u.%u ",
                                          (UINT)e->Stream, (UINT)e->Offset, (UINT)e->Type,
                                          (UINT)e->Usage, (UINT)e->UsageIndex);
                        if (w < 0)
                            break;
                        len += w;
                    }
                    line[sizeof(line) - 1] = 0;
                    gma9_log("  decl stride %u: %s", dev->Streams[0].Stride, line);
                }
                for (v = 0; v < nv && v < 6; v++) {
                    char line[300];
                    int len = 0;
                    line[0] = 0;
                    for (j = 0; j < vl.Dwords && j < 16 && len < 260; j++) {
                        int w = _snprintf(line + len, sizeof(line) - 1 - len, "%s%.4g", j ? " " : "",
                                          (double)gma9_dw2f(d[v * vl.Dwords + j]));
                        if (w < 0)
                            break;
                        len += w;
                    }
                    line[sizeof(line) - 1] = 0;
                    gma9_log("  w%u: %s", v, line);
                }
            }
        }
    }

    /* --- hardware --- */
    for (back = 0; back < 2 && SUCCEEDED(hr); back++) {
        hr = send_bucket(dev, &vl, back, PRIM3D_TRILIST, 3, &ctx->b[back][KIND_TRI]);
        if (SUCCEEDED(hr))
            hr = send_bucket(dev, &vl, back, PRIM3D_LINELIST, 2, &ctx->b[back][KIND_LINE]);
        if (SUCCEEDED(hr))
            hr = send_bucket(dev, &vl, back, PRIM3D_POINTLIST, 1, &ctx->b[back][KIND_POINT]);
    }
    /* A failure here means the state could not be emitted; the runtime
     * cannot do anything useful with it, so it is logged, not returned. */
    if (FAILED(hr))
        GMA9_LOG_ONCE(("draw could not be sent to the hardware"));
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* DDI entry points                                                    */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_DrawPrimitive(HANDLE hDevice, CONST D3DDDIARG_DRAWPRIMITIVE *p, CONST UINT *pFlags)
{
    SRC s;
    (void)pFlags;   /* wireframe edge flags: not used */
    memset(&s, 0, sizeof(s));
    s.first = p->VStart;
    return draw_common(GMA9_DEV(hDevice), p->PrimitiveType, p->PrimitiveCount, &s, 0);
}

/* Vertices start FirstVertexOffset bytes into stream 0.
 * Assumption: other streams are read from vertex 0. */
HRESULT APIENTRY gma9_DrawPrimitive2(HANDLE hDevice, CONST D3DDDIARG_DRAWPRIMITIVE2 *p)
{
    SRC s;
    memset(&s, 0, sizeof(s));
    return draw_common(GMA9_DEV(hDevice), p->PrimitiveType, p->PrimitiveCount, &s, p->FirstVertexOffset);
}

HRESULT APIENTRY gma9_DrawIndexedPrimitive(HANDLE hDevice, CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    const BYTE *ib;
    UINT stride = dev->IbStride == 4 ? 4 : 2, n;
    SRC s;

    if (dev->pIbUm)
        ib = dev->pIbUm;
    else if (dev->IbRes && dev->IbRes->Sub && dev->IbRes->Sub[0].pSysMem)
        ib = dev->IbRes->Sub[0].pSysMem;
    else
        return S_OK;
    n = index_count(p->PrimitiveType, p->PrimitiveCount);
    if (dev->IbRes && !dev->pIbUm &&
        (p->StartIndex > dev->IbRes->Width / stride || n > dev->IbRes->Width / stride - p->StartIndex)) {
        GMA9_LOG_ONCE(("indexed draw reads past the index buffer"));
        return E_INVALIDARG;
    }
    memset(&s, 0, sizeof(s));
    s.ib = ib + (size_t)p->StartIndex * stride;
    s.ibStride = stride;
    s.base = p->BaseVertexIndex;
    return draw_common(dev, p->PrimitiveType, p->PrimitiveCount, &s, 0);
}

/* Indices come with the call; vertices start BaseVertexOffset bytes into
 * stream 0 (DrawIndexedPrimitiveUP). */
HRESULT APIENTRY gma9_DrawIndexedPrimitive2(HANDLE hDevice, CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE2 *p,
                                            UINT dwIndicesSize, CONST VOID *pIndexBuffer, CONST UINT *pFlags)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    SRC s;
    INT extra = p->BaseVertexOffset;
    (void)pFlags;
    if (!pIndexBuffer)
        return S_OK;
    memset(&s, 0, sizeof(s));
    s.ib = (const BYTE *)pIndexBuffer + p->StartIndexOffset;
    s.ibStride = dwIndicesSize == 4 ? 4 : 2;
    s.base = 0;
    if (extra < 0) {
        /* express a negative byte offset as a vertex offset */
        UINT stride = dev->Streams[0].Stride ? dev->Streams[0].Stride : 1;
        s.base = -(INT)(((UINT)(-extra) + stride - 1) / stride);
        extra += (INT)((UINT)(-s.base) * stride);
    }
    return draw_common(dev, p->PrimitiveType, p->PrimitiveCount, &s, (UINT)extra);
}

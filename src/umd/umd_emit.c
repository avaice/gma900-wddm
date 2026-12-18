/*
 * umd_emit.c - Gen3 3D state emission.
 *
 * gma9_emit_state() turns the recorded D3D state into the hardware state
 * blocks, compares them with what this batch already holds and sends only
 * what differs. Nothing survives a batch boundary (HwValid is cleared by
 * gma9_cmd_flush), as in Mesa's i915 driver.
 *
 * Packet layouts and emission order follow Mesa (read, not copied):
 *   src/gallium/drivers/i915/i915_state_emit.c   (invariant state, LIS,
 *       MAP/SAMPLER/constant packets, draw rect)
 *   src/gallium/drivers/i915/i915_state_sampler.c (MS3/MS4/SS2-4)
 *   src/gallium/drivers/i915/i915_state_static.c  (DST_BUF_VARS)
 *   src/gallium/drivers/i915/i915_state_derived.c (vertex layout)
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include "gma9umd.h"
#include "i915_reg.h"

/* ------------------------------------------------------------------ */
/* D3D -> Gen3 enums                                                   */
/* ------------------------------------------------------------------ */
static UINT cmp_func(DWORD d3d)
{
    /* D3DCMP_NEVER..GREATEREQUAL = 1..7 equal COMPAREFUNC_*; ALWAYS = 8 */
    return (d3d >= 1 && d3d <= 7) ? d3d : COMPAREFUNC_ALWAYS;
}

static UINT stencil_op(DWORD d3d)
{
    switch (d3d) {
    case D3DSTENCILOP_ZERO:    return STENCILOP_ZERO;
    case D3DSTENCILOP_REPLACE: return STENCILOP_REPLACE;
    case D3DSTENCILOP_INCRSAT: return STENCILOP_INCRSAT;
    case D3DSTENCILOP_DECRSAT: return STENCILOP_DECRSAT;
    case D3DSTENCILOP_INVERT:  return STENCILOP_INVERT;
    case D3DSTENCILOP_INCR:    return STENCILOP_INCR;
    case D3DSTENCILOP_DECR:    return STENCILOP_DECR;
    default:                   return STENCILOP_KEEP;
    }
}

/* D3DBLEND_ZERO..SRCALPHASAT (1..11) equal BLENDFACT_ZERO..SRC_ALPHA_SATURATE.
 * noDstAlpha: the render target has no alpha channel, so destination alpha
 * reads as 1 (the hardware would read the X byte). */
static UINT blend_fact(DWORD d3d, BOOL noDstAlpha)
{
    UINT f;
    switch (d3d) {
    case D3DBLEND_BLENDFACTOR:    f = BLENDFACT_CONST_COLOR; break;
    case D3DBLEND_INVBLENDFACTOR: f = BLENDFACT_INV_CONST_COLOR; break;
    default:
        f = (d3d >= 1 && d3d <= 11) ? d3d : BLENDFACT_ONE;
        break;
    }
    if (noDstAlpha) {
        if (f == BLENDFACT_DST_ALPHA)
            f = BLENDFACT_ONE;
        else if (f == BLENDFACT_INV_DST_ALPHA)
            f = BLENDFACT_ZERO;
        else if (f == BLENDFACT_SRC_ALPHA_SATURATE)
            f = BLENDFACT_ZERO;     /* min(As, 1 - 1) */
    }
    return f;
}

/* D3DBLEND_BOTHSRCALPHA / BOTHINVSRCALPHA set both factors. */
static void blend_pair(DWORD src, DWORD dst, BOOL noDstAlpha, UINT *s, UINT *d)
{
    if (src == D3DBLEND_BOTHSRCALPHA) {
        *s = BLENDFACT_SRC_ALPHA;
        *d = BLENDFACT_INV_SRC_ALPHA;
    } else if (src == D3DBLEND_BOTHINVSRCALPHA) {
        *s = BLENDFACT_INV_SRC_ALPHA;
        *d = BLENDFACT_SRC_ALPHA;
    } else {
        *s = blend_fact(src, noDstAlpha);
        *d = blend_fact(dst, noDstAlpha);
    }
}

static UINT blend_func(DWORD d3d)
{
    /* D3DBLENDOP_ADD..MAX = 1..5 -> BLENDFUNC_ADD..MAX = 0..4 */
    return (d3d >= 1 && d3d <= 5) ? d3d - 1 : BLENDFUNC_ADD;
}

static UINT addr_mode(DWORD d3d)
{
    switch (d3d) {
    case D3DTADDRESS_MIRROR:     return TEXCOORDMODE_MIRROR;
    case D3DTADDRESS_CLAMP:      return TEXCOORDMODE_CLAMP_EDGE;
    case D3DTADDRESS_BORDER:     return TEXCOORDMODE_CLAMP_BORDER;
    case D3DTADDRESS_MIRRORONCE: return TEXCOORDMODE_MIRROR_ONCE;
    default:                     return TEXCOORDMODE_WRAP;
    }
}

static UINT filter(DWORD d3d)
{
    switch (d3d) {
    case D3DTEXF_LINEAR:      return FILTER_LINEAR;
    case D3DTEXF_ANISOTROPIC: return FILTER_ANISOTROPIC;
    default:                  return FILTER_NEAREST;
    }
}

static BOOL fmt_has_alpha(D3DDDIFORMAT f)
{
    return f == D3DDDIFMT_A8R8G8B8 || f == D3DDDIFMT_A1R5G5B5 || f == D3DDDIFMT_A4R4G4B4;
}

static void color_to_float(DWORD c, float v[4])
{
    v[0] = ((c >> 16) & 255) / 255.0f;
    v[1] = ((c >> 8) & 255) / 255.0f;
    v[2] = (c & 255) / 255.0f;
    v[3] = (c >> 24) / 255.0f;
}

/* ------------------------------------------------------------------ */
/* Program selection                                                   */
/* ------------------------------------------------------------------ */
static UINT sampler_type(const GMA9_RESOURCE *r)
{
    if (!r)
        return GMA9_SAMPLER_NONE;
    if (r->Flags.CubeMap)
        return GMA9_SAMPLER_CUBE;
    if (r->Flags.Volume)
        return GMA9_SAMPLER_VOLUME;
    return GMA9_SAMPLER_2D;
}

const GMA9_FP *gma9_current_fp(GMA9_DEVICE *dev)
{
    GMA9_FF_STATE key;
    UINT i;

    if (dev->Ps)
        return &dev->Ps->Fp;

    memset(&key, 0, sizeof(key));
    for (i = 0; i < GMA9_FF_MAX_STAGES; i++) {
        const DWORD *t = dev->Tss[i];
        GMA9_FF_STAGE *s = &key.Stage[i];
        s->ColorOp = t[D3DDDITSS_COLOROP];
        s->ColorArg0 = t[D3DDDITSS_COLORARG0];
        s->ColorArg1 = t[D3DDDITSS_COLORARG1];
        s->ColorArg2 = t[D3DDDITSS_COLORARG2];
        s->AlphaOp = t[D3DDDITSS_ALPHAOP];
        s->AlphaArg0 = t[D3DDDITSS_ALPHAARG0];
        s->AlphaArg1 = t[D3DDDITSS_ALPHAARG1];
        s->AlphaArg2 = t[D3DDDITSS_ALPHAARG2];
        s->ResultArg = t[D3DDDITSS_RESULTARG];
        s->TexCoordIndex = t[D3DDDITSS_TEXCOORDINDEX];
        s->TextureTransformFlags = t[D3DDDITSS_TEXTURETRANSFORMFLAGS];
        s->TextureBound = dev->Tex[i] != NULL;
        s->SamplerType = sampler_type(dev->Tex[i]);
        if (s->ColorOp == D3DTOP_DISABLE)
            break;      /* later stages do not matter; keep the key stable */
    }
    key.SpecularEnable = dev->Rs[D3DDDIRS_SPECULARENABLE] ? 1 : 0;
    key.FogEnable = 0;  /* Vertex fog uses the fixed fog unit. */

    if (!dev->FfValid || memcmp(&key, &dev->FfKey, sizeof(key)) != 0) {
        if (gma9_build_ff_ps(&key, &dev->FfFp) != 0)
            GMA9_LOG_ONCE(("fixed-function stage setup degraded (unsupported op)"));
        dev->FfKey = key;
        dev->FfValid = TRUE;
        dev->FfSerial = ++dev->NextSerial;
    }
    return &dev->FfFp;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */
static GMA9_RESOURCE *dummy_texture(GMA9_DEVICE *dev)
{
    D3DDDIARG_CREATERESOURCE cr;
    D3DDDI_SURFACEINFO si;
    RECT rc;

    if (dev->DummyTex)
        return dev->DummyTex;
    memset(&cr, 0, sizeof(cr));
    memset(&si, 0, sizeof(si));
    si.Width = 4;
    si.Height = 4;
    si.Depth = 1;
    cr.Format = D3DDDIFMT_A8R8G8B8;
    cr.Pool = D3DDDIPOOL_VIDEOMEMORY;
    cr.pSurfList = &si;
    cr.SurfCount = 1;
    cr.MipLevels = 1;
    cr.Flags.Texture = 1;
    cr.hResource = NULL;
    if (FAILED(gma9_CreateResource((HANDLE)dev, &cr)))
        return NULL;
    dev->DummyTex = GMA9_RES(cr.hResource);
    rc.left = 0; rc.top = 0; rc.right = 4; rc.bottom = 4;
    /* D3D samples an unbound stage as (0, 0, 0, 1) */
    gma9_ColorFillRect(dev, dev->DummyTex, 0, &rc, 0xFF000000u, TRUE, TRUE);
    return dev->DummyTex;
}

static UINT sub_offset(const GMA9_RESOURCE *r, UINT sub)
{
    return r->Sub[sub].Offset;
}

/* ------------------------------------------------------------------ */
/* State computation                                                   */
/* ------------------------------------------------------------------ */
void gma9_vertex_layout(const GMA9_FP *fp, GMA9_VLAYOUT *vl, BOOL vertexFog)
{
    UINT i;

    memset(vl, 0, sizeof(*vl));
    vl->S4 = S4_VFMT_XYZW;
    vl->Dwords = 4;
    if (fp->Inputs & GMA9_FP_IN_DIFFUSE) {
        vl->Diffuse = TRUE;
        vl->S4 |= S4_VFMT_COLOR;
        vl->Dwords++;
    }
    vl->VertexFog = vertexFog;
    if (vertexFog || (fp->Inputs & GMA9_FP_IN_SPECULAR)) {
        vl->Specular = TRUE;
        vl->S4 |= S4_VFMT_SPEC_FOG;
        vl->Dwords++;
    }
    if (fp->Inputs & GMA9_FP_IN_FOG) {
        vl->Fog = TRUE;
        vl->S4 |= S4_VFMT_FOG_PARAM;
        vl->Dwords++;
    }
    /* Texture coordinates always go as 4 floats, as Mesa does; missing
     * components are filled with D3D defaults by the vertex builder. */
    vl->S2 = 0;
    for (i = 0; i < 8; i++) {
        if (fp->Inputs & GMA9_FP_IN_TEX(i)) {
            vl->TexSize[i] = 4;
            vl->S2 |= S2_TEXCOORD_FMT(i, TEXCOORDFMT_4D);
            vl->Dwords += 4;
        } else {
            vl->S2 |= S2_TEXCOORD_FMT(i, (UINT)TEXCOORDFMT_NOT_PRESENT);
        }
    }
}

static void compute_hw(GMA9_DEVICE *dev, const GMA9_FP *fp, const GMA9_VLAYOUT *vl,
                       BOOL backStencil, GMA9_HWSTATE *hw)
{
    const DWORD *rs = dev->Rs;
    GMA9_RESOURCE *rt = dev->Rt, *ds = dev->Ds;
    const GMA9_SUBRES *rsub = &rt->Sub[dev->RtSub];
    BOOL noDstAlpha = !fmt_has_alpha(rt->Format);
    BOOL hasStencil = ds && (ds->Format == D3DDDIFMT_D24S8);
    UINT i, ps;
    float psize;
    RECT sc;

    memset(hw, 0, sizeof(*hw));

    /* --- LIS S1/S2/S4 --- */
    hw->S1 = (vl->Dwords << 24) | (vl->Dwords << 16);
    hw->S2 = vl->S2;
    /* 0.3.14: S3 holds per-texcoord "wrap shortest" and "perspective
     * disable" bits. It was never loaded, so whatever the VBIOS or an
     * earlier context left there applied: with wrap-shortest set, a
     * coordinate going 0 -> 1 across a triangle is interpolated the
     * short way round, which mirrors and skews window contents along
     * the quad's diagonal. Program it from D3DRS_WRAP0..7 (normally 0). */
    hw->S3 = 0;
    for (i = 0; i < 8; i++) {
        DWORD w = rs[128 + i];      /* D3DRS_WRAP0..WRAP7 */
        if (w & 1) hw->S3 |= 1u << (i * 4 + 3);    /* U -> TCX */
        if (w & 2) hw->S3 |= 1u << (i * 4 + 2);    /* V -> TCY */
        if (w & 4) hw->S3 |= 1u << (i * 4 + 1);    /* W -> TCZ */
    }
    hw->S7 = 0;                     /* global depth offset: none */
    psize = gma9_dw2f(rs[D3DDDIRS_POINTSIZE]);
    ps = psize < 1.0f ? 1 : (psize > 255.0f ? 255 : (UINT)(psize + 0.5f));
    hw->S4 = vl->S4 | S4_CULLMODE_NONE | S4_LINE_WIDTH_ONE |
             ((ps << S4_POINT_WIDTH_SHIFT) & S4_POINT_WIDTH_MASK);
    /* Culling, fill mode and flat shading are done on the CPU. */

    if (vl->VertexFog) {
        hw->S5 |= S5_FOG_ENABLE;
        hw->FogColor = rs[D3DDDIRS_FOGCOLOR] & 0x00ffffffu;
    }
    /* --- S5: colour mask, stencil, dither --- */
    if (!(rs[D3DDDIRS_COLORWRITEENABLE] & 1)) hw->S5 |= S5_WRITEDISABLE_RED;
    if (!(rs[D3DDDIRS_COLORWRITEENABLE] & 2)) hw->S5 |= S5_WRITEDISABLE_GREEN;
    if (!(rs[D3DDDIRS_COLORWRITEENABLE] & 4)) hw->S5 |= S5_WRITEDISABLE_BLUE;
    if (!(rs[D3DDDIRS_COLORWRITEENABLE] & 8)) hw->S5 |= S5_WRITEDISABLE_ALPHA;
    if (rs[D3DDDIRS_DITHERENABLE])
        hw->S5 |= S5_COLOR_DITHER_ENABLE;
    if (rs[D3DDDIRS_STENCILENABLE] && hasStencil) {
        DWORD f = backStencil ? rs[D3DDDIRS_CCW_STENCILFUNC] : rs[D3DDDIRS_STENCILFUNC];
        DWORD sf = backStencil ? rs[D3DDDIRS_CCW_STENCILFAIL] : rs[D3DDDIRS_STENCILFAIL];
        DWORD zf = backStencil ? rs[D3DDDIRS_CCW_STENCILZFAIL] : rs[D3DDDIRS_STENCILZFAIL];
        DWORD zp = backStencil ? rs[D3DDDIRS_CCW_STENCILPASS] : rs[D3DDDIRS_STENCILPASS];
        hw->S5 |= S5_STENCIL_TEST_ENABLE | S5_STENCIL_WRITE_ENABLE |
                  ((rs[D3DDDIRS_STENCILREF] & 0xFF) << S5_STENCIL_REF_SHIFT) |
                  (cmp_func(f) << S5_STENCIL_TEST_FUNC_SHIFT) |
                  (stencil_op(sf) << S5_STENCIL_FAIL_SHIFT) |
                  (stencil_op(zf) << S5_STENCIL_PASS_Z_FAIL_SHIFT) |
                  (stencil_op(zp) << S5_STENCIL_PASS_Z_PASS_SHIFT);
    }
    hw->Modes4 = _3DSTATE_MODES_4_CMD | ENABLE_LOGIC_OP_FUNC | LOGIC_OP_FUNC(LOGICOP_COPY) |
                 ENABLE_STENCIL_TEST_MASK | STENCIL_TEST_MASK(rs[D3DDDIRS_STENCILMASK]) |
                 ENABLE_STENCIL_WRITE_MASK | STENCIL_WRITE_MASK(rs[D3DDDIRS_STENCILWRITEMASK]);

    /* --- S6: alpha test, depth, blend --- */
    if (rs[D3DDDIRS_ALPHATESTENABLE])
        hw->S6 |= S6_ALPHA_TEST_ENABLE | (cmp_func(rs[D3DDDIRS_ALPHAFUNC]) << S6_ALPHA_TEST_FUNC_SHIFT) |
                  ((rs[D3DDDIRS_ALPHAREF] & 0xFF) << S6_ALPHA_REF_SHIFT);
    if (ds && rs[D3DDDIRS_ZENABLE]) {
        hw->S6 |= S6_DEPTH_TEST_ENABLE | (cmp_func(rs[D3DDDIRS_ZFUNC]) << S6_DEPTH_TEST_FUNC_SHIFT);
        if (rs[D3DDDIRS_ZWRITEENABLE])
            hw->S6 |= S6_DEPTH_WRITE_ENABLE;
    }
    if (rs[D3DDDIRS_ALPHABLENDENABLE]) {
        UINT s, d;
        blend_pair(rs[D3DDDIRS_SRCBLEND], rs[D3DDDIRS_DESTBLEND], noDstAlpha, &s, &d);
        hw->S6 |= S6_CBUF_BLEND_ENABLE | (blend_func(rs[D3DDDIRS_BLENDOP]) << S6_CBUF_BLEND_FUNC_SHIFT) |
                  (s << S6_CBUF_SRC_BLEND_FACT_SHIFT) | (d << S6_CBUF_DST_BLEND_FACT_SHIFT);
    }
    hw->S6 |= S6_COLOR_WRITE_ENABLE | (2 << S6_TRISTRIP_PV_SHIFT);

    hw->Iab = _3DSTATE_INDEPENDENT_ALPHA_BLEND_CMD | IAB_MODIFY_ENABLE | IAB_MODIFY_FUNC |
              IAB_MODIFY_SRC_FACTOR | IAB_MODIFY_DST_FACTOR;
    if (rs[D3DDDIRS_ALPHABLENDENABLE] && rs[D3DDDIRS_SEPARATEALPHABLENDENABLE]) {
        UINT s, d;
        blend_pair(rs[D3DDDIRS_SRCBLENDALPHA], rs[D3DDDIRS_DESTBLENDALPHA], noDstAlpha, &s, &d);
        hw->Iab |= IAB_ENABLE | (blend_func(rs[D3DDDIRS_BLENDOPALPHA]) << IAB_FUNC_SHIFT) |
                   (s << IAB_SRC_FACTOR_SHIFT) | (d << IAB_DST_FACTOR_SHIFT);
    }
    hw->BlendColor = rs[D3DDDIRS_BLENDFACTOR];

    /* --- scissor: viewport, intersected with the D3D scissor ---
     * Geometry is clipped on the CPU against a guard band, so the scissor
     * is what keeps pixels inside the viewport. */
    sc.left = (LONG)dev->Vp.X;
    sc.top = (LONG)dev->Vp.Y;
    sc.right = (LONG)(dev->Vp.X + dev->Vp.Width);
    sc.bottom = (LONG)(dev->Vp.Y + dev->Vp.Height);
    if (rs[D3DDDIRS_SCISSORTESTENABLE]) {
        if (sc.left < dev->Scissor.left) sc.left = dev->Scissor.left;
        if (sc.top < dev->Scissor.top) sc.top = dev->Scissor.top;
        if (sc.right > dev->Scissor.right) sc.right = dev->Scissor.right;
        if (sc.bottom > dev->Scissor.bottom) sc.bottom = dev->Scissor.bottom;
    }
    if (sc.left < 0) sc.left = 0;
    if (sc.top < 0) sc.top = 0;
    if (sc.right > (LONG)rsub->Width) sc.right = (LONG)rsub->Width;
    if (sc.bottom > (LONG)rsub->Height) sc.bottom = (LONG)rsub->Height;
    hw->ScissorEnable = 1;
    if (sc.right <= sc.left || sc.bottom <= sc.top) {
        /* empty: the draw code skips the primitives */
        sc.left = sc.top = 0;
        sc.right = sc.bottom = 1;
    }
    hw->ScissorRect[0] = ((UINT)sc.top << 16) | (UINT)sc.left;
    hw->ScissorRect[1] = ((UINT)(sc.bottom - 1) << 16) | (UINT)(sc.right - 1);

    /* --- buffers --- */
    hw->ColorRes = rt;
    hw->ColorSub = dev->RtSub;
    hw->DepthRes = ds;
    hw->DepthSub = 0;
    /* TODO(hw): Mesa's OGL conventions with a .5 origin bias; the D3D
     * pixel centre is matched by the +0.5 the vertex code adds. */
    hw->DstBufVars = DSTORG_HORT_BIAS(0x8) | DSTORG_VERT_BIAS(0x8) |
                     LOD_PRECLAMP_OGL | TEX_DEFAULT_COLOR_OGL |
                     (rt->Fmt->ColorBuf & ~0x80000000u) |
                     (ds ? (ds->Fmt->DepthBuf & ~0x80000000u) : DEPTH_FRMT_16_FIXED);
    /* Restrict gamma conversion to the two advertised colour targets. */
    if (rs[D3DDDIRS_SRGBWRITEENABLE] &&
        (rt->Format == D3DDDIFMT_A8R8G8B8 || rt->Format == D3DDDIFMT_X8R8G8B8))
        hw->DstBufVars |= LINEAR_GAMMA_BLEND_32BPP;
    hw->DrawRect[0] = rsub->Width;
    hw->DrawRect[1] = rsub->Height;

    /* --- maps and samplers --- */
    for (i = 0; i < GMA9_HW_SAMPLERS; i++) {
        GMA9_RESOURCE *t;
        const DWORD *ts = dev->Tss[i];
        UINT levels, maxlod, minf, magf, mipf, ss2, ss3, lodBias, minLod;
        float bias;
        if (!(fp->SamplerMask & (1u << i)))
            continue;
        t = dev->Tex[i];
        if (!t || t->CpuOnly || !t->NumAllocs || !t->Fmt->Map3)
            t = dev->DummyTex;
        if (!t)
            continue;
        hw->MapMask |= 1u << i;
        hw->NumMaps++;
        hw->MapRes[i] = t;
        levels = t->MipLevels;
        hw->Ms3[i] = ((t->Height - 1) << MS3_HEIGHT_SHIFT) | ((t->Width - 1) << MS3_WIDTH_SHIFT) |
                     t->Fmt->Map3;
        mipf = (levels > 1) ? (ts[D3DDDITSS_MIPFILTER] == D3DTEXF_NONE ? MIPFILTER_NONE :
                               ts[D3DDDITSS_MIPFILTER] == D3DTEXF_POINT ? MIPFILTER_NEAREST :
                               MIPFILTER_LINEAR)
                            : MIPFILTER_NONE;
        /* MAX_LOD is in quarter levels; 0 is bumped to 1 so the hardware
         * still picks between min and mag filter (Mesa does the same). */
        maxlod = (mipf == MIPFILTER_NONE) ? 0 : (levels - 1) * 4;
        if (maxlod == 0)
            maxlod = 1;
        hw->Ms4[i] = (((t->TexPitch / 4) - 1) << MS4_PITCH_SHIFT) | MS4_CUBE_FACE_ENA_MASK |
                     (maxlod << MS4_MAX_LOD_SHIFT) |
                     ((t->Flags.Volume ? t->Depth - 1 : 0) << MS4_VOLUME_DEPTH_SHIFT);

        minf = filter(ts[D3DDDITSS_MINFILTER]);
        magf = filter(ts[D3DDDITSS_MAGFILTER]);
        bias = gma9_dw2f(ts[D3DDDITSS_MIPMAPLODBIAS]) * 16.0f;
        if (bias < -256.0f) bias = -256.0f;
        if (bias > 255.0f) bias = 255.0f;
        lodBias = ((UINT)(int)bias) & 0x1FF;
        ss2 = (mipf << SS2_MIP_FILTER_SHIFT) | (magf << SS2_MAG_FILTER_SHIFT) |
              (minf << SS2_MIN_FILTER_SHIFT) | (lodBias << SS2_LOD_BIAS_SHIFT);
        if ((minf == FILTER_ANISOTROPIC || magf == FILTER_ANISOTROPIC) && ts[D3DDDITSS_MAXANISOTROPY] > 2)
            ss2 |= SS2_MAX_ANISO_4;
        if (ts[D3DDDITSS_SRGBTEXTURE])
            ss2 |= SS2_REVERSE_GAMMA_ENABLE;       /* UNTESTED */
        minLod = GMA9_MIN(ts[D3DDDITSS_MAXMIPLEVEL], levels - 1) * 16;
        if (t->Flags.CubeMap) {
            ss3 = (TEXCOORDMODE_CUBE << SS3_TCX_ADDR_MODE_SHIFT) |
                  (TEXCOORDMODE_CUBE << SS3_TCY_ADDR_MODE_SHIFT) |
                  (TEXCOORDMODE_CUBE << SS3_TCZ_ADDR_MODE_SHIFT);
        } else {
            ss3 = (addr_mode(ts[D3DDDITSS_ADDRESSU]) << SS3_TCX_ADDR_MODE_SHIFT) |
                  (addr_mode(ts[D3DDDITSS_ADDRESSV]) << SS3_TCY_ADDR_MODE_SHIFT) |
                  (addr_mode(ts[D3DDDITSS_ADDRESSW]) << SS3_TCZ_ADDR_MODE_SHIFT);
        }
        ss3 |= SS3_NORMALIZED_COORDS | (i << SS3_TEXTUREMAP_INDEX_SHIFT) |
               ((minLod << SS3_MIN_LOD_SHIFT) & SS3_MIN_LOD_MASK);
        hw->SamplerMask |= 1u << i;
        hw->Ss[i][0] = ss2;
        hw->Ss[i][1] = ss3;
        hw->Ss[i][2] = ts[D3DDDITSS_BORDERCOLOR];  /* ARGB, as Mesa packs it */
    }

    /* --- constants --- */
    hw->NumConsts = fp->NumConsts;
    for (i = 0; i < fp->NumConsts && i < GMA9_FP_MAX_CONSTANTS; i++) {
        const GMA9_FP_CONST *c = &fp->Consts[i];
        float *v = hw->Consts[i];
        switch (c->Source) {
        case GMA9_FPCONST_PSCONST:
            if (c->Index < GMA9_MAX_PS_CONST_F)
                memcpy(v, dev->PsConstF[c->Index], 16);
            break;
        case GMA9_FPCONST_IMMEDIATE:
            memcpy(v, c->Value, 16);
            break;
        case GMA9_FPCONST_TFACTOR:
            color_to_float(rs[D3DDDIRS_TEXTUREFACTOR], v);
            break;
        case GMA9_FPCONST_TSS_CONSTANT:
            if (c->Index < GMA9_MAX_SAMPLERS)
                color_to_float(dev->Tss[c->Index][D3DDDITSS_CONSTANT], v);
            break;
        case GMA9_FPCONST_TEXBEM:
            if (c->Index < GMA9_MAX_SAMPLERS) {
                v[0] = gma9_dw2f(dev->Tss[c->Index][D3DDDITSS_BUMPENVMAT00]);
                v[1] = gma9_dw2f(dev->Tss[c->Index][D3DDDITSS_BUMPENVMAT01]);
                v[2] = gma9_dw2f(dev->Tss[c->Index][D3DDDITSS_BUMPENVMAT10]);
                v[3] = gma9_dw2f(dev->Tss[c->Index][D3DDDITSS_BUMPENVMAT11]);
            }
            break;
        default:
            break;
        }
    }

    hw->Program = fp;
    hw->ProgramSerial = dev->Ps ? dev->Ps->Serial : dev->FfSerial;
}

/* ------------------------------------------------------------------ */
/* Emission                                                            */
/* ------------------------------------------------------------------ */
static void emit_invariant(GMA9_DEVICE *dev)
{
    gma9_cmd_dword(dev, _3DSTATE_AA_CMD | AA_LINE_ECAAR_WIDTH_ENABLE | AA_LINE_ECAAR_WIDTH_1_0 |
                        AA_LINE_REGION_WIDTH_ENABLE | AA_LINE_REGION_WIDTH_1_0);
    gma9_cmd_dword(dev, _3DSTATE_DFLT_DIFFUSE_CMD);
    gma9_cmd_dword(dev, 0);
    gma9_cmd_dword(dev, _3DSTATE_DFLT_SPEC_CMD);
    gma9_cmd_dword(dev, 0);
    gma9_cmd_dword(dev, _3DSTATE_DFLT_Z_CMD);
    gma9_cmd_dword(dev, 0);
    gma9_cmd_dword(dev, _3DSTATE_COORD_SET_BINDINGS | CSB_TCB(0, 0) | CSB_TCB(1, 1) | CSB_TCB(2, 2) |
                        CSB_TCB(3, 3) | CSB_TCB(4, 4) | CSB_TCB(5, 5) | CSB_TCB(6, 6) | CSB_TCB(7, 7));
    gma9_cmd_dword(dev, _3DSTATE_RASTER_RULES_CMD | ENABLE_POINT_RASTER_RULE | OGL_POINT_RASTER_RULE |
                        ENABLE_LINE_STRIP_PROVOKE_VRTX | ENABLE_TRI_FAN_PROVOKE_VRTX |
                        LINE_STRIP_PROVOKE_VRTX(1) | TRI_FAN_PROVOKE_VRTX(2) |
                        ENABLE_TEXKILL_3D_4D | TEXKILL_4D);
    gma9_cmd_dword(dev, _3DSTATE_DEPTH_SUBRECT_DISABLE);
    gma9_cmd_dword(dev, _3DSTATE_LOAD_INDIRECT | 0);
    gma9_cmd_dword(dev, 0);
    /* hardware two-sided stencil off: done as two passes on the CPU side */
    gma9_cmd_dword(dev, _3DSTATE_BACKFACE_STENCIL_OPS | BFO_ENABLE_STENCIL_TWO_SIDE);
    /* Polygon stipple is never set by D3D; make sure a pattern left from
     * power-on or the VBIOS cannot mask every other pixel. */
    gma9_cmd_dword(dev, _3DSTATE_STIPPLE);
    gma9_cmd_dword(dev, 0);
}

static void emit_buffer(GMA9_DEVICE *dev, UINT id, GMA9_RESOURCE *r, UINT sub)
{
    gma9_cmd_dword(dev, _3DSTATE_BUF_INFO_CMD);
    gma9_cmd_dword(dev, id | BUF_3D_PITCH(r->Sub[sub].Pitch));
    /* TODO(hw): base alignment needed by the render target is not
     * documented here; levels and cube faces start on 64-byte rows. */
    gma9_cmd_reloc(dev, gma9_sub_alloc(r, sub), sub_offset(r, sub), TRUE);
}

const GMA9_FP *gma9_emit_state(GMA9_DEVICE *dev, GMA9_VLAYOUT *vl, BOOL backStencil, UINT extraDwords)
{
    const GMA9_FP *fp;
    GMA9_HWSTATE hw, *old = &dev->Hw;
    BOOL all;
    UINT i;

    if (!dev->Rt || dev->Rt->CpuOnly || !dev->Rt->Fmt->ColorBuf) {
        GMA9_LOG_ONCE(("draw without a usable render target"));
        return NULL;
    }
    if (dev->Ds && (dev->Ds->CpuOnly || !dev->Ds->Fmt->DepthBuf))
        dev->Ds = NULL;

    fp = gma9_current_fp(dev);
    for (i = 0; i < GMA9_HW_SAMPLERS; i++)
        if ((fp->SamplerMask & (1u << i)) &&
            (!dev->Tex[i] || dev->Tex[i]->CpuOnly || !dev->Tex[i]->Fmt->Map3))
            dummy_texture(dev);     /* before the reservation: it may flush */

    if (!gma9_cmd_space(dev, GMA9_EMIT_MAX_DWORDS + 4 + extraDwords,
                        GMA9_EMIT_MAX_PATCHES + 1, GMA9_EMIT_MAX_PATCHES + 1))
        return NULL;
    gma9_cmd_engine(dev, GMA9_ENGINE_3D);   /* MI_FLUSH (+map cache) if needed */
    if (dev->NeedMapFlush) {
        gma9_cmd_flush_caches(dev, TRUE);
        dev->NeedMapFlush = FALSE;
    }

    gma9_vertex_layout(fp, vl, GMA9_VERTEX_FOG(dev));
    compute_hw(dev, fp, vl, backStencil, &hw);
    all = !dev->HwValid;

    if (all)
        emit_invariant(dev);

    if (vl->VertexFog) {
        BOOL startFog = all || !(old->S5 & S5_FOG_ENABLE);
        if (startFog) {
            gma9_cmd_dword(dev, _3DSTATE_FOG_MODE_CMD);
            gma9_cmd_dword(dev, FMC1_FOGFUNC_MODIFY_ENABLE | FMC1_FOGFUNC_VERTEX);
            gma9_cmd_dword(dev, 0);
            gma9_cmd_dword(dev, 0);
        }
        if (startFog || old->FogColor != hw.FogColor)
            gma9_cmd_dword(dev, _3DSTATE_FOG_COLOR_CMD | hw.FogColor);
    }

    /* immediate state */
    {
        UINT bits = 0, n = 0;
        if (all || hw.S1 != old->S1) { bits |= I1_LOAD_S(1); n++; }
        if (all || hw.S2 != old->S2) { bits |= I1_LOAD_S(2); n++; }
        if (all || hw.S3 != old->S3) { bits |= I1_LOAD_S(3); n++; }
        if (all || hw.S4 != old->S4) { bits |= I1_LOAD_S(4); n++; }
        if (all || hw.S5 != old->S5) { bits |= I1_LOAD_S(5); n++; }
        if (all || hw.S6 != old->S6) { bits |= I1_LOAD_S(6); n++; }
        if (all || hw.S7 != old->S7) { bits |= I1_LOAD_S(7); n++; }
        if (n) {
            gma9_cmd_dword(dev, _3DSTATE_LOAD_STATE_IMMEDIATE_1 | bits | (n - 1));
            if (bits & I1_LOAD_S(1)) gma9_cmd_dword(dev, hw.S1);
            if (bits & I1_LOAD_S(2)) gma9_cmd_dword(dev, hw.S2);
            if (bits & I1_LOAD_S(3)) gma9_cmd_dword(dev, hw.S3);
            if (bits & I1_LOAD_S(4)) gma9_cmd_dword(dev, hw.S4);
            if (bits & I1_LOAD_S(5)) gma9_cmd_dword(dev, hw.S5);
            if (bits & I1_LOAD_S(6)) gma9_cmd_dword(dev, hw.S6);
            if (bits & I1_LOAD_S(7)) gma9_cmd_dword(dev, hw.S7);
        }
    }

    /* dynamic state */
    if (all || hw.Modes4 != old->Modes4)
        gma9_cmd_dword(dev, hw.Modes4);
    if (all || hw.Iab != old->Iab)
        gma9_cmd_dword(dev, hw.Iab);
    if (all || hw.BlendColor != old->BlendColor) {
        gma9_cmd_dword(dev, _3DSTATE_CONST_BLEND_COLOR_CMD);
        gma9_cmd_dword(dev, hw.BlendColor);
    }
    if (all || hw.ScissorEnable != old->ScissorEnable)
        gma9_cmd_dword(dev, _3DSTATE_SCISSOR_ENABLE_CMD |
                            (hw.ScissorEnable ? ENABLE_SCISSOR_RECT : DISABLE_SCISSOR_RECT));
    if (all || memcmp(hw.ScissorRect, old->ScissorRect, sizeof(hw.ScissorRect))) {
        gma9_cmd_dword(dev, _3DSTATE_SCISSOR_RECT_0_CMD);
        gma9_cmd_dword(dev, hw.ScissorRect[0]);
        gma9_cmd_dword(dev, hw.ScissorRect[1]);
    }

    /* static state: buffers */
    if (all || hw.ColorRes != old->ColorRes || hw.ColorSub != old->ColorSub)
        emit_buffer(dev, BUF_3D_ID_COLOR_BACK, hw.ColorRes, hw.ColorSub);
    if (hw.DepthRes && (all || hw.DepthRes != old->DepthRes))
        emit_buffer(dev, BUF_3D_ID_DEPTH, hw.DepthRes, 0);
    if (all || hw.DstBufVars != old->DstBufVars) {
        gma9_cmd_dword(dev, _3DSTATE_DST_BUF_VARS_CMD);
        gma9_cmd_dword(dev, hw.DstBufVars);
    }
    if (all || memcmp(hw.DrawRect, old->DrawRect, sizeof(hw.DrawRect))) {
        gma9_cmd_dword(dev, _3DSTATE_DRAW_RECT_CMD);
        gma9_cmd_dword(dev, DRAW_RECT_DIS_DEPTH_OFS);
        gma9_cmd_dword(dev, 0);
        gma9_cmd_dword(dev, ((hw.DrawRect[1] - 1) << 16) | (hw.DrawRect[0] - 1));
        gma9_cmd_dword(dev, 0);
    }

    /* maps */
    if (hw.MapMask && (all || hw.MapMask != old->MapMask ||
                       memcmp(hw.MapRes, old->MapRes, sizeof(hw.MapRes)) ||
                       memcmp(hw.Ms3, old->Ms3, sizeof(hw.Ms3)) ||
                       memcmp(hw.Ms4, old->Ms4, sizeof(hw.Ms4)))) {
        gma9_cmd_dword(dev, _3DSTATE_MAP_STATE | (3 * hw.NumMaps));
        gma9_cmd_dword(dev, hw.MapMask);
        for (i = 0; i < GMA9_HW_SAMPLERS; i++) {
            if (!(hw.MapMask & (1u << i)))
                continue;
            gma9_cmd_reloc(dev, &hw.MapRes[i]->Allocs[0], 0, FALSE);
            gma9_cmd_dword(dev, hw.Ms3[i]);
            gma9_cmd_dword(dev, hw.Ms4[i]);
        }
    }
    if (hw.SamplerMask && (all || hw.SamplerMask != old->SamplerMask ||
                           memcmp(hw.Ss, old->Ss, sizeof(hw.Ss)))) {
        UINT nr = 0;
        for (i = 0; i < GMA9_HW_SAMPLERS; i++)
            if (hw.SamplerMask & (1u << i))
                nr++;
        gma9_cmd_dword(dev, _3DSTATE_SAMPLER_STATE | (3 * nr));
        gma9_cmd_dword(dev, hw.SamplerMask);
        for (i = 0; i < GMA9_HW_SAMPLERS; i++) {
            if (!(hw.SamplerMask & (1u << i)))
                continue;
            gma9_cmd_dword(dev, hw.Ss[i][0]);
            gma9_cmd_dword(dev, hw.Ss[i][1]);
            gma9_cmd_dword(dev, hw.Ss[i][2]);
        }
    }

    /* constants and program */
    if (hw.NumConsts && (all || hw.NumConsts != old->NumConsts ||
                         memcmp(hw.Consts, old->Consts, sizeof(float) * 4 * hw.NumConsts))) {
        UINT nr = hw.NumConsts;
        gma9_cmd_dword(dev, _3DSTATE_PIXEL_SHADER_CONSTANTS | (nr * 4));
        gma9_cmd_dword(dev, (nr >= 32) ? 0xFFFFFFFFu : ((1u << nr) - 1));
        for (i = 0; i < nr; i++) {
            gma9_cmd_dword(dev, gma9_f2dw(hw.Consts[i][0]));
            gma9_cmd_dword(dev, gma9_f2dw(hw.Consts[i][1]));
            gma9_cmd_dword(dev, gma9_f2dw(hw.Consts[i][2]));
            gma9_cmd_dword(dev, gma9_f2dw(hw.Consts[i][3]));
        }
    }
    if (all || hw.Program != old->Program || hw.ProgramSerial != old->ProgramSerial) {
        memcpy(gma9_cmd_ptr(dev), fp->Program, fp->NumDwords * 4);
        gma9_cmd_advance(dev, fp->NumDwords);
    }

    dev->Hw = hw;
    dev->HwValid = TRUE;
    return fp;
}

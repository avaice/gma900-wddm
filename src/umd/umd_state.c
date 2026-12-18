/*
 * umd_state.c - state setters: render/texture stage state, textures,
 * shaders, declarations, constants, streams, transforms, lights, viewport,
 * render targets.
 *
 * The setters only record D3D state. umd_emit.c turns it into hardware
 * state at draw time and sends only what changed.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include "gma9umd.h"

static const D3DMATRIX g_identity = { {
    { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f } } };

/* D3D9 defaults (IDirect3DDevice9::SetRenderState documentation). The
 * runtime also sends its own defaults after CreateDevice. */
void gma9_state_init(GMA9_DEVICE *dev)
{
    UINT i;

    dev->Rs[D3DDDIRS_ZENABLE] = 1;
    dev->Rs[D3DDDIRS_FILLMODE] = D3DFILL_SOLID;
    dev->Rs[D3DDDIRS_SHADEMODE] = D3DSHADE_GOURAUD;
    dev->Rs[D3DDDIRS_ZWRITEENABLE] = 1;
    dev->Rs[D3DDDIRS_SRCBLEND] = D3DBLEND_ONE;
    dev->Rs[D3DDDIRS_DESTBLEND] = D3DBLEND_ZERO;
    dev->Rs[D3DDDIRS_CULLMODE] = D3DCULL_CCW;
    dev->Rs[D3DDDIRS_ZFUNC] = D3DCMP_LESSEQUAL;
    dev->Rs[D3DDDIRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    dev->Rs[D3DDDIRS_FOGDENSITY] = gma9_f2dw(1.0f);
    dev->Rs[D3DDDIRS_FOGEND] = gma9_f2dw(1.0f);
    dev->Rs[D3DDDIRS_STENCILFAIL] = D3DSTENCILOP_KEEP;
    dev->Rs[D3DDDIRS_STENCILZFAIL] = D3DSTENCILOP_KEEP;
    dev->Rs[D3DDDIRS_STENCILPASS] = D3DSTENCILOP_KEEP;
    dev->Rs[D3DDDIRS_STENCILFUNC] = D3DCMP_ALWAYS;
    dev->Rs[D3DDDIRS_STENCILMASK] = 0xFFFFFFFFu;
    dev->Rs[D3DDDIRS_STENCILWRITEMASK] = 0xFFFFFFFFu;
    dev->Rs[D3DDDIRS_CCW_STENCILFAIL] = D3DSTENCILOP_KEEP;
    dev->Rs[D3DDDIRS_CCW_STENCILZFAIL] = D3DSTENCILOP_KEEP;
    dev->Rs[D3DDDIRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP;
    dev->Rs[D3DDDIRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
    dev->Rs[D3DDDIRS_TEXTUREFACTOR] = 0xFFFFFFFFu;
    dev->Rs[D3DDDIRS_CLIPPING] = 1;
    dev->Rs[D3DDDIRS_LIGHTING] = 1;
    dev->Rs[D3DDDIRS_COLORVERTEX] = 1;
    dev->Rs[D3DDDIRS_LOCALVIEWER] = 1;
    dev->Rs[D3DDDIRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1;
    dev->Rs[D3DDDIRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
    dev->Rs[D3DDDIRS_AMBIENTMATERIALSOURCE] = D3DMCS_MATERIAL;
    dev->Rs[D3DDDIRS_EMISSIVEMATERIALSOURCE] = D3DMCS_MATERIAL;
    dev->Rs[D3DDDIRS_POINTSIZE] = gma9_f2dw(1.0f);
    dev->Rs[D3DDDIRS_POINTSIZE_MIN] = gma9_f2dw(1.0f);
    dev->Rs[D3DDDIRS_POINTSIZE_MAX] = gma9_f2dw(64.0f);
    dev->Rs[D3DDDIRS_POINTSCALE_A] = gma9_f2dw(1.0f);
    dev->Rs[D3DDDIRS_MULTISAMPLEMASK] = 0xFFFFFFFFu;
    dev->Rs[D3DDDIRS_COLORWRITEENABLE] = 0xF;
    dev->Rs[D3DDDIRS_COLORWRITEENABLE1] = 0xF;
    dev->Rs[D3DDDIRS_COLORWRITEENABLE2] = 0xF;
    dev->Rs[D3DDDIRS_COLORWRITEENABLE3] = 0xF;
    dev->Rs[D3DDDIRS_BLENDOP] = D3DBLENDOP_ADD;
    dev->Rs[D3DDDIRS_BLENDFACTOR] = 0xFFFFFFFFu;
    dev->Rs[D3DDDIRS_SRCBLENDALPHA] = D3DBLEND_ONE;
    dev->Rs[D3DDDIRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    dev->Rs[D3DDDIRS_BLENDOPALPHA] = D3DBLENDOP_ADD;

    for (i = 0; i < GMA9_MAX_SAMPLERS; i++) {
        DWORD *t = dev->Tss[i];
        t[D3DDDITSS_COLOROP] = i ? D3DTOP_DISABLE : D3DTOP_MODULATE;
        t[D3DDDITSS_COLORARG1] = D3DTA_TEXTURE;
        t[D3DDDITSS_COLORARG2] = D3DTA_CURRENT;
        t[D3DDDITSS_ALPHAOP] = i ? D3DTOP_DISABLE : D3DTOP_SELECTARG1;
        t[D3DDDITSS_ALPHAARG1] = D3DTA_TEXTURE;
        t[D3DDDITSS_ALPHAARG2] = D3DTA_CURRENT;
        t[D3DDDITSS_COLORARG0] = D3DTA_CURRENT;
        t[D3DDDITSS_ALPHAARG0] = D3DTA_CURRENT;
        t[D3DDDITSS_RESULTARG] = D3DTA_CURRENT;
        t[D3DDDITSS_TEXCOORDINDEX] = i;
        t[D3DDDITSS_ADDRESSU] = D3DTADDRESS_WRAP;
        t[D3DDDITSS_ADDRESSV] = D3DTADDRESS_WRAP;
        t[D3DDDITSS_ADDRESSW] = D3DTADDRESS_WRAP;
        t[D3DDDITSS_MAGFILTER] = D3DTEXF_POINT;
        t[D3DDDITSS_MINFILTER] = D3DTEXF_POINT;
        t[D3DDDITSS_MIPFILTER] = D3DTEXF_NONE;
        t[D3DDDITSS_MAXANISOTROPY] = 1;
    }
    dev->World = dev->View = dev->Proj = g_identity;
    for (i = 0; i < 8; i++)
        dev->TexXf[i] = g_identity;
    dev->MinZ = 0.0f;
    dev->MaxZ = 1.0f;
    dev->Material.Diffuse.r = dev->Material.Diffuse.g = dev->Material.Diffuse.b = 1.0f;
    dev->Material.Diffuse.a = 1.0f;
    dev->Material.Ambient = dev->Material.Diffuse;
}

/* ------------------------------------------------------------------ */
/* Render / texture stage state                                        */
/* ------------------------------------------------------------------ */
static HRESULT APIENTRY st_SetRenderState(HANDLE hDevice, CONST D3DDDIARG_RENDERSTATE *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    if ((UINT)p->State < GMA9_MAX_RS)
        dev->Rs[p->State] = p->Value;
    return S_OK;
}

static HRESULT APIENTRY st_UpdateWInfo(HANDLE hDevice, CONST D3DDDIARG_WINFO *p)
{
    (void)hDevice; (void)p;
    return S_OK;        /* W fog is computed from the position, not needed */
}

static HRESULT APIENTRY st_SetTextureStageState(HANDLE hDevice, CONST D3DDDIARG_TEXTURESTAGESTATE *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    if (p->Stage < GMA9_MAX_SAMPLERS && (UINT)p->State < GMA9_MAX_TSS)
        dev->Tss[p->Stage][p->State] = p->Value;
    return S_OK;
}

static HRESULT APIENTRY st_SetTexture(HANDLE hDevice, UINT stage, HANDLE hTexture)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    /* Vertex texture samplers (D3DDMAPSAMPLER and up) are not supported. */
    if (stage < GMA9_MAX_SAMPLERS)
        dev->Tex[stage] = GMA9_RES(hTexture);
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Pixel shaders                                                       */
/* ------------------------------------------------------------------ */
static HRESULT APIENTRY st_CreatePixelShader(HANDLE hDevice, D3DDDIARG_CREATEPIXELSHADER *p, CONST UINT *pCode)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_PSHADER *ps;
    char err[160];

    ps = (GMA9_PSHADER *)calloc(1, sizeof(*ps));
    if (!ps)
        return E_OUTOFMEMORY;
    err[0] = 0;
    if (gma9_compile_ps((const uint32_t *)pCode, p->CodeSize / 4, &ps->Fp, err, sizeof(err)) != 0) {
        gma9_log("CreatePixelShader: %s", err);
        free(ps);
        return E_FAIL;
    }
    ps->Serial = ++dev->NextSerial;
    p->ShaderHandle = (HANDLE)ps;
    return S_OK;
}

static HRESULT APIENTRY st_DeletePixelShader(HANDLE hDevice, HANDLE h)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_PSHADER *ps = (GMA9_PSHADER *)h;
    if (dev->Ps == ps)
        dev->Ps = NULL;
    if (dev->Hw.Program == &ps->Fp)
        dev->Hw.Program = NULL;
    free(ps);
    return S_OK;
}

static HRESULT APIENTRY st_SetPixelShader(HANDLE hDevice, HANDLE h)
{
    GMA9_DEV(hDevice)->Ps = (GMA9_PSHADER *)h;
    return S_OK;
}

static HRESULT APIENTRY st_SetPixelShaderConst(HANDLE hDevice, CONST D3DDDIARG_SETPIXELSHADERCONST *p, CONST FLOAT *v)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    UINT i;
    for (i = 0; i < p->Count && p->Register + i < GMA9_MAX_PS_CONST_F; i++)
        memcpy(dev->PsConstF[p->Register + i], v + i * 4, 16);
    return S_OK;
}

static HRESULT APIENTRY st_SetPixelShaderConstI(HANDLE hDevice, CONST D3DDDIARG_SETPIXELSHADERCONSTI *p, CONST INT *v)
{
    /* ps_2_0 has no integer or boolean constants */
    (void)hDevice; (void)p; (void)v;
    return S_OK;
}

static HRESULT APIENTRY st_SetPixelShaderConstB(HANDLE hDevice, CONST D3DDDIARG_SETPIXELSHADERCONSTB *p, CONST BOOL *v)
{
    (void)hDevice; (void)p; (void)v;
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Vertex shaders and declarations                                     */
/* ------------------------------------------------------------------ */
static HRESULT APIENTRY st_CreateVertexShaderFunc(HANDLE hDevice, D3DDDIARG_CREATEVERTEXSHADERFUNC *p, CONST UINT *pCode)
{
    GMA9_VSHADER *vs;
    char err[160];

    (void)hDevice;
    vs = (GMA9_VSHADER *)calloc(1, sizeof(*vs));
    if (!vs)
        return E_OUTOFMEMORY;
    err[0] = 0;
    if (gma9_parse_vs((const uint32_t *)pCode, p->Size / 4, &vs->Vs, err, sizeof(err)) != 0) {
        gma9_log("CreateVertexShaderFunc: %s", err);
        free(vs);
        return E_FAIL;
    }
    p->ShaderHandle = (HANDLE)vs;
    return S_OK;
}

static HRESULT APIENTRY st_DeleteVertexShaderFunc(HANDLE hDevice, HANDLE h)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_VSHADER *vs = (GMA9_VSHADER *)h;
    if (!vs)
        return S_OK;
    if (dev->Vs == vs)
        dev->Vs = NULL;
    gma9_free_vs(&vs->Vs);
    free(vs);
    return S_OK;
}

static HRESULT APIENTRY st_SetVertexShaderFunc(HANDLE hDevice, HANDLE h)
{
    GMA9_DEV(hDevice)->Vs = (GMA9_VSHADER *)h;
    return S_OK;
}

static HRESULT APIENTRY st_CreateVertexShaderDecl(HANDLE hDevice, D3DDDIARG_CREATEVERTEXSHADERDECL *p,
                                                  CONST D3DDDIVERTEXELEMENT *e)
{
    GMA9_DECL *d;
    UINT i;

    (void)hDevice;
    if (p->NumVertexElements > GMA9_MAX_DECL_ELEMS)
        return E_INVALIDARG;
    d = (GMA9_DECL *)calloc(1, sizeof(*d));
    if (!d)
        return E_OUTOFMEMORY;
    for (i = 0; i < p->NumVertexElements; i++) {
        /* the runtime may pass the D3DDECL_END terminator; drop it */
        if (e[i].Stream == 0xFF)
            break;
        d->Elems[d->NumElems++] = e[i];
        if (e[i].Usage == D3DDECLUSAGE_POSITIONT)
            d->PreTransformed = TRUE;
    }
    p->ShaderHandle = (HANDLE)d;
    return S_OK;
}

static HRESULT APIENTRY st_DeleteVertexShaderDecl(HANDLE hDevice, HANDLE h)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    if (dev->Decl == (GMA9_DECL *)h)
        dev->Decl = NULL;
    free(h);
    return S_OK;
}

static HRESULT APIENTRY st_SetVertexShaderDecl(HANDLE hDevice, HANDLE h)
{
    GMA9_DEV(hDevice)->Decl = (GMA9_DECL *)h;
    return S_OK;
}

static HRESULT APIENTRY st_SetVertexShaderConst(HANDLE hDevice, CONST D3DDDIARG_SETVERTEXSHADERCONST *p, CONST VOID *v)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    UINT i;
    for (i = 0; i < p->Count && p->Register + i < GMA9_MAX_VS_CONST_F; i++)
        memcpy(dev->VsConstF[p->Register + i], (const float *)v + i * 4, 16);
    return S_OK;
}

static HRESULT APIENTRY st_SetVertexShaderConstI(HANDLE hDevice, CONST D3DDDIARG_SETVERTEXSHADERCONSTI *p, CONST INT *v)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    UINT i;
    for (i = 0; i < p->Count && p->Register + i < 16; i++)
        memcpy(dev->VsConstI[p->Register + i], v + i * 4, 16);
    return S_OK;
}

static HRESULT APIENTRY st_SetVertexShaderConstB(HANDLE hDevice, CONST D3DDDIARG_SETVERTEXSHADERCONSTB *p, CONST BOOL *v)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    UINT i;
    for (i = 0; i < p->Count && p->Register + i < 16; i++)
        dev->VsConstB[p->Register + i] = v[i] ? 1 : 0;
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Streams and indices                                                 */
/* ------------------------------------------------------------------ */
static HRESULT APIENTRY st_SetStreamSource(HANDLE hDevice, CONST D3DDDIARG_SETSTREAMSOURCE *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_STREAM *s;
    if (p->Stream >= GMA9_MAX_STREAMS)
        return E_INVALIDARG;
    s = &dev->Streams[p->Stream];
    s->Res = GMA9_RES(p->hVertexBuffer);
    s->pUm = NULL;
    s->Offset = p->Offset;
    s->Stride = p->Stride;
    return S_OK;
}

static HRESULT APIENTRY st_SetStreamSourceUm(HANDLE hDevice, CONST D3DDDIARG_SETSTREAMSOURCEUM *p, CONST VOID *pUm)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_STREAM *s;
    if (p->Stream >= GMA9_MAX_STREAMS)
        return E_INVALIDARG;
    s = &dev->Streams[p->Stream];
    s->Res = NULL;
    s->pUm = (const BYTE *)pUm;
    s->Offset = 0;
    s->Stride = p->Stride;
    return S_OK;
}

static HRESULT APIENTRY st_SetStreamSourceFreq(HANDLE hDevice, CONST D3DDDIARG_SETSTREAMSOURCEFREQ *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    if (p->Stream >= GMA9_MAX_STREAMS)
        return E_INVALIDARG;
    dev->Streams[p->Stream].Divider = p->Divider;
    return S_OK;
}

static HRESULT APIENTRY st_SetIndices(HANDLE hDevice, CONST D3DDDIARG_SETINDICES *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    dev->IbRes = GMA9_RES(p->hIndexBuffer);
    dev->pIbUm = NULL;
    dev->IbStride = p->Stride;
    return S_OK;
}

static HRESULT APIENTRY st_SetIndicesUm(HANDLE hDevice, UINT indexSize, CONST VOID *pIndices)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    dev->IbRes = NULL;
    dev->pIbUm = (const BYTE *)pIndices;
    dev->IbStride = indexSize;
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Transforms, lights, material, clip planes                           */
/* ------------------------------------------------------------------ */
static D3DMATRIX *xform_slot(GMA9_DEVICE *dev, D3DTRANSFORMSTATETYPE t)
{
    if (t == D3DTS_VIEW)
        return &dev->View;
    if (t == D3DTS_PROJECTION)
        return &dev->Proj;
    if (t >= D3DTS_TEXTURE0 && t <= D3DTS_TEXTURE7)
        return &dev->TexXf[t - D3DTS_TEXTURE0];
    if ((UINT)t == 256)         /* D3DTS_WORLDMATRIX(0) */
        return &dev->World;
    return NULL;                /* vertex blending matrices: not supported */
}

static HRESULT APIENTRY st_SetTransform(HANDLE hDevice, CONST D3DDDIARG_SETTRANSFORM *p)
{
    D3DMATRIX *m = xform_slot(GMA9_DEV(hDevice), p->TransformType);
    if (m)
        *m = p->Matrix;
    return S_OK;
}

static HRESULT APIENTRY st_MultiplyTransform(HANDLE hDevice, CONST D3DDDIARG_MULTIPLYTRANSFORM *p)
{
    D3DMATRIX *m = xform_slot(GMA9_DEV(hDevice), p->TransformType);
    D3DMATRIX r;
    UINT i, j, k;
    if (!m)
        return S_OK;
    /* IDirect3DDevice9::MultiplyTransform: result = pMatrix * current */
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            float s = 0.0f;
            for (k = 0; k < 4; k++)
                s += p->Matrix.m[i][k] * m->m[k][j];
            r.m[i][j] = s;
        }
    *m = r;
    return S_OK;
}

static HRESULT APIENTRY st_SetMaterial(HANDLE hDevice, CONST D3DDDIARG_SETMATERIAL *p)
{
    GMA9_DEV(hDevice)->Material = *p;
    return S_OK;
}

static HRESULT APIENTRY st_SetLight(HANDLE hDevice, CONST D3DDDIARG_SETLIGHT *p, CONST D3DDDI_LIGHT *l)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    if (p->Index >= GMA9_MAX_LIGHTS) {
        GMA9_LOG_ONCE(("SetLight: index %u beyond %u lights", p->Index, GMA9_MAX_LIGHTS));
        return S_OK;
    }
    switch (p->DataType) {
    case D3DDDI_SETLIGHT_ENABLE:  dev->LightEnabled[p->Index] = TRUE; break;
    case D3DDDI_SETLIGHT_DISABLE: dev->LightEnabled[p->Index] = FALSE; break;
    case D3DDDI_SETLIGHT_DATA:    if (l) dev->Light[p->Index] = *l; break;
    default: break;
    }
    return S_OK;
}

static HRESULT APIENTRY st_CreateLight(HANDLE hDevice, CONST D3DDDIARG_CREATELIGHT *p)
{
    (void)hDevice; (void)p;
    return S_OK;
}

static HRESULT APIENTRY st_DestroyLight(HANDLE hDevice, CONST D3DDDIARG_DESTROYLIGHT *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    if (p->Index < GMA9_MAX_LIGHTS)
        dev->LightEnabled[p->Index] = FALSE;
    return S_OK;
}

static HRESULT APIENTRY st_SetClipPlane(HANDLE hDevice, CONST D3DDDIARG_SETCLIPPLANE *p)
{
    /* User clip planes are not offered (MaxUserClipPlanes = 0). */
    (void)hDevice; (void)p;
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* Viewport, scissor, targets                                          */
/* ------------------------------------------------------------------ */
static HRESULT APIENTRY st_SetViewport(HANDLE hDevice, CONST D3DDDIARG_VIEWPORTINFO *p)
{
    GMA9_DEV(hDevice)->Vp = *p;
    return S_OK;
}

static HRESULT APIENTRY st_SetZRange(HANDLE hDevice, CONST D3DDDIARG_ZRANGE *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    dev->MinZ = p->MinZ;
    dev->MaxZ = p->MaxZ;
    return S_OK;
}

static HRESULT APIENTRY st_SetScissorRect(HANDLE hDevice, CONST RECT *r)
{
    GMA9_DEV(hDevice)->Scissor = *r;
    return S_OK;
}

static HRESULT APIENTRY st_SetRenderTarget(HANDLE hDevice, CONST D3DDDIARG_SETRENDERTARGET *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *r = GMA9_RES(p->hRenderTarget);

    if (p->RenderTargetIndex != 0) {
        if (r)
            GMA9_LOG_ONCE(("SetRenderTarget: only one render target is supported"));
        return r ? E_INVALIDARG : S_OK;
    }
    if (r && (!r->Fmt->ColorBuf || r->CpuOnly)) {
        gma9_log("SetRenderTarget: format %u cannot be rendered to", (UINT)r->Format);
        return E_INVALIDARG;
    }
    if (dev->Rt != r || dev->RtSub != p->SubResourceIndex) {
        dev->Rt = r;
        dev->RtSub = p->SubResourceIndex;
        /* the previous target may be sampled next: invalidate the texture
         * cache before the next draw */
        dev->NeedMapFlush = TRUE;
    }
    return S_OK;
}

static HRESULT APIENTRY st_SetDepthStencil(HANDLE hDevice, CONST D3DDDIARG_SETDEPTHSTENCIL *p)
{
    GMA9_DEV(hDevice)->Ds = GMA9_RES(p->hZBuffer);
    return S_OK;
}

void gma9_fill_state_funcs(D3DDDI_DEVICEFUNCS *f)
{
    f->pfnSetRenderState = st_SetRenderState;
    f->pfnUpdateWInfo = st_UpdateWInfo;
    f->pfnSetTextureStageState = st_SetTextureStageState;
    f->pfnSetTexture = st_SetTexture;
    f->pfnSetPixelShader = st_SetPixelShader;
    f->pfnSetPixelShaderConst = st_SetPixelShaderConst;
    f->pfnSetPixelShaderConstI = st_SetPixelShaderConstI;
    f->pfnSetPixelShaderConstB = st_SetPixelShaderConstB;
    f->pfnCreatePixelShader = st_CreatePixelShader;
    f->pfnDeletePixelShader = st_DeletePixelShader;
    f->pfnSetStreamSourceUm = st_SetStreamSourceUm;
    f->pfnSetStreamSource = st_SetStreamSource;
    f->pfnSetStreamSourceFreq = st_SetStreamSourceFreq;
    f->pfnSetIndices = st_SetIndices;
    f->pfnSetIndicesUm = st_SetIndicesUm;
    f->pfnSetVertexShaderConst = st_SetVertexShaderConst;
    f->pfnSetVertexShaderConstI = st_SetVertexShaderConstI;
    f->pfnSetVertexShaderConstB = st_SetVertexShaderConstB;
    f->pfnCreateVertexShaderFunc = st_CreateVertexShaderFunc;
    f->pfnDeleteVertexShaderFunc = st_DeleteVertexShaderFunc;
    f->pfnSetVertexShaderFunc = st_SetVertexShaderFunc;
    f->pfnCreateVertexShaderDecl = st_CreateVertexShaderDecl;
    f->pfnDeleteVertexShaderDecl = st_DeleteVertexShaderDecl;
    f->pfnSetVertexShaderDecl = st_SetVertexShaderDecl;
    f->pfnMultiplyTransform = st_MultiplyTransform;
    f->pfnSetTransform = st_SetTransform;
    f->pfnSetViewport = st_SetViewport;
    f->pfnSetZRange = st_SetZRange;
    f->pfnSetMaterial = st_SetMaterial;
    f->pfnSetLight = st_SetLight;
    f->pfnCreateLight = st_CreateLight;
    f->pfnDestroyLight = st_DestroyLight;
    f->pfnSetClipPlane = st_SetClipPlane;
    f->pfnSetScissorRect = st_SetScissorRect;
    f->pfnSetRenderTarget = st_SetRenderTarget;
    f->pfnSetDepthStencil = st_SetDepthStencil;
}

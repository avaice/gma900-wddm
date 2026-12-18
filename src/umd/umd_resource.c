/*
 * umd_resource.c - resource creation, layout, shared resources, Lock/Unlock.
 *
 * Layout rules (must match the KMD, see gma9_shared.h): linear surfaces,
 * pitch = align(bytes per row, 64), rows aligned to 2, allocation size
 * aligned to 4 KiB.
 *
 * Mip-mapped textures use the i915 ("legacy", not i945) layout, which
 * the sampler computes on its own from the base address and pitch:
 *   2D:     levels stacked vertically, each level's height rounded up to
 *           2 rows (1 block row for DXTn), all at x = 0.
 *   cube:   pitch doubled for a power-of-two edge; faces placed with the
 *           initial/step offsets below.
 *   volume: slices of each level interleaved with a per-level stack, at
 *           least 9 levels laid out.
 * Reference (read, not copied): Mesa src/gallium/drivers/i915/
 * i915_resource_texture.c, i915_texture_layout_2d / _3d and
 * i9x5_texture_layout_cube (which Mesa also uses for i915 cube maps).
 *
 * Vertex and index buffers never reach the GPU: vertices are processed on
 * the CPU and sent inline, so these buffers live in ordinary heap memory.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include "gma9umd.h"
#include "i915_reg.h"

#define RENDERABLE  0x80000000u

/* ------------------------------------------------------------------ */
/* Format table                                                        */
/* ------------------------------------------------------------------ */
#define BLT8    (0u << 24)
#define BLT565  (1u << 24)
#define BLT32   (3u << 24)
#define NOBLT   0xFFFFFFFFu

static const GMA9_FORMATINFO g_fmt[] = {
    /* format            bpp bytes dim  map3                                   color buffer                         depth buffer                            blt */
    { D3DDDIFMT_A8R8G8B8, 32, 4, 1, MAPSURF_32BIT | MT_32BIT_ARGB8888, RENDERABLE | COLOR_BUF_ARGB8888, 0, BLT32 },
    { D3DDDIFMT_X8R8G8B8, 32, 4, 1, MAPSURF_32BIT | MT_32BIT_XRGB8888, RENDERABLE | COLOR_BUF_ARGB8888, 0, BLT32 },
    { D3DDDIFMT_A8B8G8R8, 32, 4, 1, MAPSURF_32BIT | MT_32BIT_ABGR8888, 0, 0, BLT32 },
    { D3DDDIFMT_X8B8G8R8, 32, 4, 1, MAPSURF_32BIT | MT_32BIT_XBGR8888, 0, 0, BLT32 },
    { D3DDDIFMT_R5G6B5,   16, 2, 1, MAPSURF_16BIT | MT_16BIT_RGB565,   RENDERABLE | COLOR_BUF_RGB565,   0, BLT565 },
    /* TODO(hw): no XRGB1555 sampler format; X1R5G5B5 samples the X bit as alpha */
    { D3DDDIFMT_X1R5G5B5, 16, 2, 1, MAPSURF_16BIT | MT_16BIT_ARGB1555, RENDERABLE | COLOR_BUF_ARGB1555, 0, BLT565 },
    { D3DDDIFMT_A1R5G5B5, 16, 2, 1, MAPSURF_16BIT | MT_16BIT_ARGB1555, RENDERABLE | COLOR_BUF_ARGB1555, 0, BLT565 },
    { D3DDDIFMT_A4R4G4B4, 16, 2, 1, MAPSURF_16BIT | MT_16BIT_ARGB4444, RENDERABLE | COLOR_BUF_ARGB4444, 0, BLT565 },
    { D3DDDIFMT_A8,        8, 1, 1, MAPSURF_8BIT | MT_8BIT_A8,         0, 0, BLT8 },
    { D3DDDIFMT_L8,        8, 1, 1, MAPSURF_8BIT | MT_8BIT_L8,         0, 0, BLT8 },
    { D3DDDIFMT_A8L8,     16, 2, 1, MAPSURF_16BIT | MT_16BIT_AY88,     0, 0, BLT565 },
    { D3DDDIFMT_L16,      16, 2, 1, MAPSURF_16BIT | MT_16BIT_L16,      0, 0, BLT565 },
    { D3DDDIFMT_V8U8,     16, 2, 1, MAPSURF_16BIT | MT_16BIT_88DVDU,   0, 0, BLT565 },
    { D3DDDIFMT_V16U16,   32, 4, 1, MAPSURF_32BIT | MT_32BIT_VU1616, 0, 0, BLT32 },
    { D3DDDIFMT_Q8W8V8U8, 32, 4, 1, MAPSURF_32BIT | MT_32BIT_QWVU8888, 0, 0, BLT32 },
    { D3DDDIFMT_DXT1,      4, 8, 4, MAPSURF_COMPRESSED | MT_COMPRESS_DXT1,   0, 0, BLT32 },
    { D3DDDIFMT_DXT2,      8, 16, 4, MAPSURF_COMPRESSED | MT_COMPRESS_DXT2_3, 0, 0, BLT32 },
    { D3DDDIFMT_DXT3,      8, 16, 4, MAPSURF_COMPRESSED | MT_COMPRESS_DXT2_3, 0, 0, BLT32 },
    { D3DDDIFMT_DXT4,      8, 16, 4, MAPSURF_COMPRESSED | MT_COMPRESS_DXT4_5, 0, 0, BLT32 },
    { D3DDDIFMT_DXT5,      8, 16, 4, MAPSURF_COMPRESSED | MT_COMPRESS_DXT4_5, 0, 0, BLT32 },
    /* Depth: Gen3 keeps the stencil byte in bits 31:24 and depth in 23:0
     * (Mesa's Z24_UNORM_S8_UINT); D3D never lets an app lock D24S8. */
    { D3DDDIFMT_D16,          16, 2, 1, 0, 0, RENDERABLE | DEPTH_FRMT_16_FIXED,         BLT565 },
    { D3DDDIFMT_D16_LOCKABLE, 16, 2, 1, 0, 0, RENDERABLE | DEPTH_FRMT_16_FIXED,         BLT565 },
    { D3DDDIFMT_D24S8,        32, 4, 1, 0, 0, RENDERABLE | DEPTH_FRMT_24_FIXED_8_OTHER, BLT32 },
    { D3DDDIFMT_D24X8,        32, 4, 1, 0, 0, RENDERABLE | DEPTH_FRMT_24_FIXED_8_OTHER, BLT32 },
    /* video (plain surfaces only; planar: Y rows, then chroma) */
    { GMA9FMT_YUY2, 16, 2, 1, 0, 0, 0, NOBLT },
    { GMA9FMT_UYVY, 16, 2, 1, 0, 0, 0, NOBLT },
    { GMA9FMT_NV12,  8, 1, 1, 0, 0, 0, NOBLT },
    { GMA9FMT_YV12,  8, 1, 1, 0, 0, 0, NOBLT },
    /* buffers: Width is in bytes */
    { D3DDDIFMT_VERTEXDATA,    8, 1, 1, 0, 0, 0, NOBLT },
    { D3DDDIFMT_INDEX16,       8, 1, 1, 0, 0, 0, NOBLT },
    { D3DDDIFMT_INDEX32,       8, 1, 1, 0, 0, 0, NOBLT },
};

const GMA9_FORMATINFO *gma9_format(D3DDDIFORMAT f)
{
    UINT i;
    for (i = 0; i < sizeof(g_fmt) / sizeof(g_fmt[0]); i++)
        if (g_fmt[i].Format == f)
            return &g_fmt[i];
    return NULL;
}

UINT gma9_format_bytes_per_row(const GMA9_FORMATINFO *fi, UINT width)
{
    return ((width + fi->BlockDim - 1) / fi->BlockDim) * fi->BlockBytes;
}

UINT gma9_format_rows(const GMA9_FORMATINFO *fi, UINT height)
{
    return (height + fi->BlockDim - 1) / fi->BlockDim;
}

static UINT minify(UINT v, UINT l)
{
    v >>= l;
    return v ? v : 1;
}

static UINT next_pow2(UINT v)
{
    UINT p = 1;
    while (p < v)
        p <<= 1;
    return p;
}

/* rows a level occupies in the stacked i915 2D layout */
static UINT level_rows(const GMA9_FORMATINFO *fi, UINT height)
{
    UINT rows = gma9_format_rows(fi, height);
    if (fi->BlockDim == 1)
        rows = GMA9_ALIGN(rows, GMA9_HEIGHT_ALIGN);
    return rows;
}

/* ------------------------------------------------------------------ */
/* Layout                                                              */
/* ------------------------------------------------------------------ */

/* Face order D3DCUBEMAP_FACE_POSITIVE_X .. NEGATIVE_Z is the same as
 * Mesa's PIPE_TEX_FACE_POS_X .. NEG_Z. Units: one level-0 edge. */
static const int cube_initial[6][2] = {
    { 0, 0 }, /* +X */ { 0, 2 }, /* -X */ { 1, 0 }, /* +Y */
    { 1, 2 }, /* -Y */ { 1, 1 }, /* +Z */ { 1, 3 }, /* -Z */
};
static const int cube_step[6][2] = {
    { 0, 2 }, { 0, 2 }, { -1, 2 }, { -1, 2 }, { -1, 1 }, { -1, 1 },
};

/* Fills Sub[], Res->TexPitch and returns the size of the single allocation
 * that holds all subresources of a texture. */
static UINT layout_texture(GMA9_RESOURCE *r)
{
    const GMA9_FORMATINFO *fi = r->Fmt;
    UINT l, f, rows, pitch, size;

    if (r->Flags.CubeMap) {
        UINT edge = next_pow2(r->Width);
        UINT nb = gma9_format_rows(fi, edge);       /* blocks per edge */
        pitch = GMA9_ALIGN(2 * gma9_format_bytes_per_row(fi, edge), GMA9_PITCH_ALIGN);
        r->CubeDim = edge;
        for (f = 0; f < 6; f++) {
            int x = cube_initial[f][0] * (int)nb;
            int y = cube_initial[f][1] * (int)nb;
            int d = (int)nb;
            for (l = 0; l < r->MipLevels; l++) {
                GMA9_SUBRES *s = &r->Sub[f * r->MipLevels + l];
                s->Face = f;
                s->Level = l;
                s->Width = minify(r->Width, l);
                s->Height = minify(r->Height, l);
                s->Depth = 1;
                s->Pitch = pitch;
                s->SlicePitch = 0;
                s->Offset = (UINT)y * pitch + (UINT)x * fi->BlockBytes;
                /* UNTESTED: Mesa special-cases the small compressed levels
                 * of i945 cube maps; i915 uses the plain step rule. */
                d >>= 1;
                x += cube_step[f][0] * d;
                y += cube_step[f][1] * d;
            }
        }
        rows = nb * 4;
        size = rows * pitch;
    } else if (r->Flags.Volume) {
        /* Mesa i915_texture_layout_3d: every level gets a "stack" height,
         * slice i of level l lives at stack_offset(l) + i * stack_total.
         * The hardware wants at least 9 levels in the stack. */
        UINT stack = 0, lvOff[16], nlv = GMA9_MAX(9, r->MipLevels), h;
        pitch = GMA9_ALIGN(gma9_format_bytes_per_row(fi, r->Width), GMA9_PITCH_ALIGN);
        if (nlv > 16)
            nlv = 16;
        for (l = 0; l < nlv; l++) {
            h = level_rows(fi, minify(r->Height, l));
            lvOff[l] = stack;
            stack += GMA9_MAX(2, h);
        }
        for (l = 0; l < r->MipLevels; l++) {
            GMA9_SUBRES *s = &r->Sub[l];
            s->Level = l;
            s->Face = 0;
            s->Width = minify(r->Width, l);
            s->Height = minify(r->Height, l);
            s->Depth = minify(r->Depth, l);
            s->Pitch = pitch;
            s->SlicePitch = stack * pitch;
            s->Offset = lvOff[l] * pitch;
        }
        size = stack * r->Depth * pitch;
    } else {
        UINT y = 0;
        pitch = GMA9_ALIGN(gma9_format_bytes_per_row(fi, r->Width), GMA9_PITCH_ALIGN);
        for (l = 0; l < r->MipLevels; l++) {
            GMA9_SUBRES *s = &r->Sub[l];
            s->Level = l;
            s->Face = 0;
            s->Width = minify(r->Width, l);
            s->Height = minify(r->Height, l);
            s->Depth = 1;
            s->Pitch = pitch;
            s->SlicePitch = 0;
            s->Offset = y * pitch;
            y += level_rows(fi, s->Height);
        }
        size = y * pitch;
    }
    for (l = 0; l < r->NumSub; l++)
        r->Sub[l].Alloc = 0;
    r->TexPitch = pitch;
    return GMA9_ALIGN(size ? size : 1, GMA9_SIZE_ALIGN);
}

static UINT alloc_type(const GMA9_RESOURCE *r)
{
    if (r->Flags.Primary)
        return GMA9_ALLOC_PRIMARY;
    if (r->Flags.ZBuffer)
        return GMA9_ALLOC_DEPTHSTENCIL;
    if (r->Flags.Texture || r->Flags.CubeMap || r->Flags.Volume)
        return GMA9_ALLOC_TEXTURE;
    if (r->Flags.RenderTarget)
        return GMA9_ALLOC_RENDERTARGET;
    return GMA9_ALLOC_STAGING;
}

static void fill_allocinfo(const GMA9_RESOURCE *r, UINT w, UINT h, UINT d, UINT mips,
                           UINT pitch, UINT size, GMA9_ALLOCINFO *ai)
{
    memset(ai, 0, sizeof(*ai));
    ai->Version = GMA9_PRIVATE_VERSION;
    ai->Type = r->Type;
    ai->Flags = GMA9_ALLOC_FLAG_CPU_VISIBLE;
    if (r->Flags.SharedResource)
        ai->Flags |= GMA9_ALLOC_FLAG_SHARED;
    if (r->Flags.Primary)
        ai->Flags |= GMA9_ALLOC_FLAG_PRIMARY;
    ai->Format = (UINT)r->Format;
    ai->Width = w;
    ai->Height = h;
    ai->Depth = d;
    ai->MipLevels = mips;
    ai->Pitch = pitch;
    ai->Bpp = r->Fmt->Bpp;
    ai->Size = size;
    ai->VidPnSourceId = r->VidPnSourceId;
}

static void free_resource_mem(GMA9_RESOURCE *r)
{
    if (!r)
        return;
    free(r->Sub);
    free(r->Allocs);
    free(r->pOwnedMem);
    free(r);
}

/* ------------------------------------------------------------------ */
/* CreateResource                                                      */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_CreateResource(HANDLE hDevice, D3DDDIARG_CREATERESOURCE *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *r;
    const GMA9_FORMATINFO *fi;
    D3DDDI_ALLOCATIONINFO *ai = NULL;
    D3DDDICB_ALLOCATE alloc;
    GMA9_RESOURCEINFO rinfo;
    HRESULT hr;
    UINT i, n;

    fi = gma9_format(p->Format);
    if (!fi) {
        gma9_log("CreateResource: unsupported format %u", (UINT)p->Format);
        return E_INVALIDARG;
    }
    if (p->SurfCount == 0 || !p->pSurfList)
        return E_INVALIDARG;
    if (p->MultisampleType != D3DDDIMULTISAMPLE_NONE)
        return E_INVALIDARG;

    r = (GMA9_RESOURCE *)calloc(1, sizeof(*r));
    if (!r)
        return E_OUTOFMEMORY;
    r->hRTResource = p->hResource;
    r->Format = p->Format;
    r->Fmt = fi;
    r->Pool = p->Pool;
    r->Flags = p->Flags;
    r->Width = p->pSurfList[0].Width;
    r->Height = p->pSurfList[0].Height ? p->pSurfList[0].Height : 1;
    r->Depth = p->pSurfList[0].Depth ? p->pSurfList[0].Depth : 1;
    r->Faces = p->Flags.CubeMap ? 6 : 1;
    r->MipLevels = p->MipLevels ? p->MipLevels : 1;
    r->VidPnSourceId = p->VidPnSourceId;
    r->NumSub = p->SurfCount;
    r->Type = alloc_type(r);
    r->Sub = (GMA9_SUBRES *)calloc(r->NumSub, sizeof(GMA9_SUBRES));
    if (!r->Sub) {
        free_resource_mem(r);
        return E_OUTOFMEMORY;
    }

    /* ---- buffers: heap memory, consumed by the CPU at draw time ---- */
    if (p->Flags.VertexBuffer || p->Flags.IndexBuffer || p->Format == D3DDDIFMT_VERTEXDATA ||
        p->Format == D3DDDIFMT_INDEX16 || p->Format == D3DDDIFMT_INDEX32) {
        r->CpuOnly = TRUE;
        r->Type = p->Flags.IndexBuffer ? GMA9_ALLOC_INDEXBUFFER : GMA9_ALLOC_VERTEXBUFFER;
        if (p->pSurfList[0].pSysMem) {
            r->Sub[0].pSysMem = (BYTE *)p->pSurfList[0].pSysMem;
        } else {
            r->pOwnedMem = (BYTE *)calloc(1, r->Width ? r->Width : 1);
            if (!r->pOwnedMem) {
                free_resource_mem(r);
                return E_OUTOFMEMORY;
            }
            r->Sub[0].pSysMem = r->pOwnedMem;
        }
        r->Sub[0].Width = r->Width;
        r->Sub[0].Height = 1;
        r->Sub[0].Depth = 1;
        r->Sub[0].Pitch = r->Width;
        p->hResource = (HANDLE)r;
        return S_OK;
    }

    /* ---- system memory surfaces: the runtime owns the memory ---- */
    if (p->Pool == D3DDDIPOOL_SYSTEMMEM) {
        r->CpuOnly = TRUE;
        for (i = 0; i < r->NumSub; i++) {
            GMA9_SUBRES *s = &r->Sub[i];
            s->pSysMem = (BYTE *)p->pSurfList[i].pSysMem;
            s->Width = p->pSurfList[i].Width;
            s->Height = p->pSurfList[i].Height ? p->pSurfList[i].Height : 1;
            s->Depth = p->pSurfList[i].Depth ? p->pSurfList[i].Depth : 1;
            s->Pitch = p->pSurfList[i].SysMemPitch;
            s->SlicePitch = p->pSurfList[i].SysMemSlicePitch;
            s->Level = i % r->MipLevels;
            s->Face = i / r->MipLevels;
            if (!s->pSysMem) {
                free_resource_mem(r);
                return E_INVALIDARG;
            }
        }
        p->hResource = (HANDLE)r;
        return S_OK;
    }

    if (r->Width == 0 || r->Width > GMA9_MAX_SURFACE_DIM || r->Height > GMA9_MAX_SURFACE_DIM) {
        gma9_log("CreateResource: %ux%u too large", r->Width, r->Height);
        free_resource_mem(r);
        return E_INVALIDARG;
    }

    /* ---- video memory ---- */
    if (p->Flags.Texture || p->Flags.CubeMap || p->Flags.Volume) {
        UINT size;
        if (r->NumSub != r->MipLevels * r->Faces) {
            gma9_log("CreateResource: texture with %u surfaces, %u levels", r->NumSub, r->MipLevels);
            free_resource_mem(r);
            return E_INVALIDARG;
        }
        r->NumAllocs = 1;
        r->Allocs = (GMA9_ALLOC *)calloc(1, sizeof(GMA9_ALLOC));
        if (!r->Allocs) {
            free_resource_mem(r);
            return E_OUTOFMEMORY;
        }
        size = layout_texture(r);
        r->Allocs[0].Size = size;
        fill_allocinfo(r, r->Width, r->Height, r->Depth, r->MipLevels, r->TexPitch, size,
                       &r->Allocs[0].Info);
    } else {
        /* one allocation per surface (flip chains, render targets, depth) */
        r->NumAllocs = r->NumSub;
        r->MipLevels = 1;
        r->Allocs = (GMA9_ALLOC *)calloc(r->NumAllocs, sizeof(GMA9_ALLOC));
        if (!r->Allocs) {
            free_resource_mem(r);
            return E_OUTOFMEMORY;
        }
        for (i = 0; i < r->NumSub; i++) {
            GMA9_SUBRES *s = &r->Sub[i];
            UINT w = p->pSurfList[i].Width, h = p->pSurfList[i].Height ? p->pSurfList[i].Height : 1;
            UINT pitch = GMA9_ALIGN(gma9_format_bytes_per_row(fi, w), GMA9_PITCH_ALIGN);
            UINT rows = gma9_format_rows(fi, h), size;
            if (GMA9_IS_PLANAR(p->Format))
                rows += (rows + 1) / 2;        /* NV12 UV / YV12 V+U planes */
            size = GMA9_ALIGN(pitch * GMA9_ALIGN(rows, GMA9_HEIGHT_ALIGN), GMA9_SIZE_ALIGN);
            if (r->Flags.Primary && pitch > GMA9_MAX_PRIMARY_PITCH) {
                free_resource_mem(r);
                return E_INVALIDARG;
            }
            s->Alloc = i;
            s->Offset = 0;
            s->Width = w;
            s->Height = h;
            s->Depth = 1;
            s->Pitch = pitch;
            r->Allocs[i].Size = size;
            fill_allocinfo(r, w, h, 1, 1, pitch, size, &r->Allocs[i].Info);
            r->Allocs[i].Info.RefreshRateNum = p->RefreshRate.Numerator;
            r->Allocs[i].Info.RefreshRateDen = p->RefreshRate.Denominator;
        }
        r->TexPitch = r->Sub[0].Pitch;
    }

    n = r->NumAllocs;
    ai = (D3DDDI_ALLOCATIONINFO *)calloc(n, sizeof(*ai));
    if (!ai) {
        free_resource_mem(r);
        return E_OUTOFMEMORY;
    }
    for (i = 0; i < n; i++) {
        ai[i].pPrivateDriverData = &r->Allocs[i].Info;
        ai[i].PrivateDriverDataSize = sizeof(GMA9_ALLOCINFO);
        ai[i].VidPnSourceId = p->VidPnSourceId;
        ai[i].Flags.Primary = p->Flags.Primary ? 1 : 0;
    }
    rinfo.Version = GMA9_PRIVATE_VERSION;
    rinfo.NumAllocations = n;

    memset(&alloc, 0, sizeof(alloc));
    alloc.pPrivateDriverData = &rinfo;
    alloc.PrivateDriverDataSize = sizeof(rinfo);
    /* A kernel resource is needed for shared surfaces and primaries; asking
     * for one always is harmless and lets OpenResource work for anything. */
    alloc.hResource = p->hResource;
    alloc.NumAllocations = n;
    alloc.pAllocationInfo = ai;
    hr = dev->Cb.pfnAllocateCb(dev->hRTDevice, &alloc);
    if (FAILED(hr)) {
        gma9_log("pfnAllocateCb failed 0x%08x (fmt %u %ux%u x%u, type %u)",
                 (UINT)hr, (UINT)p->Format, r->Width, r->Height, n, r->Type);
        free(ai);
        free_resource_mem(r);
        return hr;
    }
    r->hKMResource = alloc.hKMResource;
    for (i = 0; i < n; i++)
        r->Allocs[i].hAlloc = ai[i].hAllocation;
    free(ai);

    p->hResource = (HANDLE)r;
    return S_OK;
}

HRESULT APIENTRY gma9_DestroyResource(HANDLE hDevice, HANDLE hResource)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *r = GMA9_RES(hResource);
    D3DKMT_HANDLE handles[64];
    D3DKMT_HANDLE *list = handles;
    D3DDDICB_DEALLOCATE d;
    UINT i;

    if (!r)
        return S_OK;

    /* Forget bindings so later draws do not touch freed memory. */
    for (i = 0; i < GMA9_MAX_SAMPLERS; i++)
        if (dev->Tex[i] == r)
            dev->Tex[i] = NULL;
    for (i = 0; i < GMA9_MAX_STREAMS; i++)
        if (dev->Streams[i].Res == r)
            dev->Streams[i].Res = NULL;
    if (dev->IbRes == r)
        dev->IbRes = NULL;
    if (dev->Rt == r)
        dev->Rt = NULL;
    if (dev->Ds == r)
        dev->Ds = NULL;

    if (r->NumAllocs && !r->Opened) {
        /* Commands that reference it must reach the GPU before VidMm frees it. */
        for (i = 0; i < r->NumAllocs; i++)
            if (gma9_cmd_alloc_pending(dev, &r->Allocs[i])) {
                gma9_cmd_flush(dev);
                break;
            }
        if (r->NumAllocs > 64) {
            list = (D3DKMT_HANDLE *)malloc(r->NumAllocs * sizeof(D3DKMT_HANDLE));
            if (!list)
                return E_OUTOFMEMORY;
        }
        for (i = 0; i < r->NumAllocs; i++) {
            if (r->Allocs[i].LockCount) {
                D3DDDICB_UNLOCK u;
                u.NumAllocations = 1;
                u.phAllocations = &r->Allocs[i].hAlloc;
                dev->Cb.pfnUnlockCb(dev->hRTDevice, &u);
            }
            list[i] = r->Allocs[i].hAlloc;
        }
        memset(&d, 0, sizeof(d));
        d.hResource = r->hKMResource ? r->hRTResource : NULL;
        d.NumAllocations = d.hResource ? 0 : r->NumAllocs;
        d.HandleList = d.hResource ? NULL : list;
        dev->Cb.pfnDeallocateCb(dev->hRTDevice, &d);
        if (list != handles)
            free(list);
    } else if (r->Opened && r->NumAllocs) {
        for (i = 0; i < r->NumAllocs; i++)
            if (gma9_cmd_alloc_pending(dev, &r->Allocs[i])) {
                gma9_cmd_flush(dev);
                break;
            }
    }
    dev->HwValid = FALSE;
    free_resource_mem(r);
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* OpenResource (shared surfaces, e.g. DWM redirection surfaces)       */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_OpenResource(HANDLE hDevice, D3DDDIARG_OPENRESOURCE *p)
{
    GMA9_RESOURCE *r;
    const GMA9_ALLOCINFO *info;
    UINT i;

    (void)hDevice;
    if (p->NumAllocations == 0 || !p->pOpenAllocationInfo)
        return E_INVALIDARG;
    info = (const GMA9_ALLOCINFO *)p->pOpenAllocationInfo[0].pPrivateDriverData;
    if (!info || p->pOpenAllocationInfo[0].PrivateDriverDataSize < sizeof(GMA9_ALLOCINFO) ||
        info->Version != GMA9_PRIVATE_VERSION) {
        gma9_log("OpenResource: allocation private data missing or foreign");
        return E_INVALIDARG;
    }

    r = (GMA9_RESOURCE *)calloc(1, sizeof(*r));
    if (!r)
        return E_OUTOFMEMORY;
    r->Fmt = gma9_format((D3DDDIFORMAT)info->Format);
    if (!r->Fmt) {
        free(r);
        return E_INVALIDARG;
    }
    r->hRTResource = p->hResource;
    r->hKMResource = p->hKMResource;
    r->Opened = TRUE;
    r->Format = (D3DDDIFORMAT)info->Format;
    r->Pool = D3DDDIPOOL_VIDEOMEMORY;
    r->Type = info->Type;
    r->Width = info->Width;
    r->Height = info->Height;
    r->Depth = info->Depth ? info->Depth : 1;
    r->Faces = 1;
    r->Flags.SharedResource = 1;
    if (info->Type == GMA9_ALLOC_TEXTURE)
        r->Flags.Texture = 1;
    else if (info->Type == GMA9_ALLOC_DEPTHSTENCIL)
        r->Flags.ZBuffer = 1;
    else if (info->Type == GMA9_ALLOC_PRIMARY)
        r->Flags.Primary = 1;
    if (info->Type == GMA9_ALLOC_RENDERTARGET || info->Type == GMA9_ALLOC_PRIMARY ||
        info->Type == GMA9_ALLOC_TEXTURE)
        r->Flags.RenderTarget = r->Fmt->ColorBuf ? 1 : 0;
    r->NumAllocs = p->NumAllocations;
    r->Allocs = (GMA9_ALLOC *)calloc(r->NumAllocs, sizeof(GMA9_ALLOC));
    if (!r->Allocs) {
        free_resource_mem(r);
        return E_OUTOFMEMORY;
    }

    if (r->NumAllocs == 1 && info->MipLevels > 1) {
        /* A shared mip-mapped 2D texture (cube/volume sharing is not
         * possible: GMA9_ALLOCINFO cannot describe it). */
        r->MipLevels = info->MipLevels;
        r->NumSub = r->MipLevels;
        r->Sub = (GMA9_SUBRES *)calloc(r->NumSub, sizeof(GMA9_SUBRES));
        if (!r->Sub) {
            free_resource_mem(r);
            return E_OUTOFMEMORY;
        }
        layout_texture(r);
    } else {
        r->MipLevels = 1;
        r->NumSub = r->NumAllocs;
        r->Sub = (GMA9_SUBRES *)calloc(r->NumSub, sizeof(GMA9_SUBRES));
        if (!r->Sub) {
            free_resource_mem(r);
            return E_OUTOFMEMORY;
        }
    }
    for (i = 0; i < r->NumAllocs; i++) {
        const GMA9_ALLOCINFO *ii = (const GMA9_ALLOCINFO *)p->pOpenAllocationInfo[i].pPrivateDriverData;
        r->Allocs[i].hAlloc = p->pOpenAllocationInfo[i].hAllocation;
        if (ii && p->pOpenAllocationInfo[i].PrivateDriverDataSize >= sizeof(GMA9_ALLOCINFO))
            r->Allocs[i].Info = *ii;
        else
            r->Allocs[i].Info = *info;
        r->Allocs[i].Size = r->Allocs[i].Info.Size;
        if (r->MipLevels == 1) {
            GMA9_SUBRES *s = &r->Sub[i];
            s->Alloc = i;
            s->Offset = 0;
            s->Width = r->Allocs[i].Info.Width;
            s->Height = r->Allocs[i].Info.Height;
            s->Depth = 1;
            s->Pitch = r->Allocs[i].Info.Pitch;
        }
    }
    r->TexPitch = r->Sub[0].Pitch;
    p->hResource = (HANDLE)r;
    return S_OK;
}

/* ------------------------------------------------------------------ */
/* CPU access                                                          */
/* ------------------------------------------------------------------ */
GMA9_ALLOC *gma9_sub_alloc(GMA9_RESOURCE *res, UINT sub)
{
    if (!res || res->CpuOnly || sub >= res->NumSub)
        return NULL;
    return &res->Allocs[res->Sub[sub].Alloc];
}

static HRESULT lock_alloc(GMA9_DEVICE *dev, GMA9_ALLOC *a, BOOL readOnly, BOOL doNotWait)
{
    D3DDDICB_LOCK l;
    HRESULT hr;

    if (a->LockCount) {
        a->LockCount++;
        return S_OK;
    }
    /* The lock callback only waits for work the GPU has been given. */
    if (gma9_cmd_alloc_pending(dev, a)) {
        hr = gma9_cmd_flush(dev);
        if (FAILED(hr)) return hr;
        if (gma9_cmd_alloc_pending(dev, a)) return D3DERR_WASSTILLDRAWING;
    }

    memset(&l, 0, sizeof(l));
    l.hAllocation = a->hAlloc;
    l.Flags.ReadOnly = readOnly ? 1 : 0;
    l.Flags.DonotWait = doNotWait ? 1 : 0;
    hr = dev->Cb.pfnLockCb(dev->hRTDevice, &l);
    if (FAILED(hr) || hr == D3DERR_WASSTILLDRAWING)
        return hr;
    a->pLocked = (BYTE *)l.pData;
    a->LockCount = 1;
    return S_OK;
}

static void unlock_alloc(GMA9_DEVICE *dev, GMA9_ALLOC *a)
{
    D3DDDICB_UNLOCK u;

    if (!a->LockCount)
        return;
    if (--a->LockCount)
        return;
    u.NumAllocations = 1;
    u.phAllocations = &a->hAlloc;
    dev->Cb.pfnUnlockCb(dev->hRTDevice, &u);
    a->pLocked = NULL;
}

HRESULT gma9_map_sub(GMA9_DEVICE *dev, GMA9_RESOURCE *res, UINT sub, BOOL readOnly, BYTE **ppData)
{
    GMA9_ALLOC *a;
    HRESULT hr;

    if (sub >= res->NumSub)
        return E_INVALIDARG;
    if (res->CpuOnly) {
        *ppData = res->Sub[sub].pSysMem;
        return S_OK;
    }
    a = &res->Allocs[res->Sub[sub].Alloc];
    hr = lock_alloc(dev, a, readOnly, FALSE);
    if (hr != S_OK)
        return FAILED(hr) ? hr : E_FAIL;
    *ppData = a->pLocked + res->Sub[sub].Offset;
    if (!readOnly)
        res->CpuWriteSerial++;
    return S_OK;
}

void gma9_unmap_sub(GMA9_DEVICE *dev, GMA9_RESOURCE *res, UINT sub)
{
    if (res->CpuOnly || sub >= res->NumSub)
        return;
    unlock_alloc(dev, &res->Allocs[res->Sub[sub].Alloc]);
    if (res->Type == GMA9_ALLOC_TEXTURE)
        dev->NeedMapFlush = TRUE;
}

HRESULT APIENTRY gma9_Lock(HANDLE hDevice, D3DDDIARG_LOCK *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *r = GMA9_RES(p->hResource);
    GMA9_SUBRES *s;
    BYTE *base;
    HRESULT hr;

    if (!r || p->SubResourceIndex >= r->NumSub)
        return E_INVALIDARG;
    s = &r->Sub[p->SubResourceIndex];

    if (r->CpuOnly) {
        base = s->pSysMem;
    } else {
        GMA9_ALLOC *a = &r->Allocs[s->Alloc];
        if (p->Flags.NotifyOnly)
            return S_OK;
        hr = lock_alloc(dev, a, p->Flags.ReadOnly, p->Flags.DoNotWait);
        if (hr == D3DERR_WASSTILLDRAWING)
            return D3DERR_WASSTILLDRAWING;
        if (FAILED(hr)) {
            gma9_log("Lock: pfnLockCb failed 0x%08x", (UINT)hr);
            return hr;
        }
        base = a->pLocked + s->Offset;
        if (!p->Flags.ReadOnly)
            r->CpuWriteSerial++;
    }

    if (p->Flags.RangeValid && (r->Type == GMA9_ALLOC_VERTEXBUFFER || r->Type == GMA9_ALLOC_INDEXBUFFER)) {
        base += p->Range.Offset;
    } else if (p->Flags.AreaValid) {
        UINT bx = (UINT)p->Area.left / r->Fmt->BlockDim, by = (UINT)p->Area.top / r->Fmt->BlockDim;
        base += by * s->Pitch + bx * r->Fmt->BlockBytes;
    } else if (p->Flags.BoxValid) {
        UINT bx = p->Box.Left / r->Fmt->BlockDim, by = p->Box.Top / r->Fmt->BlockDim;
        base += p->Box.Front * s->SlicePitch + by * s->Pitch + bx * r->Fmt->BlockBytes;
    }
    p->pSurfData = base;
    p->Pitch = s->Pitch;
    p->SlicePitch = s->SlicePitch ? s->SlicePitch : s->Pitch * gma9_format_rows(r->Fmt, s->Height);
    return S_OK;
}

HRESULT APIENTRY gma9_Unlock(HANDLE hDevice, CONST D3DDDIARG_UNLOCK *p)
{
    GMA9_DEVICE *dev = GMA9_DEV(hDevice);
    GMA9_RESOURCE *r = GMA9_RES(p->hResource);

    if (!r || p->SubResourceIndex >= r->NumSub)
        return E_INVALIDARG;
    if (r->CpuOnly || p->Flags.NotifyOnly)
        return S_OK;
    gma9_unmap_sub(dev, r, p->SubResourceIndex);
    return S_OK;
}

HRESULT APIENTRY gma9_GetPitch(HANDLE hDevice, D3DDDIARG_GETPITCH *p)
{
    GMA9_RESOURCE *r = GMA9_RES(p->hResource);
    (void)hDevice;
    if (!r || p->SubResourceIndex >= r->NumSub)
        return E_INVALIDARG;
    p->Pitch = r->Sub[p->SubResourceIndex].Pitch;
    return S_OK;
}

/*
 * gma9umd.h - internal header of the gma9 D3D9 user-mode display driver.
 *
 * Target: Windows 7 x86, WDK 7.1 (MSVC 2008, C89 style: declarations at the
 * top of a block, no VLAs, no designated initialisers).
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#ifndef GMA9UMD_H
#define GMA9UMD_H

#ifndef D3D_UMD_INTERFACE_VERSION
#define D3D_UMD_INTERFACE_VERSION D3D_UMD_INTERFACE_VERSION_WIN7
#endif

#include <windows.h>
#include <d3d9.h>
#include <d3dumddi.h>
#include <d3dhal.h>
#include <stdlib.h>
#include <string.h>

#include "gma9_shared.h"
#include "gma9_shader.h"

/* ------------------------------------------------------------------ */
/* Limits                                                              */
/* ------------------------------------------------------------------ */
#define GMA9_MAX_SAMPLERS       16      /* D3D9 pixel samplers; hw has 8 */
#define GMA9_HW_SAMPLERS        8
#define GMA9_MAX_STREAMS        16
#define GMA9_MAX_VS_CONST_F     256
#define GMA9_MAX_PS_CONST_F     32
#define GMA9_MAX_LIGHTS         8
#define GMA9_MAX_RS             256
#define GMA9_MAX_TSS            40
#define GMA9_MAX_DECL_ELEMS     64
#define GMA9_GUARDBAND          8.0f    /* clip at +-8 viewport sizes */

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */
void gma9_log(const char *fmt, ...);
/* Logs at most once per call site (unknown caps, unsupported states). */
#define GMA9_LOG_ONCE(args) do { static int s_done_; if (!s_done_) { s_done_ = 1; gma9_log args; } } while (0)

/* ------------------------------------------------------------------ */
/* Adapter                                                             */
/* ------------------------------------------------------------------ */
typedef struct GMA9_ADAPTER {
    HANDLE                  hRTAdapter;
    D3DDDI_ADAPTERCALLBACKS Cb;
    GMA9_ADAPTER_INFO       Info;
    BOOL                    HaveInfo;
    BOOL                    Enable3D;
    UINT                    Interface;
    UINT                    Version;
} GMA9_ADAPTER;

/* ------------------------------------------------------------------ */
/* Resources                                                           */
/* ------------------------------------------------------------------ */
/* Release builds keep no UMD log, no shader or texture dumps (0.4.0).
 * Build with -DGMA9_UMD_LOG=1 to get %ProgramData%\gma9umd.log back. */
#ifndef GMA9_UMD_LOG
#define GMA9_UMD_LOG 0
#endif

/* Video surface formats (FOURCC), used as plain surfaces only: they are
 * filled by the CPU and converted to RGB in Blt (StretchRect). */
#define GMA9_FOURCC(a, b, c, d) ((UINT)(BYTE)(a) | ((UINT)(BYTE)(b) << 8) | \
                                 ((UINT)(BYTE)(c) << 16) | ((UINT)(BYTE)(d) << 24))
#define GMA9FMT_YUY2 ((D3DDDIFORMAT)GMA9_FOURCC('Y', 'U', 'Y', '2'))
#define GMA9FMT_UYVY ((D3DDDIFORMAT)GMA9_FOURCC('U', 'Y', 'V', 'Y'))
#define GMA9FMT_NV12 ((D3DDDIFORMAT)GMA9_FOURCC('N', 'V', '1', '2'))
#define GMA9FMT_YV12 ((D3DDDIFORMAT)GMA9_FOURCC('Y', 'V', '1', '2'))
#define GMA9_IS_YUV(f) ((f) == GMA9FMT_YUY2 || (f) == GMA9FMT_UYVY || (f) == GMA9FMT_NV12 || (f) == GMA9FMT_YV12)
#define GMA9_IS_PLANAR(f) ((f) == GMA9FMT_NV12 || (f) == GMA9FMT_YV12)

typedef struct GMA9_FORMATINFO {
    D3DDDIFORMAT Format;
    UINT  Bpp;          /* bits per pixel; block formats: bits per block / 16 */
    UINT  BlockBytes;   /* bytes per pixel, or per 4x4 block */
    UINT  BlockDim;     /* 1, or 4 for DXTn */
    UINT  Map3;         /* MAPSURF_x | MT_x for MAP_STATE MS3, 0 = not a texture */
    UINT  ColorBuf;     /* COLOR_BUF_x | 0x80000000 if renderable, 0 if not */
    UINT  DepthBuf;     /* DEPTH_FRMT_x | 0x80000000 if a depth format */
    UINT  BltDepth;     /* BR13 colour depth bits for the blitter, ~0 = none */
} GMA9_FORMATINFO;

typedef struct GMA9_ALLOC {
    D3DKMT_HANDLE   hAlloc;
    UINT            Size;
    UINT            LastBatch;      /* dev->BatchId when last referenced */
    UINT            LastWriteBatch;
    UINT            LockCount;
    BYTE           *pLocked;
    GMA9_ALLOCINFO  Info;
} GMA9_ALLOC;

typedef struct GMA9_SUBRES {
    UINT  Alloc;        /* index into Res->Allocs (GPU resources) */
    UINT  Offset;       /* bytes from the start of the allocation */
    UINT  Width, Height, Depth;
    UINT  Pitch;        /* bytes per row of pixels (or of 4x4 blocks) */
    UINT  SlicePitch;   /* bytes between volume slices */
    UINT  Level, Face;
    BYTE *pSysMem;      /* CPU memory for SYSTEMMEM / user-memory resources */
} GMA9_SUBRES;

typedef struct GMA9_RESOURCE {
    HANDLE               hRTResource;
    D3DKMT_HANDLE        hKMResource;
    D3DDDIFORMAT         Format;
    const GMA9_FORMATINFO *Fmt;
    D3DDDI_POOL          Pool;
    D3DDDI_RESOURCEFLAGS Flags;
    UINT                 Type;          /* GMA9_ALLOC_TYPE */
    UINT                 Width, Height, Depth;
    UINT                 MipLevels;
    UINT                 Faces;         /* 6 for cube maps */
    UINT                 NumSub;
    GMA9_SUBRES         *Sub;
    UINT                 NumAllocs;
    GMA9_ALLOC          *Allocs;
    BOOL                 CpuOnly;       /* no kernel allocation: Sub[].pSysMem */
    BYTE                *pOwnedMem;     /* malloc'd backing for CpuOnly buffers */
    BOOL                 Opened;        /* came from OpenResource */
    UINT                 VidPnSourceId;
    UINT                 TexPitch;      /* pitch used for MS4 (textures) */
    UINT                 CubeDim;       /* power-of-two edge for cube layout */
    UINT                 CpuWriteSerial;/* bumps when the CPU writes it */
} GMA9_RESOURCE;

/* ------------------------------------------------------------------ */
/* Shaders, declarations, queries                                      */
/* ------------------------------------------------------------------ */
typedef struct GMA9_PSHADER {
    GMA9_FP  Fp;
    UINT     Serial;
} GMA9_PSHADER;

typedef struct GMA9_VSHADER {
    GMA9_VS  Vs;
} GMA9_VSHADER;

typedef struct GMA9_DECL {
    UINT                 NumElems;
    D3DDDIVERTEXELEMENT  Elems[GMA9_MAX_DECL_ELEMS];
    BOOL                 PreTransformed;    /* has POSITIONT */
} GMA9_DECL;

typedef struct GMA9_QUERY {
    D3DDDIQUERYTYPE Type;
    HANDLE          hRTQuery;
    D3DKMT_HANDLE   hKMResource;
    GMA9_ALLOC      Alloc;              /* 4 KiB marker target */
    UINT            Issued;             /* 0 = never issued */
    UINT            Batch;              /* batch that holds the marker */
    BOOL            Signaled;
    UINT            Counter;
} GMA9_QUERY;

/* ------------------------------------------------------------------ */
/* Vertex streams                                                      */
/* ------------------------------------------------------------------ */
typedef struct GMA9_STREAM {
    GMA9_RESOURCE *Res;         /* or NULL with pUm */
    const BYTE    *pUm;         /* user-memory stream (SetStreamSourceUm) */
    UINT           Offset;
    UINT           Stride;
    UINT           Divider;     /* SetStreamSourceFreq (instancing ignored) */
} GMA9_STREAM;

/* ------------------------------------------------------------------ */
/* Cached hardware state (lazy emission, see umd_emit.c)              */
/* ------------------------------------------------------------------ */
typedef struct GMA9_HWSTATE {
    UINT   S1, S2, S3, S4, S5, S6, S7;
    UINT   Modes4;
    UINT   BlendColor, FogColor;
    UINT   Iab;
    UINT   ScissorEnable;
    UINT   ScissorRect[2];
    UINT   DstBufVars;
    GMA9_RESOURCE *ColorRes; UINT ColorSub;
    GMA9_RESOURCE *DepthRes; UINT DepthSub;
    UINT   DrawRect[2];             /* width/height */
    UINT   NumMaps;
    UINT   MapMask;
    GMA9_RESOURCE *MapRes[GMA9_HW_SAMPLERS];
    UINT   Ms3[GMA9_HW_SAMPLERS], Ms4[GMA9_HW_SAMPLERS];
    UINT   SamplerMask;
    UINT   Ss[GMA9_HW_SAMPLERS][3];
    UINT   NumConsts;
    float  Consts[GMA9_FP_MAX_CONSTANTS][4];
    const GMA9_FP *Program;
    UINT   ProgramSerial;
} GMA9_HWSTATE;

/* Vertex layout derived for a draw (umd_emit.c computes, umd_draw.c uses) */
typedef struct GMA9_VLAYOUT {
    UINT  S2, S4;
    UINT  Dwords;               /* per vertex */
    BOOL  Diffuse, Specular, Fog, PointSize, VertexFog;
    UINT  TexSize[8];           /* 0 = not present, else 1..4 components sent */
} GMA9_VLAYOUT;

enum { GMA9_ENGINE_NONE = 0, GMA9_ENGINE_2D, GMA9_ENGINE_3D };

/* ------------------------------------------------------------------ */
/* Device                                                              */
/* ------------------------------------------------------------------ */
typedef struct GMA9_DEVICE {
    GMA9_ADAPTER            *Adapter;
    HANDLE                   hRTDevice;
    D3DDDI_DEVICECALLBACKS   Cb;
    HANDLE                   hContext;
    UINT                     Interface;

    /* command buffer (umd_cmdbuf.c) */
    UINT                    *pCmd;
    UINT                     CmdSizeDw;         /* usable dwords (tail reserve removed) */
    UINT                     CmdUsedDw;
    D3DDDI_ALLOCATIONLIST   *pAllocList;
    UINT                     AllocListSize;
    UINT                     AllocUsed;
    D3DDDI_PATCHLOCATIONLIST *pPatchList;
    UINT                     PatchListSize;
    UINT                     PatchUsed;
    UINT                     BatchId;           /* id of the batch being built */
    UINT                     DrawLogged;        /* 0.3.10 draw samples written */
    UINT                     Engine;            /* GMA9_ENGINE_* of last command */
    BOOL                     InFlush;
    BOOL                     NeedMapFlush;      /* texture cache invalidate before next draw */

    /* hardware state cache */
    GMA9_HWSTATE             Hw;
    BOOL                     HwValid;           /* FALSE after every flush */

    /* D3D state */
    DWORD                    Rs[GMA9_MAX_RS];
    DWORD                    Tss[GMA9_MAX_SAMPLERS][GMA9_MAX_TSS];
    GMA9_RESOURCE           *Tex[GMA9_MAX_SAMPLERS];
    GMA9_RESOURCE           *Rt;
    UINT                     RtSub;
    GMA9_RESOURCE           *Ds;
    D3DDDIARG_VIEWPORTINFO   Vp;
    float                    MinZ, MaxZ;
    RECT                     Scissor;

    GMA9_PSHADER            *Ps;
    GMA9_VSHADER            *Vs;
    GMA9_DECL               *Decl;
    float                    PsConstF[GMA9_MAX_PS_CONST_F][4];
    float                    VsConstF[GMA9_MAX_VS_CONST_F][4];
    int                      VsConstI[16][4];
    UINT                     VsConstB[16];

    GMA9_STREAM              Streams[GMA9_MAX_STREAMS];
    GMA9_RESOURCE           *IbRes;
    const BYTE              *pIbUm;
    UINT                     IbStride;

    /* fixed function */
    D3DMATRIX                World, View, Proj, TexXf[8];
    D3DDDIARG_SETMATERIAL    Material;
    D3DDDI_LIGHT             Light[GMA9_MAX_LIGHTS];
    BOOL                     LightEnabled[GMA9_MAX_LIGHTS];
    GMA9_FF_STATE            FfKey;
    GMA9_FP                  FfFp;
    BOOL                     FfValid;
    UINT                     FfSerial;
    UINT                     NextSerial;
    GMA9_RESOURCE           *DummyTex;          /* 4x4 black, for unbound samplers */

    /* scratch for vertex processing (umd_draw.c) */
    float                   *VtxScratch;        /* [n][GMA9_VSOUT_COUNT][4] */
    UINT                     VtxScratchCount;
    BYTE                    *Clip;              /* per-vertex clip codes */
    void                    *DrawCtx;           /* umd_draw.c output buckets */
} GMA9_DEVICE;

/* ------------------------------------------------------------------ */
/* umd_main.c                                                          */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_GetCaps(HANDLE hAdapter, CONST D3DDDIARG_GETCAPS *pCaps);

/* ------------------------------------------------------------------ */
/* umd_device.c                                                        */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_CreateDevice(HANDLE hAdapter, D3DDDIARG_CREATEDEVICE *pArg);

/* ------------------------------------------------------------------ */
/* umd_cmdbuf.c                                                        */
/* ------------------------------------------------------------------ */
void    gma9_cmd_init(GMA9_DEVICE *dev, void *cmd, UINT cmdBytes,
                      D3DDDI_ALLOCATIONLIST *al, UINT alSize,
                      D3DDDI_PATCHLOCATIONLIST *pl, UINT plSize);
HRESULT gma9_cmd_flush(GMA9_DEVICE *dev);
/* Make room; may flush. Returns FALSE if the request can never fit. */
BOOL    gma9_cmd_space(GMA9_DEVICE *dev, UINT dwords, UINT allocs, UINT patches);
UINT   *gma9_cmd_ptr(GMA9_DEVICE *dev);
void    gma9_cmd_advance(GMA9_DEVICE *dev, UINT dwords);
void    gma9_cmd_dword(GMA9_DEVICE *dev, UINT v);
/* Writes a 0 dword and a patch entry for alloc+offset (offset may carry
 * low flag bits). Space for 1 dword, 1 alloc and 1 patch must be reserved. */
void    gma9_cmd_reloc(GMA9_DEVICE *dev, GMA9_ALLOC *alloc, UINT offset, BOOL write);
UINT    gma9_cmd_ref_alloc(GMA9_DEVICE *dev, GMA9_ALLOC *alloc, BOOL write);
void    gma9_cmd_engine(GMA9_DEVICE *dev, UINT engine);
void    gma9_cmd_flush_caches(GMA9_DEVICE *dev, BOOL mapCache);
BOOL    gma9_cmd_alloc_pending(GMA9_DEVICE *dev, const GMA9_ALLOC *alloc);

/* ------------------------------------------------------------------ */
/* umd_resource.c                                                      */
/* ------------------------------------------------------------------ */
const GMA9_FORMATINFO *gma9_format(D3DDDIFORMAT f);
UINT    gma9_format_bytes_per_row(const GMA9_FORMATINFO *fi, UINT width);
UINT    gma9_format_rows(const GMA9_FORMATINFO *fi, UINT height);
HRESULT APIENTRY gma9_CreateResource(HANDLE hDevice, D3DDDIARG_CREATERESOURCE *pArg);
HRESULT APIENTRY gma9_DestroyResource(HANDLE hDevice, HANDLE hResource);
HRESULT APIENTRY gma9_OpenResource(HANDLE hDevice, D3DDDIARG_OPENRESOURCE *pArg);
HRESULT APIENTRY gma9_Lock(HANDLE hDevice, D3DDDIARG_LOCK *pArg);
HRESULT APIENTRY gma9_Unlock(HANDLE hDevice, CONST D3DDDIARG_UNLOCK *pArg);
HRESULT APIENTRY gma9_GetPitch(HANDLE hDevice, D3DDDIARG_GETPITCH *pArg);
/* CPU mapping of one subresource for internal copies (waits for the GPU). */
HRESULT gma9_map_sub(GMA9_DEVICE *dev, GMA9_RESOURCE *res, UINT sub, BOOL readOnly, BYTE **ppData);
void    gma9_unmap_sub(GMA9_DEVICE *dev, GMA9_RESOURCE *res, UINT sub);
GMA9_ALLOC *gma9_sub_alloc(GMA9_RESOURCE *res, UINT sub);

/* ------------------------------------------------------------------ */
/* umd_blt.c                                                           */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_Blt(HANDLE hDevice, CONST D3DDDIARG_BLT *pArg);
HRESULT APIENTRY gma9_ColorFill(HANDLE hDevice, CONST D3DDDIARG_COLORFILL *pArg);
HRESULT APIENTRY gma9_DepthFill(HANDLE hDevice, CONST D3DDDIARG_DEPTHFILL *pArg);
HRESULT APIENTRY gma9_Clear(HANDLE hDevice, CONST D3DDDIARG_CLEAR *pArg, UINT NumRect, CONST RECT *pRect);
HRESULT APIENTRY gma9_BufBlt(HANDLE hDevice, CONST D3DDDIARG_BUFFERBLT *pArg);
HRESULT APIENTRY gma9_TexBlt(HANDLE hDevice, CONST D3DDDIARG_TEXBLT *pArg);
HRESULT APIENTRY gma9_VolBlt(HANDLE hDevice, CONST D3DDDIARG_VOLUMEBLT *pArg);
HRESULT APIENTRY gma9_Present(HANDLE hDevice, CONST D3DDDIARG_PRESENT *pArg);
HRESULT gma9_ColorFillRect(GMA9_DEVICE *dev, GMA9_RESOURCE *res, UINT sub, const RECT *rc, UINT value, BOOL writeRgb, BOOL writeAlpha);
HRESULT APIENTRY gma9_GenerateMipSubLevels(HANDLE hDevice, CONST D3DDDIARG_GENERATEMIPSUBLEVELS *pArg);
/* Pack a D3DCOLOR into the pixel format (for fills). */
UINT    gma9_pack_color(D3DDDIFORMAT fmt, D3DCOLOR c);

/* ------------------------------------------------------------------ */
/* umd_state.c                                                         */
/* ------------------------------------------------------------------ */
void    gma9_state_init(GMA9_DEVICE *dev);
void    gma9_fill_state_funcs(D3DDDI_DEVICEFUNCS *f);

/* ------------------------------------------------------------------ */
/* umd_emit.c                                                          */
/* ------------------------------------------------------------------ */
/* Emits all changed 3D state for the next draw. Returns the program in
 * use and the vertex layout, or NULL if the draw cannot be done. */
/* Reserves space for the state plus extraDwords of primitive data (and
 * one allocation/patch spare), so nothing flushes between the two.
 * backStencil selects the D3DRS_CCW_STENCIL* set (two-sided stencil is
 * done as two passes, see umd_draw.c). */
const GMA9_FP *gma9_emit_state(GMA9_DEVICE *dev, GMA9_VLAYOUT *vl, BOOL backStencil, UINT extraDwords);
/* Number of dwords gma9_emit_state can need at most (for reservation). */
#define GMA9_EMIT_MAX_DWORDS    (73 + 2 + 3 * GMA9_HW_SAMPLERS * 2 + 2 + 4 * GMA9_FP_MAX_CONSTANTS + GMA9_FP_MAX_DWORDS)
#define GMA9_EMIT_MAX_PATCHES   (2 + GMA9_HW_SAMPLERS)
const GMA9_FP *gma9_current_fp(GMA9_DEVICE *dev);
/* Vertex layout the hardware expects for a program (no emission). */
/* FVF specular alpha / shader oFog. No pixel table fog. */
#define GMA9_VERTEX_FOG(d) ((d)->Rs[D3DDDIRS_FOGENABLE] != 0 && (d)->Rs[D3DDDIRS_FOGTABLEMODE] == 0)
void gma9_vertex_layout(const GMA9_FP *fp, GMA9_VLAYOUT *vl, BOOL vertexFog);

/* ------------------------------------------------------------------ */
/* umd_draw.c                                                          */
/* ------------------------------------------------------------------ */
HRESULT APIENTRY gma9_DrawPrimitive(HANDLE hDevice, CONST D3DDDIARG_DRAWPRIMITIVE *pArg, CONST UINT *pFlags);
HRESULT APIENTRY gma9_DrawPrimitive2(HANDLE hDevice, CONST D3DDDIARG_DRAWPRIMITIVE2 *pArg);
HRESULT APIENTRY gma9_DrawIndexedPrimitive(HANDLE hDevice, CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE *pArg);
HRESULT APIENTRY gma9_DrawIndexedPrimitive2(HANDLE hDevice, CONST D3DDDIARG_DRAWINDEXEDPRIMITIVE2 *pArg,
                                            UINT dwIndicesSize, CONST VOID *pIndexBuffer, CONST UINT *pFlags);
void    gma9_draw_free(GMA9_DEVICE *dev);

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */
#define GMA9_DEV(h)     ((GMA9_DEVICE *)(h))
#define GMA9_RES(h)     ((GMA9_RESOURCE *)(h))
#define GMA9_MIN(a, b)  ((a) < (b) ? (a) : (b))
#define GMA9_MAX(a, b)  ((a) > (b) ? (a) : (b))

static __inline float gma9_dw2f(DWORD d) { float f; memcpy(&f, &d, 4); return f; }
static __inline DWORD gma9_f2dw(float f) { DWORD d; memcpy(&d, &f, 4); return d; }

#endif /* GMA9UMD_H */

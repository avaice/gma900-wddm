/*
 * umd_main.c - DLL entry, OpenAdapter and adapter-level DDIs (GetCaps).
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include "gma9umd.h"
#include <stdio.h>
#include <stdarg.h>

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */
/* Lines also go to %ProgramData%\gma9umd.log, so DWM's failures can be
 * read in safe mode without a debugger (SaveLog.cmd prints the tail).
 * Each line is one appending WriteFile; the file restarts past 512 KB. */
static void gma9_log_file(const char *line, int len)
{
    static char path[MAX_PATH];
    static char exe[64];
    static int ready;
    char head[128];
    HANDLE h;
    DWORD done, size;
    int n;

    if (!ready) {
        char full[MAX_PATH];
        const char *base;
        DWORD k = ExpandEnvironmentStringsA("%ProgramData%\\gma9umd.log", path, sizeof(path));
        if (k == 0 || k > sizeof(path) || path[0] == '%')
            lstrcpynA(path, "C:\\ProgramData\\gma9umd.log", sizeof(path));
        k = GetModuleFileNameA(NULL, full, sizeof(full));
        full[k < sizeof(full) ? k : sizeof(full) - 1] = 0;
        base = strrchr(full, '\\');
        lstrcpynA(exe, base ? base + 1 : full, sizeof(exe));
        ready = 1;
    }
    h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    size = GetFileSize(h, NULL);
    if (size != INVALID_FILE_SIZE && size > 512u * 1024u) {
        CloseHandle(h);
        h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE)
            return;
    }
    n = _snprintf(head, sizeof(head) - 1, "%10lu %s:%lu ", (unsigned long)GetTickCount(), exe,
                  (unsigned long)GetCurrentProcessId());
    if (n < 0) n = 0;
    head[sizeof(head) - 1] = 0;
    /* One write per line keeps lines from different processes whole. */
    {
        char buf[640];
        int hl = n < (int)sizeof(buf) ? n : 0;
        int ll = len < (int)sizeof(buf) - hl ? len : (int)sizeof(buf) - hl;
        memcpy(buf, head, hl);
        memcpy(buf + hl, line, ll);
        WriteFile(h, buf, (DWORD)(hl + ll), &done, NULL);
    }
    CloseHandle(h);
}

void gma9_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    int n;

#if !GMA9_UMD_LOG
    (void)fmt;
    return;
#endif
    memcpy(buf, "gma9umd: ", 9);
    va_start(ap, fmt);
    n = _vsnprintf(buf + 9, sizeof(buf) - 12, fmt, ap);
    va_end(ap);
    if (n < 0 || n > (int)sizeof(buf) - 12)
        n = (int)sizeof(buf) - 12;
    buf[9 + n] = '\r';
    buf[10 + n] = '\n';
    buf[11 + n] = 0;
    OutputDebugStringA(buf);
    gma9_log_file(buf + 9, n + 2);
}

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(hInst);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Formats                                                             */
/* ------------------------------------------------------------------ */
#define OP_TEX      (FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_VOLUMETEXTURE)
#define OP_RT       (FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_SAME_FORMAT_RENDERTARGET)
#define OP_PLAIN    (FORMATOP_OFFSCREENPLAIN | FORMATOP_CONVERT_TO_ARGB)
#define OP_DISPLAY  (FORMATOP_DISPLAYMODE | FORMATOP_3DACCELERATION)
#define OP_Z        (FORMATOP_ZSTENCIL | FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH)

typedef struct { D3DDDIFORMAT Format; UINT Ops3D; UINT Ops2D; } GMA9_FMTOP;

/* Ops3D is reported when Enable3D is set, Ops2D otherwise. Without 3D the
 * runtime sees no 3D-accelerated display format, so no HAL device can be
 * created and DWM stays in Basic mode, but CDD (which only creates
 * surfaces, blits and presents) keeps working. */
static const GMA9_FMTOP g_formats[] = {
    { D3DDDIFMT_X8R8G8B8, OP_TEX | OP_RT | OP_PLAIN | FORMATOP_SRGBREAD | FORMATOP_SRGBWRITE | OP_DISPLAY | FORMATOP_MEMBEROFGROUP_ARGB |
                          FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET,
                          FORMATOP_OFFSCREENPLAIN | FORMATOP_CONVERT_TO_ARGB | FORMATOP_DISPLAYMODE },
    /* Win7 d3d9 rejects the HAL if an alpha format advertises
     * FORMATOP_3DACCELERATION. ARGB is a texture/back buffer on XRGB. */
    { D3DDDIFMT_A8R8G8B8, OP_TEX | OP_RT | OP_PLAIN | FORMATOP_SRGBREAD | FORMATOP_SRGBWRITE | FORMATOP_MEMBEROFGROUP_ARGB |
                          FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET,
                          FORMATOP_OFFSCREENPLAIN | FORMATOP_CONVERT_TO_ARGB },
    { D3DDDIFMT_R5G6B5,   OP_TEX | OP_RT | OP_PLAIN | OP_DISPLAY,
                          FORMATOP_OFFSCREENPLAIN | FORMATOP_CONVERT_TO_ARGB | FORMATOP_DISPLAYMODE },
    { D3DDDIFMT_X1R5G5B5, OP_TEX | OP_RT | OP_PLAIN | FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET,
                          FORMATOP_OFFSCREENPLAIN | FORMATOP_CONVERT_TO_ARGB },
    { D3DDDIFMT_A1R5G5B5, OP_TEX | OP_RT | OP_PLAIN | FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET,
                          FORMATOP_OFFSCREENPLAIN | FORMATOP_CONVERT_TO_ARGB },
    { D3DDDIFMT_A4R4G4B4, OP_TEX | OP_RT | OP_PLAIN,
                          FORMATOP_OFFSCREENPLAIN | FORMATOP_CONVERT_TO_ARGB },
    /* Sampling only: Gen3 has no ABGR colour buffer format. TODO(hw): 10level9
     * may insist on R8G8B8A8 render targets for feature level 9_1. */
    { D3DDDIFMT_A8B8G8R8, OP_TEX | FORMATOP_OFFSCREENPLAIN, FORMATOP_OFFSCREENPLAIN },
    { D3DDDIFMT_X8B8G8R8, OP_TEX | FORMATOP_OFFSCREENPLAIN, FORMATOP_OFFSCREENPLAIN },
    { D3DDDIFMT_A8,       OP_TEX | FORMATOP_OFFSCREENPLAIN, FORMATOP_OFFSCREENPLAIN },
    { D3DDDIFMT_L8,       OP_TEX | FORMATOP_OFFSCREENPLAIN, FORMATOP_OFFSCREENPLAIN },
    { D3DDDIFMT_A8L8,     OP_TEX | FORMATOP_OFFSCREENPLAIN, FORMATOP_OFFSCREENPLAIN },
    { D3DDDIFMT_L16,      OP_TEX | FORMATOP_OFFSCREENPLAIN, FORMATOP_OFFSCREENPLAIN },
    { D3DDDIFMT_V8U8,     FORMATOP_TEXTURE | FORMATOP_BUMPMAP, 0 },
    { D3DDDIFMT_V16U16,   FORMATOP_TEXTURE | FORMATOP_BUMPMAP, 0 },
    { D3DDDIFMT_Q8W8V8U8, FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_BUMPMAP, 0 },
    { D3DDDIFMT_DXT1,     FORMATOP_SRGBREAD | FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_OFFSCREENPLAIN, FORMATOP_OFFSCREENPLAIN },
    { D3DDDIFMT_DXT2,     FORMATOP_SRGBREAD | FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_OFFSCREENPLAIN, 0 },
    { D3DDDIFMT_DXT3,     FORMATOP_SRGBREAD | FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_OFFSCREENPLAIN, FORMATOP_OFFSCREENPLAIN },
    { D3DDDIFMT_DXT4,     FORMATOP_SRGBREAD | FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_OFFSCREENPLAIN, 0 },
    { D3DDDIFMT_DXT5,     FORMATOP_SRGBREAD | FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_OFFSCREENPLAIN, FORMATOP_OFFSCREENPLAIN },
    /* video: CPU-filled plain surfaces, StretchRect converts to RGB */
    { GMA9FMT_YUY2, OP_PLAIN, OP_PLAIN },
    { GMA9FMT_UYVY, OP_PLAIN, OP_PLAIN },
    { GMA9FMT_NV12, OP_PLAIN, OP_PLAIN },
    { GMA9FMT_YV12, OP_PLAIN, OP_PLAIN },
    { D3DDDIFMT_D16,      OP_Z, 0 },
    { D3DDDIFMT_D16_LOCKABLE, OP_Z, 0 },
    { D3DDDIFMT_D24S8,    OP_Z, 0 },
    { D3DDDIFMT_D24X8,    OP_Z, 0 },
};
#define NUM_FORMATS (sizeof(g_formats) / sizeof(g_formats[0]))

static UINT fmt_ops(const GMA9_ADAPTER *a, UINT i)
{
    return a->Enable3D ? g_formats[i].Ops3D : g_formats[i].Ops2D;
}

static UINT num_reported_formats(const GMA9_ADAPTER *a)
{
    UINT i, n = 0;
    for (i = 0; i < NUM_FORMATS; i++)
        if (fmt_ops(a, i))
            n++;
    return n;
}

/* ------------------------------------------------------------------ */
/* D3DCAPS9                                                            */
/* ------------------------------------------------------------------ */
/* Win7 SP1 x86 validates this DDI bit independently of the public
 * FOGANDSPECULARALPHA bit for Shader Model 2.0. */
#define GMA9_DDI_FOGINFVF 0x00002000u

static void fill_caps9(const GMA9_ADAPTER *a, D3DCAPS9 *c)
{
    UINT maxTex = a->Info.MaxTextureSize ? a->Info.MaxTextureSize : 2048;

    memset(c, 0, sizeof(*c));
    c->DeviceType = D3DDEVTYPE_HAL;
    c->Caps = 0;
    c->Caps2 = D3DCAPS2_DYNAMICTEXTURES;
    if (a->Enable3D) c->Caps2 |= D3DCAPS2_FULLSCREENGAMMA;
    c->Caps3 = D3DCAPS3_ALPHA_FULLSCREEN_FLIP_OR_DISCARD | D3DCAPS3_COPY_TO_VIDMEM |
               D3DCAPS3_COPY_TO_SYSTEMMEM;
    c->PresentationIntervals = D3DPRESENT_INTERVAL_IMMEDIATE | D3DPRESENT_INTERVAL_ONE;
    c->CursorCaps = 0;

    c->DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY |
                 D3DDEVCAPS_TLVERTEXSYSTEMMEMORY | D3DDEVCAPS_TLVERTEXVIDEOMEMORY |
                 D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX |
                 D3DDEVCAPS_CANRENDERAFTERFLIP | D3DDEVCAPS_TEXTURENONLOCALVIDMEM |
                 D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX |
                 D3DDEVCAPS_FLOATTLVERTEX | D3DDEVCAPS_CANBLTSYSTONONLOCAL;
    if (a->Enable3D)
        /* Vertex work is done on the CPU inside this driver, like Intel's
         * own GMA 900 driver; to the runtime it is "hardware" T&L. */
        c->DevCaps |= D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_HWRASTERIZATION;

    c->PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW |
                           D3DPMISCCAPS_CULLCCW | D3DPMISCCAPS_COLORWRITEENABLE |
                           D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_TSSARGTEMP |
                           D3DPMISCCAPS_SEPARATEALPHABLEND | D3DPMISCCAPS_PERSTAGECONSTANT |
                           D3DPMISCCAPS_FOGANDSPECULARALPHA;
    if (a->Enable3D)
        c->PrimitiveMiscCaps |= GMA9_DDI_FOGINFVF;
    c->RasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_MIPMAPLODBIAS |
                    D3DPRASTERCAPS_ANISOTROPY | D3DPRASTERCAPS_SCISSORTEST |
                    D3DPRASTERCAPS_DEPTHBIAS | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS |
                    D3DPRASTERCAPS_COLORPERSPECTIVE;
    c->ZCmpCaps = D3DPCMPCAPS_NEVER | D3DPCMPCAPS_LESS | D3DPCMPCAPS_EQUAL | D3DPCMPCAPS_LESSEQUAL |
                  D3DPCMPCAPS_GREATER | D3DPCMPCAPS_NOTEQUAL | D3DPCMPCAPS_GREATEREQUAL |
                  D3DPCMPCAPS_ALWAYS;
    c->AlphaCmpCaps = c->ZCmpCaps;
    c->SrcBlendCaps = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE | D3DPBLENDCAPS_SRCCOLOR |
                      D3DPBLENDCAPS_INVSRCCOLOR | D3DPBLENDCAPS_SRCALPHA | D3DPBLENDCAPS_INVSRCALPHA |
                      D3DPBLENDCAPS_DESTALPHA | D3DPBLENDCAPS_INVDESTALPHA | D3DPBLENDCAPS_DESTCOLOR |
                      D3DPBLENDCAPS_INVDESTCOLOR | D3DPBLENDCAPS_SRCALPHASAT |
                      D3DPBLENDCAPS_BOTHSRCALPHA | D3DPBLENDCAPS_BOTHINVSRCALPHA |
                      D3DPBLENDCAPS_BLENDFACTOR;
    c->DestBlendCaps = c->SrcBlendCaps;
    c->ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB |
                   D3DPSHADECAPS_ALPHAGOURAUDBLEND;
    if (a->Enable3D) c->ShadeCaps |= D3DPSHADECAPS_FOGGOURAUD;
    c->TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_POW2 | D3DPTEXTURECAPS_ALPHA |
                     D3DPTEXTURECAPS_NONPOW2CONDITIONAL | D3DPTEXTURECAPS_PROJECTED |
                     D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_CUBEMAP_POW2 |
                     D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_MIPCUBEMAP |
                     D3DPTEXTURECAPS_VOLUMEMAP | D3DPTEXTURECAPS_MIPVOLUMEMAP |
                     D3DPTEXTURECAPS_VOLUMEMAP_POW2 | D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE;
    c->TextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR |
                           D3DPTFILTERCAPS_MINFANISOTROPIC | D3DPTFILTERCAPS_MIPFPOINT |
                           D3DPTFILTERCAPS_MIPFLINEAR | D3DPTFILTERCAPS_MAGFPOINT |
                           D3DPTFILTERCAPS_MAGFLINEAR | D3DPTFILTERCAPS_MAGFANISOTROPIC;
    c->CubeTextureFilterCaps = c->TextureFilterCaps;
    c->VolumeTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR |
                                 D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MIPFLINEAR |
                                 D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP |
                            D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV |
                            D3DPTADDRESSCAPS_MIRRORONCE;
    c->VolumeTextureAddressCaps = c->TextureAddressCaps;
    c->LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND |
                  D3DLINECAPS_ALPHACMP;
    c->MaxTextureWidth = maxTex;
    c->MaxTextureHeight = maxTex;
    c->MaxVolumeExtent = 256;
    c->MaxTextureRepeat = 2048;
    c->MaxTextureAspectRatio = maxTex;
    c->MaxAnisotropy = 4;
    c->MaxVertexW = 1.0e10f;
    c->GuardBandLeft = -8192.0f;
    c->GuardBandTop = -8192.0f;
    c->GuardBandRight = 8192.0f;
    c->GuardBandBottom = 8192.0f;
    c->ExtentsAdjust = 0.0f;
    c->StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE |
                     D3DSTENCILCAPS_INCRSAT | D3DSTENCILCAPS_DECRSAT | D3DSTENCILCAPS_INVERT |
                     D3DSTENCILCAPS_INCR | D3DSTENCILCAPS_DECR | D3DSTENCILCAPS_TWOSIDED;
    c->FVFCaps = 8;     /* texcoord count; no per-vertex point size in FVF */
    c->TextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1 | D3DTEXOPCAPS_SELECTARG2 |
                       D3DTEXOPCAPS_MODULATE | D3DTEXOPCAPS_MODULATE2X | D3DTEXOPCAPS_MODULATE4X |
                       D3DTEXOPCAPS_ADD | D3DTEXOPCAPS_ADDSIGNED | D3DTEXOPCAPS_ADDSIGNED2X |
                       D3DTEXOPCAPS_SUBTRACT | D3DTEXOPCAPS_ADDSMOOTH |
                       D3DTEXOPCAPS_BLENDDIFFUSEALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHA |
                       D3DTEXOPCAPS_BLENDFACTORALPHA | D3DTEXOPCAPS_BLENDCURRENTALPHA |
                       D3DTEXOPCAPS_DOTPRODUCT3 | D3DTEXOPCAPS_MULTIPLYADD | D3DTEXOPCAPS_LERP;
    c->MaxTextureBlendStages = 8;
    c->MaxSimultaneousTextures = 8;
    c->VertexProcessingCaps = D3DVTXPCAPS_DIRECTIONALLIGHTS | D3DVTXPCAPS_POSITIONALLIGHTS |
                              D3DVTXPCAPS_MATERIALSOURCE7 | D3DVTXPCAPS_LOCALVIEWER;
    c->MaxActiveLights = GMA9_MAX_LIGHTS;
    c->MaxUserClipPlanes = 0;
    c->MaxVertexBlendMatrices = 0;
    c->MaxVertexBlendMatrixIndex = 0;
    c->MaxPointSize = 255.0f;
    c->MaxPrimitiveCount = 0x000FFFFF;
    c->MaxVertexIndex = 0x00FFFFFF;
    c->MaxStreams = GMA9_MAX_STREAMS;
    c->MaxStreamStride = 508;
    c->MaxVertexShaderConst = GMA9_MAX_VS_CONST_F;
    c->NumSimultaneousRTs = 1;
    c->StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MAGFPOINT |
                               D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFLINEAR;
    c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET |
                  D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES;
    c->DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N |
                   D3DDTCAPS_USHORT2N | D3DDTCAPS_USHORT4N | D3DDTCAPS_UDEC3 | D3DDTCAPS_DEC3N |
                   D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
    c->MaxNpatchTessellationLevel = 0.0f;
    c->MasterAdapterOrdinal = 0;
    c->AdapterOrdinalInGroup = 0;
    c->NumberOfAdaptersInGroup = 1;

    if (a->Enable3D) {
        c->VertexShaderVersion = D3DVS_VERSION(2, 0);
        c->PixelShaderVersion = D3DPS_VERSION(2, 0);
        c->PixelShader1xMaxValue = 8.0f;
        c->VS20Caps.Caps = 0;
        c->VS20Caps.DynamicFlowControlDepth = 0;
        c->VS20Caps.NumTemps = D3DVS20_MIN_NUMTEMPS;
        c->VS20Caps.StaticFlowControlDepth = D3DVS20_MIN_STATICFLOWCONTROLDEPTH;
        c->PS20Caps.Caps = 0;
        c->PS20Caps.DynamicFlowControlDepth = 0;
        c->PS20Caps.NumTemps = D3DPS20_MIN_NUMTEMPS;
        c->PS20Caps.StaticFlowControlDepth = 0;
        c->PS20Caps.NumInstructionSlots = D3DPS20_MIN_NUMINSTRUCTIONSLOTS;
        c->MaxVShaderInstructionsExecuted = 65535;
        c->MaxPShaderInstructionsExecuted = 96;
    } else {
        c->VertexShaderVersion = 0;
        c->PixelShaderVersion = 0;
        c->MaxVertexShaderConst = 0;
    }
    c->MaxVertexShader30InstructionSlots = 0;
    c->MaxPixelShader30InstructionSlots = 0;
}

/* Older caps structures. The Win7 runtime still asks for them; the fields
 * that matter mirror D3DCAPS9. */
static void fill_ext_caps(const GMA9_ADAPTER *a, D3DHAL_D3DEXTENDEDCAPS *e, UINT size)
{
    D3DCAPS9 c;

    fill_caps9(a, &c);
    memset(e, 0, size);
    if (size < sizeof(*e))
        return;
    e->dwSize = sizeof(*e);
    e->dwMinTextureWidth = 1;
    e->dwMaxTextureWidth = c.MaxTextureWidth;
    e->dwMinTextureHeight = 1;
    e->dwMaxTextureHeight = c.MaxTextureHeight;
    e->dwMaxTextureRepeat = c.MaxTextureRepeat;
    e->dwMaxTextureAspectRatio = c.MaxTextureAspectRatio;
    e->dwMaxAnisotropy = c.MaxAnisotropy;
    e->dvGuardBandLeft = c.GuardBandLeft;
    e->dvGuardBandTop = c.GuardBandTop;
    e->dvGuardBandRight = c.GuardBandRight;
    e->dvGuardBandBottom = c.GuardBandBottom;
    e->dvExtentsAdjust = c.ExtentsAdjust;
    e->dwStencilCaps = c.StencilCaps;
    e->dwFVFCaps = c.FVFCaps;
    e->dwTextureOpCaps = c.TextureOpCaps;
    e->wMaxTextureBlendStages = (WORD)c.MaxTextureBlendStages;
    e->wMaxSimultaneousTextures = (WORD)c.MaxSimultaneousTextures;
    e->dwMaxActiveLights = c.MaxActiveLights;
    e->dvMaxVertexW = c.MaxVertexW;
    e->wMaxUserClipPlanes = 0;
    e->wMaxVertexBlendMatrices = 0;
    e->dwVertexProcessingCaps = c.VertexProcessingCaps;
}

static void fill_d3d3_caps(const GMA9_ADAPTER *a, D3DHAL_GLOBALDRIVERDATA *g, UINT size)
{
    D3DCAPS9 c;

    memset(g, 0, size);
    if (size < sizeof(*g))
        return;
    fill_caps9(a, &c);
    g->dwSize = sizeof(*g);
    g->hwCaps.dwSize = sizeof(g->hwCaps);
    g->hwCaps.dwFlags = D3DDD_COLORMODEL | D3DDD_DEVCAPS | D3DDD_TRICAPS | D3DDD_LINECAPS |
                        D3DDD_DEVICERENDERBITDEPTH | D3DDD_DEVICEZBUFFERBITDEPTH;
    g->hwCaps.dcmColorModel = D3DCOLOR_RGB;
    g->hwCaps.dwDevCaps = c.DevCaps & 0xFFFF;
    g->hwCaps.dwDeviceRenderBitDepth = DDBD_16 | DDBD_32;
    g->hwCaps.dwDeviceZBufferBitDepth = a->Enable3D ? (DDBD_16 | DDBD_24) : 0;
    g->hwCaps.dpcTriCaps.dwSize = sizeof(D3DPRIMCAPS);
    g->hwCaps.dpcTriCaps.dwMiscCaps = c.PrimitiveMiscCaps & 0xFF;
    g->hwCaps.dpcTriCaps.dwRasterCaps = c.RasterCaps;
    g->hwCaps.dpcTriCaps.dwZCmpCaps = c.ZCmpCaps;
    g->hwCaps.dpcTriCaps.dwSrcBlendCaps = c.SrcBlendCaps;
    g->hwCaps.dpcTriCaps.dwDestBlendCaps = c.DestBlendCaps;
    g->hwCaps.dpcTriCaps.dwAlphaCmpCaps = c.AlphaCmpCaps;
    g->hwCaps.dpcTriCaps.dwShadeCaps = c.ShadeCaps;
    g->hwCaps.dpcTriCaps.dwTextureCaps = c.TextureCaps;
    g->hwCaps.dpcTriCaps.dwTextureFilterCaps = c.TextureFilterCaps;
    g->hwCaps.dpcTriCaps.dwTextureAddressCaps = c.TextureAddressCaps;
    g->hwCaps.dpcLineCaps = g->hwCaps.dpcTriCaps;
}

/* ------------------------------------------------------------------ */
/* GetCaps                                                             */
/* ------------------------------------------------------------------ */
static HRESULT write_uint(const D3DDDIARG_GETCAPS *p, UINT v)
{
    if (!p->pData || p->DataSize < sizeof(UINT))
        return E_INVALIDARG;
    *(UINT *)p->pData = v;
    return S_OK;
}

static HRESULT zero_caps(const D3DDDIARG_GETCAPS *p)
{
    if (p->pData && p->DataSize)
        memset(p->pData, 0, p->DataSize);
    return S_OK;
}

HRESULT APIENTRY gma9_GetCaps(HANDLE hAdapter, CONST D3DDDIARG_GETCAPS *p)
{
    GMA9_ADAPTER *a = (GMA9_ADAPTER *)hAdapter;
    UINT i, n;

    if (!a || !p)
        return E_INVALIDARG;
    switch (p->Type) {
    case D3DDDICAPS_DDRAW: {
        DDRAW_CAPS *d = (DDRAW_CAPS *)p->pData;
        if (!d || p->DataSize < sizeof(*d))
            return E_INVALIDARG;
        memset(p->pData, 0, p->DataSize);
        d->Caps = DDRAW_CAPS_COLORKEY | DDRAW_CAPS_BLTDEPTHFILL;
        d->Caps2 = DDRAW_CAPS2_DYNAMICTEXTURES | DDRAW_CAPS2_FLIPNOVSYNC;
        d->CKeyCaps = DDRAW_CKEYCAPS_SRCBLT;
        d->FxCaps = DDRAW_FXCAPS_BLTMIRRORLEFTRIGHT | DDRAW_FXCAPS_BLTMIRRORUPDOWN;
        d->MaxVideoPorts = 0;
        return S_OK;
    }
    case D3DDDICAPS_DDRAW_MODE_SPECIFIC: {
        DDRAW_MODE_SPECIFIC_CAPS *d = (DDRAW_MODE_SPECIFIC_CAPS *)p->pData;
        if (!d || p->DataSize < sizeof(*d))
            return E_INVALIDARG;
        n = d->Head;
        memset(p->pData, 0, p->DataSize);
        d->Head = n;        /* no overlays, no scanline reads */
        return S_OK;
    }
    case D3DDDICAPS_GETGAMMARAMPCAPS:
        /* Win7 uses bit zero to set or clear FULLSCREENGAMMA. */
        return write_uint(p, a->Enable3D ? 1u : 0u);
    case D3DDDICAPS_GETFORMATCOUNT:
        return write_uint(p, num_reported_formats(a));
    case D3DDDICAPS_GETFORMATDATA: {
        FORMATOP *ops = (FORMATOP *)p->pData;
        UINT max = p->DataSize / sizeof(FORMATOP);
        if (!ops || max < num_reported_formats(a))
            return E_INVALIDARG;
        memset(ops, 0, sizeof(*ops) * num_reported_formats(a));
        for (i = 0, n = 0; i < NUM_FORMATS && n < max; i++) {
            UINT o = fmt_ops(a, i);
            if (!o)
                continue;
            ops[n].Format = g_formats[i].Format;
            ops[n].Operations = o;
            ops[n].FlipMsTypes = 0;
            ops[n].BltMsTypes = 0;
            ops[n].PrivateFormatBitCount = 0;
            n++;
        }
        return S_OK;
    }
    case D3DDDICAPS_GETMULTISAMPLEQUALITYLEVELS: {
        DDIMULTISAMPLEQUALITYLEVELSDATA *q = (DDIMULTISAMPLEQUALITYLEVELSDATA *)p->pData;
        if (!q || p->DataSize < sizeof(*q))
            return E_INVALIDARG;
        q->QualityLevels = 0;     /* no multisampling on Gen3 */
        return S_OK;
    }
    case D3DDDICAPS_GETD3DQUERYCOUNT:
        return write_uint(p, a->Enable3D ? 1 : 0);
    case D3DDDICAPS_GETD3DQUERYDATA: {
        D3DDDIQUERYTYPE *q = (D3DDDIQUERYTYPE *)p->pData;
        if (!q || p->DataSize < sizeof(*q))
            return a->Enable3D ? E_INVALIDARG : S_OK;
        q[0] = D3DDDIQUERYTYPE_EVENT;
        return S_OK;
    }
    case D3DDDICAPS_GETD3D3CAPS:
        if (!p->pData)
            return E_INVALIDARG;
        fill_d3d3_caps(a, (D3DHAL_GLOBALDRIVERDATA *)p->pData, p->DataSize);
        return S_OK;
    case D3DDDICAPS_GETD3D5CAPS:
    case D3DDDICAPS_GETD3D6CAPS:
    case D3DDDICAPS_GETD3D7CAPS:
        if (!p->pData)
            return E_INVALIDARG;
        fill_ext_caps(a, (D3DHAL_D3DEXTENDEDCAPS *)p->pData, p->DataSize);
        return S_OK;
    case D3DDDICAPS_GETD3D8CAPS:
        /* D3DCAPS8 is a prefix of D3DCAPS9 in layout. */
        if (!p->pData)
            return E_INVALIDARG;
        {
            D3DCAPS9 c;
            fill_caps9(a, &c);
            memset(p->pData, 0, p->DataSize);
            memcpy(p->pData, &c, GMA9_MIN(p->DataSize, sizeof(c)));
        }
        return S_OK;
    case D3DDDICAPS_GETD3D9CAPS:
        if (!p->pData || p->DataSize < sizeof(D3DCAPS9))
            return E_INVALIDARG;
        fill_caps9(a, (D3DCAPS9 *)p->pData);
        return S_OK;

    /* No DXVA, video processing, extensions, overlays or content protection:
     * every count is zero. */
    case D3DDDICAPS_GETDECODEGUIDCOUNT:
    case D3DDDICAPS_GETDECODERTFORMATCOUNT:
    case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFOCOUNT:
    case D3DDDICAPS_GETDECODECONFIGURATIONCOUNT:
    case D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDCOUNT:
    case D3DDDICAPS_GETVIDEOPROCESSORRTFORMATCOUNT:
    case D3DDDICAPS_GETVIDEOPROCESSORRTSUBSTREAMFORMATCOUNT:
    case D3DDDICAPS_GETEXTENSIONGUIDCOUNT:
        return write_uint(p, 0);
    case D3DDDICAPS_GETDECODEGUIDS:
    case D3DDDICAPS_GETDECODERTFORMATS:
    case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFO:
    case D3DDDICAPS_GETDECODECONFIGURATIONS:
    case D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDS:
    case D3DDDICAPS_GETVIDEOPROCESSORRTFORMATS:
    case D3DDDICAPS_GETVIDEOPROCESSORRTSUBSTREAMFORMATS:
    case D3DDDICAPS_GETVIDEOPROCESSORCAPS:
    case D3DDDICAPS_GETPROCAMPRANGE:
    case D3DDDICAPS_FILTERPROPERTYRANGE:
    case D3DDDICAPS_GETEXTENSIONGUIDS:
    case D3DDDICAPS_GETEXTENSIONCAPS:
    case D3DDDICAPS_DXVAHD_GETVPDEVCAPS:
    case D3DDDICAPS_DXVAHD_GETVPOUTPUTFORMATS:
    case D3DDDICAPS_DXVAHD_GETVPINPUTFORMATS:
    case D3DDDICAPS_DXVAHD_GETVPCAPS:
    case D3DDDICAPS_DXVAHD_GETVPCUSTOMRATES:
    case D3DDDICAPS_DXVAHD_GETVPFILTERRANGE:
    case D3DDDICAPS_GETCONTENTPROTECTIONCAPS:
    case D3DDDICAPS_GETCERTIFICATESIZE:
    case D3DDDICAPS_GETCERTIFICATE:
        return zero_caps(p);
    case D3DDDICAPS_CHECKOVERLAYSUPPORT:
        return E_FAIL;      /* no overlays */
    default:
        gma9_log("GetCaps: unknown caps type %u (size %u)", (UINT)p->Type, p->DataSize);
        return E_INVALIDARG;
    }
}

/* ------------------------------------------------------------------ */
/* OpenAdapter / CloseAdapter                                          */
/* ------------------------------------------------------------------ */
static HRESULT APIENTRY gma9_CloseAdapter(HANDLE hAdapter)
{
    free(hAdapter);
    return S_OK;
}

HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER *pArg)
{
    GMA9_ADAPTER *a;
    D3DDDICB_QUERYADAPTERINFO qai;
    HRESULT hr;

    if (!pArg || !pArg->pAdapterCallbacks || !pArg->pAdapterFuncs)
        return E_INVALIDARG;

    a = (GMA9_ADAPTER *)calloc(1, sizeof(*a));
    if (!a)
        return E_OUTOFMEMORY;
    a->hRTAdapter = pArg->hAdapter;
    a->Cb = *pArg->pAdapterCallbacks;
    a->Interface = pArg->Interface;
    a->Version = pArg->Version;

    /* KMD answers DXGKQAITYPE_UMDRIVERPRIVATE with GMA9_ADAPTER_INFO. */
    memset(&qai, 0, sizeof(qai));
    qai.pPrivateDriverData = &a->Info;
    qai.PrivateDriverDataSize = sizeof(a->Info);
    hr = a->Cb.pfnQueryAdapterInfoCb(a->hRTAdapter, &qai);
    if (SUCCEEDED(hr) && a->Info.Version == GMA9_PRIVATE_VERSION) {
        a->HaveInfo = TRUE;
    } else {
        gma9_log("QueryAdapterInfo failed (hr=0x%08x, version 0x%08x); 3D disabled",
                 (UINT)hr, a->Info.Version);
        memset(&a->Info, 0, sizeof(a->Info));
        a->Info.MaxTextureSize = 2048;
    }
    a->Enable3D = (a->Info.Flags & GMA9_ADAPTER_FLAG_3D_ENABLED) ? TRUE : FALSE;
    if (a->Info.MaxTextureSize == 0 || a->Info.MaxTextureSize > GMA9_MAX_SURFACE_DIM)
        a->Info.MaxTextureSize = GMA9_MAX_SURFACE_DIM;

    gma9_log("OpenAdapter: interface %u version %u, device 0x%04x, 3D %s",
             pArg->Interface, pArg->Version, a->Info.PciDeviceId, a->Enable3D ? "on" : "off");

    pArg->hAdapter = a;
    pArg->pAdapterFuncs->pfnGetCaps = gma9_GetCaps;
    pArg->pAdapterFuncs->pfnCreateDevice = gma9_CreateDevice;
    pArg->pAdapterFuncs->pfnCloseAdapter = gma9_CloseAdapter;
    pArg->DriverVersion = D3D_UMD_INTERFACE_VERSION_WIN7;
    return S_OK;
}
